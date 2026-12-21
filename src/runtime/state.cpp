// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  state.cpp · LState, allocators & modules   │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include "clx_runtime.h"
#include "internal.h"
#include "vm/vm_convert.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>
#endif
#if defined(__linux__) && defined(__GLIBC__)
//------------------ __libc_stack_end: glibc's main-thread stack top, used instead of scanning /proc/self/maps
extern "C" void *__libc_stack_end;
#endif

namespace clx {

//------------------ main_stack_low: lowest safe address of the main thread's C stack (defined below)
char *main_stack_low();

//------------------ LState::LState — state constructor
LState::LState()
    : allocated_objects(nullptr)
    , free_functions(nullptr)
    , metatabled_ud(nullptr)
    , object_count(0)
    , gc_bytes_threshold(2 * 1024 * 1024)
    , string_metatable(nullptr) {
    _G = slab_alloc_table();
    allocated_bytes += table_alloc_bytes(_G);
    _G->next = allocated_objects;
    allocated_objects = _G;
    object_count++;
    _G->settable(LValue(intern_string("_G")), LValue(Table, _G));

    //------------------ metamethod name batch: one table drives the interns, so the pool grows once
    static const struct {
        const char *name;
        uint32_t len;
    } mm_names[] = {
        { "__index", 7 }, { "__newindex", 10 }, { "__gc", 4 }, { "__mode", 6 }, { "__call", 6 }, { "__close", 7 },
        { "__pairs", 7 }, { "__tostring", 10 }, { "__len", 5 }, { "__eq", 4 }, { "__lt", 4 }, { "__le", 4 },
        { "__concat", 8 }, { "__add", 5 }, { "__sub", 5 }, { "__mul", 5 }, { "__div", 5 }, { "__mod", 5 },
        { "__idiv", 6 }, { "__pow", 5 }, { "__unm", 5 }, { "__band", 6 }, { "__bor", 5 }, { "__bxor", 6 },
        { "__shl", 5 }, { "__shr", 5 }, { "__bnot", 6 }, { "__metatable", 11 }, { "__name", 6 }, { "__ipairs", 8 },
    };
    LValue *const mm_fields[] = {
        &str_index, &str_newindex, &str_gc, &str_mode, &str_call, &str_close,
        &str_pairs, &str_tostring, &str_len, &str_eq, &str_lt, &str_le,
        &str_concat, &str_add, &str_sub, &str_mul, &str_div, &str_mod,
        &str_idiv, &str_pow, &str_unm, &str_band, &str_bor, &str_bxor,
        &str_shl, &str_shr, &str_bnot, &str_metatable, &str_name, &str_ipairs,
    };
    static_assert(sizeof(mm_names) / sizeof(mm_names[0]) == sizeof(mm_fields) / sizeof(mm_fields[0]),
        "metamethod name table out of step with the field table");
    for (size_t mmi = 0; mmi < sizeof(mm_names) / sizeof(mm_names[0]); ++mmi)
        *mm_fields[mmi] = LValue(intern_string(mm_names[mmi].name, mm_names[mmi].len));
    str_next = LValue(intern_string("next", 4));
    str_ipairs_iter = LValue(intern_string("_ipairs_iter", 12));
    {
        static const char *const type_name_list[10] = { "nil", "boolean", "number", "number", "string", "table",
            "function", "userdata", "thread", "userdata" };
        for (int ti = 0; ti < 10; ++ti)
            type_names[ti] = LValue(intern_string(type_name_list[ti]));
        str_true = LValue(intern_string("true", 4));
        str_false = LValue(intern_string("false", 5));
    }


    gc_worklist.reserve(1 << 10);
    gc_recent.reserve(1 << 10);
    gc_remembered.reserve(1 << 8);
    gc_pinned.reserve(1 << 8);

    //------------------ GC mode / tuning knobs (environment override)

    if (const char *e = getenv("CLX_GC_MODE")) {
        if (strcmp(e, "incremental") == 0 || strcmp(e, "incr") == 0) {
            gc_mode = GCMode::Incremental;
        }
    }
    if (const char *e = getenv("CLX_GC_MINOR_KB")) {
        long long v = atoll(e);
        if (v > 0) {
            gc_minor_threshold = size_t(v) * 1024;
            gc_minor_threshold_env = true;
        }
    }
    if (const char *e = getenv("CLX_GC_MAJOR_KB")) {
        long long v = atoll(e);
        if (v > 0)
            gc_major_threshold = size_t(v) * 1024;
    }
    stack_low = main_stack_low();
}

//------------------ main_stack_low: lowest address the process main stack may reach, plus a reserve for the deepest frame
char *main_stack_low() {
#if defined(_WIN32)
    return windows_stack_low();
#elif defined(__APPLE__)
    size_t size = pthread_get_stacksize_np(pthread_self());
    char *high = static_cast<char *>(pthread_get_stackaddr_np(pthread_self()));
    if (!high || size <= (128u * 1024u))
        return nullptr;
    return high - size + (64 * 1024);
#elif defined(__linux__)
    static thread_local char *cached = nullptr;
    if (cached)
        return cached;
#if defined(__GLIBC__)
    if (__libc_stack_end) {
        struct rlimit rl;
        char probe = 0;
        char *top = static_cast<char *>(__libc_stack_end);
        if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
            size_t size = static_cast<size_t>(rl.rlim_cur);
            if (size > (128u * 1024u) && &probe < top && static_cast<size_t>(top - &probe) < size)
                return cached = top - size + (64 * 1024);
        }
    }
#endif
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0)
        return nullptr;
    void *addr = nullptr;
    size_t size = 0;
    int rc = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);
    if (rc != 0 || !addr || size <= (128u * 1024u))
        return nullptr;
    return cached = static_cast<char *>(addr) + (64 * 1024);
#else
    return nullptr;
#endif
}

//------------------ throw_stack_overflow: raises stock's "stack overflow" error
void throw_stack_overflow(LState *L) {
    throw_runtime_error(file_line_prefix(L) + "stack overflow");
}

//------------------ raise_stack_overflow: raises the error a fast body recorded, at the site that overflowed
void raise_stack_overflow(LState *L) {
    L->current_site = L->stack_overflow_site;
    L->stack_overflow_site = nullptr;
    throw_stack_overflow(L);
}

static void dtor_free_table(LState *L, LTable *t) {
    if ((t->flags & LFLAG_VM_ORIGIN) && clx_table_release_ptr)
        clx_table_release_ptr(L, t);
    table_free_array(t->array, t->array_types, t->small_array);
    if (t->ext) {
        if (!t->ext->hash_inline)
            table_free_hash(t->ext->entries, t->ext->hash_bitmap);
        delete t->ext;
        t->ext = nullptr;
    }
    t->array_size = t->array_cap = 0;
    if (t->flags & LFLAG_SLAB) {
        //------------------ slab object: storage lives in a slab, released whole by slab_release()
        t->flags &= ~LFLAG_SLAB;
        return;
    }
    delete t;
}

//------------------ LState::slab_alloc_table — bump-allocate an LTable from the current slab
LTable *LState::slab_alloc_table(bool compact) {
    static_assert(alignof(LTable) <= 16, "slab bump assumes 16-byte-aligned table slots");
    constexpr size_t kAlign = 16;
    const size_t slot_bytes = compact ? LTABLE_COMPACT_BYTES : sizeof(LTable);
    char *&cur = compact ? compact_slab_current : slab_current;
    char *&end = compact ? compact_slab_end : slab_end;
    TableSlab *&blocks = compact ? compact_slab_blocks : slab_blocks;
    size_t &target = compact ? compact_slab_table_target : slab_table_target;
    if (!cur || cur + slot_bytes > end) {
        size_t slab_bytes = sizeof(TableSlab) + kAlign + target * slot_bytes;
        char *mem = static_cast<char *>(std::malloc(slab_bytes));
        if (!mem)
            throw std::bad_alloc();
        TableSlab *slab = reinterpret_cast<TableSlab *>(mem);
        slab->next = blocks;
        blocks = slab;
        uintptr_t data = reinterpret_cast<uintptr_t>(mem) + sizeof(TableSlab);
        data = (data + (kAlign - 1)) & ~static_cast<uintptr_t>(kAlign - 1);
        cur = reinterpret_cast<char *>(data);
        end = mem + slab_bytes;
        if (target < SLAB_TABLE_COUNT)
            target *= 2;
    }
    LTable *t = new (cur) LTable();
    cur += slot_bytes;
    t->flags |= LFLAG_SLAB;
    if (compact)
        t->flags |= LFLAG_COMPACT;
    return t;
}

//------------------ LState::slab_release — free all table slabs (state close only)
void LState::slab_release() {
    TableSlab *s = slab_blocks;
    while (s) {
        TableSlab *n = s->next;
        std::free(s);
        s = n;
    }
    slab_blocks = nullptr;
    slab_current = slab_end = nullptr;
    s = compact_slab_blocks;
    while (s) {
        TableSlab *n = s->next;
        std::free(s);
        s = n;
    }
    compact_slab_blocks = nullptr;
    compact_slab_current = compact_slab_end = nullptr;
}

//------------------ FinalizingUdGuard — keep the dying userdata recognizable as a full userdata for __gc
struct FinalizingUdGuard {
    LState *L;
    FinalizingUdGuard(LState *S, LUserdata *ud)
        : L(S) {
        L->finalizing_ud.push_back(ud);
    }
    ~FinalizingUdGuard() { L->finalizing_ud.pop_back(); }
};

//------------------ LState::invoke_gc_finalizer — call __gc metamethod on userdata
void LState::invoke_gc_finalizer(LUserdata *ud, const char *tag) {
    if (!ud->metatable)
        return;
    //------------------ any non-nil __gc is called, as in stock; a failing finalizer's error is swallowed like luaE_warnerror
    LValue gc_func = ud->metatable->gettable(this->str_gc);
    if (gc_func.type == Nil)
        return;
    LValue args[1] = { LValue(UserData, ud) };
    RootRange rr(this, args, 1);
    FinalizingUdGuard finalizing(this, ud);
    try {
        CallSite gc_site = { tag, 0, false, false };
        call_function_rooted(this, gc_func, args, 1, &gc_site);
    } catch (...) {
    }
}

//------------------ LState::invoke_gc_finalizer: call __gc on a table, rooted because the finalizer may trigger a collection
void LState::invoke_gc_finalizer(LTable *t, const char *tag) {
    if (!t)
        return;
    LTable *mt = tbl_metatable(t);
    if (!mt)
        return;
    LValue gc_func = mt->gettable(this->str_gc);
    if (gc_func.type == Nil)
        return;
    LValue args[1] = { LValue(Table, t) };
    RootRange rr(this, args, 1);
    try {
        CallSite gc_site = { tag, 0, false, false };
        call_function_rooted(this, gc_func, args, 1, &gc_site);
    } catch (...) {
    }
}

//------------------ LState::run_exit_finalizers: run the __gc of every marked table and userdata still alive, like lua_close
void LState::run_exit_finalizers() {
    if (gc_finalizer_marks == 0)
        return;
    std::vector<LHeader *> dying;
    for (int pass = 0; pass < 2; ++pass) {
        for (LHeader *h = (pass == 0) ? allocated_objects : old_objects; h; h = h->next) {
            if ((h->type == static_cast<uint8_t>(UserData) || h->type == static_cast<uint8_t>(Table)) &&
                (h->flags & LFLAG_GC_MARKED))
                dying.push_back(h);
        }
    }
    for (LHeader *h : dying)
        h->flags |= LFLAG_GC_PIN;
    for (LHeader *h : dying) {
        if (h->type == static_cast<uint8_t>(UserData))
            invoke_gc_finalizer(static_cast<LUserdata *>(h), "StateClose_Finalizer");
        else
            invoke_gc_finalizer(static_cast<LTable *>(h), "StateClose_Finalizer");
    }
}

void (*clx_io_flush_all_ptr)() = nullptr;
void (*clx_io_write_ptr)(FILE *fp, const char *p, size_t n) = nullptr;
MultiValue (*clx_string_dump_hook)(LState *L, const LValue *args, size_t count) = nullptr;
bool (*clx_vm_debug_upvalue_hook)(LState *L, LHeader *fn, int64_t n, LValue &name, LValue &value) = nullptr;
bool (*clx_vm_debug_getinfo_hook)(LState *L, const LValue &fn, const char *what, LValue &out) = nullptr;
void (*clx_vm_release_ptr)(LState *L) = nullptr;

//------------------ exec_result: stock luaL_execresult — wait status decoded into (ok, "exit"|"signal", code)
MultiValue exec_result(LState *L, int status) {
    if (status == -1) {
        int en = errno;
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s", std::strerror(en));
        return MultiValue({ LValue(), LValue(L->intern_string(buf)), clx::integer(en) });
    }
#if defined(_WIN32) || defined(_WIN64)
    int code = status;
    const char *what = "exit";
#else
    int code = WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status);
    const char *what = WIFSIGNALED(status) ? "signal" : "exit";
#endif
    return MultiValue({ code == 0 ? clx::boolean(true) : clx::LValue(), clx::string(L, what),
        clx::integer(static_cast<int64_t>(code)) });
}

//------------------ LState::~LState — state destructor
LState::~LState() {
    if (clx_io_flush_all_ptr)
        clx_io_flush_all_ptr();
    if (luaapi_cleanup)
        luaapi_cleanup(this);
    if (gc_phase == GCPhase::Sweeping) {
        while (gc_phase == GCPhase::Sweeping)
            gc_step();
    }

    run_exit_finalizers();

    if (clx_vm_release_ptr)
        clx_vm_release_ptr(this);

    for (int pass = 0; pass < 2; ++pass) {
        LHeader *curr = (pass == 0) ? allocated_objects : old_objects;
        while (curr) {
            LHeader *next = curr->next;
            if (curr->flags & LFLAG_VM_PROXY) {
                if (clx_free_vm_proxy_ptr)
                    clx_free_vm_proxy_ptr(this, curr);
            } else if (curr->type == static_cast<uint8_t>(Table))
                dtor_free_table(this, static_cast<LTable *>(curr));
            else if (curr->type == static_cast<uint8_t>(Function))
                delete static_cast<LCFunction *>(curr);
            else if (curr->type == static_cast<uint8_t>(UserData))
                delete[] reinterpret_cast<char *>(curr);
            else if (curr->type == static_cast<uint8_t>(Thread))
                delete static_cast<LThread *>(curr);
            curr = next;
        }
    }
    allocated_objects = nullptr;
    old_objects = nullptr;

    {
        LTable *t = static_cast<LTable *>(gc_finalizable);
        while (t) {
            LTable *nxt = static_cast<LTable *>(t->next);
            if (t->flags & LFLAG_GC_MARKED)
                invoke_gc_finalizer(t, "GC_Finalizer");
            dtor_free_table(this, t);
            t = nxt;
        }
    }
    gc_finalizable = nullptr;

    {
        LUserdata *ud = static_cast<LUserdata *>(gc_finalizable_ud);
        while (ud) {
            LUserdata *nxt = static_cast<LUserdata *>(ud->next);
            if (ud->flags & LFLAG_GC_MARKED)
                invoke_gc_finalizer(ud, "GC_Finalizer");
            delete[] reinterpret_cast<char *>(ud);
            ud = nxt;
        }
    }
    gc_finalizable_ud = nullptr;

    for (LTable *ft : free_tables)
        dtor_free_table(this, ft);
    free_tables.clear();
    for (LTable *ft : free_tables_big)
        dtor_free_table(this, ft);
    free_tables_big.clear();
    for (LTable *ft : free_tables_compact)
        dtor_free_table(this, ft);
    free_tables_compact.clear();

    LTableExt *fe = free_exts;
    while (fe) {
        LTableExt *next = fe->free_next;
        if (fe->entries && !fe->hash_inline)
            table_free_hash(fe->entries, fe->hash_bitmap);
        delete fe;
        fe = next;
    }
    free_exts = nullptr;

    slab_release();

    LCFunction *ff = free_functions;
    while (ff) {
        LCFunction *next = static_cast<LCFunction *>(ff->next);
        delete ff;
        ff = next;
    }
    free_functions = nullptr;

    LThread *fth = free_threads;
    while (fth) {
        LThread *nxt0 = static_cast<LThread *>(fth->next);
        delete fth;
        fth = nxt0;
    }
    free_threads = nullptr;
    //------------------ overflow blocks are a chain of malloc'd raw allocations (see alloc_overflow)
    while (overflow_blocks) {
        void *next = *static_cast<void **>(overflow_blocks);
        std::free(overflow_blocks);
        overflow_blocks = next;
    }
    overflow_heap = nullptr;
    overflow_heap_cap = 0;
    overflow_heap_used = 0;
    gc_worklist.free();
    gc_recent.free();
    gc_pinned.free();

    //------------------ the main thread is on neither GC chain, so it is released here, last (finalizers may still consult it)
    delete main_thread;
    main_thread = nullptr;
}

//------------------ CloseGuard::close_guard_slow — close guard destructor slow path
void CloseGuard::close_guard_slow() noexcept(false) {
    //------------------ <close> accepts any value carrying __close: tables and userdata (a file handle is userdata)
    LValue val(TValue(val_u64), vtype);
    LTable *mt = nullptr;
    if (val.type == Table)
        mt = tbl_metatable(static_cast<LTable *>(val.as_pointer()));
    else if (val.type == UserData)
        mt = static_cast<LUserdata *>(val.as_pointer())->metatable;
    if (!mt)
        return;
    LValue close_func = mt->gettable(L->str_close);
    if (close_func.type == Nil)
        return;

    LValue args[2] = { val, LValue() };
    size_t nargs = 1;
    LThread *th = L->running_thread;
    bool unwinding = std::uncaught_exceptions() > 0;
    bool self_closing = th && (th->closing || th->self_close);
    //------------------ stock hands __close the error being unwound, or the one an earlier __close of the unwind raised
    if (th && th->closing) {
        if (th->close_error && th->yield_args.count > 0) {
            args[1] = th->yield_args[0];
            nargs = 2;
        }
    } else if (unwinding) {
        if (L->has_close_err) {
            args[1] = L->close_err;
            nargs = 2;
        } else if (clx_unwinding_error) {
            args[1] = *clx_unwinding_error;
            nargs = 2;
        }
    }
    try {
        static constexpr CallSite close_site = { "CloseGuard", 0, false, false };
        call_function_rooted(L, close_func, args, nargs, &close_site);
    } catch (const CoroutineClose &) {
        //------------------ a __close that closes its own coroutine must abort the whole thread, not be reported
        throw;
    } catch (const LRuntimeException &e) {
        LThread *t = L->running_thread;
        if (self_closing) {
            //------------------ while closing a coroutine the error becomes the close result (false, err)
            t->yield_args = MultiValue(e.error_obj);
            t->close_error = true;
        } else if (unwinding) {
            //------------------ stock replaces the pending error: the remaining closers and the catch site see this one
            L->close_err = e.error_obj;
            L->has_close_err = true;
        } else {
            throw;
        }
    } catch (std::exception &e) {
        if (unwinding) {
            L->close_err = LValue(L->intern_string(e.what()));
            L->has_close_err = true;
        } else {
            throw;
        }
    } catch (...) {
        if (unwinding) {
            L->close_err = LValue(L->intern_string("<no error object>"));
            L->has_close_err = true;
        } else {
            throw;
        }
    }
}

//------------------ LState::register_module — register module loader
void LState::register_module(const std::string &name, LValue (*func)(LState *)) {
    register_static_preload(this, name.c_str(), func);
}

//------------------ LState::register_loaded_module — seed package.loaded[name] with an already-built module value
void LState::register_loaded_module(const std::string &name, const LValue &module) {
    LValue pack_val = get_global(this, "package");
    if (pack_val.type != ValueType::Table)
        return;
    LValue loaded = static_cast<LTable *>(pack_val.as_pointer())->gettable(LValue(intern_string("loaded")));
    if (loaded.type != ValueType::Table)
        return;
    static_cast<LTable *>(loaded.as_pointer())->settable(LValue(intern_string(name)), module);
}

//------------------ LState::create_table — allocate a table
LValue LState::create_table(size_t asize, size_t hsize) {
    if (asize == 0 && hsize == 0) {
        gc_maybe_collect();
        std::vector<LTable *> *pool = !free_tables.empty() ? &free_tables : (!free_tables_big.empty() ? &free_tables_big : nullptr);
        if (pool) {
            LTable *rt = pool->back();
            pool->pop_back();
            if (!pool->empty()) {
                const LTable *nf = pool->back();
                __builtin_prefetch(reinterpret_cast<const char *>(nf), 1, 3);
                __builtin_prefetch(reinterpret_cast<const char *>(nf) + 64, 1, 3);
                __builtin_prefetch(reinterpret_cast<const char *>(nf) + 128, 1, 3);
                __builtin_prefetch(reinterpret_cast<const char *>(nf) + 192, 1, 3);
            }
            const uint8_t prev_age = rt->age;
            const uint16_t prev_flags = rt->flags;
            if ((prev_flags & LFLAG_VM_ORIGIN) && clx_table_release_ptr)
                clx_table_release_ptr(this, rt);
            rt->metatable = nullptr;
            rt->flags = static_cast<uint16_t>(
                prev_flags & ~(LFLAG_COMPACT | LFLAG_WEAK | LFLAG_SMALL_DYNAMIC | LFLAG_TABLE_META_MASK));
            if (rt->shape && rt->shape != table_shape_root())
                table_clear_props(rt, rt->shape->slot_count);
            rt->shape = table_shape_root();
            rt->prop_version = 0;
            if (rt->ext)
                table_ext_reset_reuse(rt->ext, (prev_flags & LFLAG_TABLE_META_MASK) != 0);
            if (rt->array) {
                if (rt->array == rt->small_array) {
                    rt->array = nullptr;
                    rt->array_types = nullptr;
                } else {
                    table_free_array(rt->array, rt->array_types, rt->small_array);
                }
            }
            rt->array_size = 0;
            rt->array_cap = 0;
            rt->array_lim = 0;
            allocated_bytes += table_alloc_bytes(rt);
            allocated_bytes += table_heap_bytes(rt);
            rt->type = static_cast<uint8_t>(Table);
            rt->marked = 0;
            rt->age = AGE_YOUNG;
            if (prev_age != AGE_YOUNG && (gc_phase == GCPhase::Sweeping || gc_minor_active)) {
                rt->flags |= LFLAG_GC_PIN;
                gc_pinned.push(rt);
            }
            rt->next = allocated_objects;
            allocated_objects = rt;
            gc_recent.push(rt);
            gc_birth_mark(rt);
            object_count++;
            return LValue(Table, rt);
        }
        goto create_table_generic;
    }
create_table_generic:
    gc_maybe_collect();

    LTable *t;
    //------------------ an empty table keeps its dense property slots inline: a compact table only pays off when the creation already has array items (or a requested hash size)
    const bool want_compact = (hsize == 0 && asize > 0);
    //------------------ size-segregated pool pop: a sized creation reuses a big-buffer table, a size-unknown one takes a small
    bool want_big = false;
    std::vector<LTable *> *pool = nullptr;
    if (want_compact) {
        pool = &free_tables_compact;
    } else {
        want_big = (asize > 0);
        pool = want_big ? &free_tables_big : &free_tables;
        if (pool->empty())
            pool = want_big ? &free_tables : &free_tables_big;
    }
    bool recycled_tbl = !pool->empty();
    uint8_t prev_age_tbl = recycled_tbl ? pool->back()->age : AGE_YOUNG;
    if (recycled_tbl) {
        t = pool->back();
        pool->pop_back();
        if (!pool->empty()) {
            const LTable *nf = pool->back();
            __builtin_prefetch(reinterpret_cast<const char *>(nf), 1, 3);
            __builtin_prefetch(reinterpret_cast<const char *>(nf) + 64, 1, 3);
            __builtin_prefetch(reinterpret_cast<const char *>(nf) + 128, 1, 3);
            __builtin_prefetch(reinterpret_cast<const char *>(nf) + 192, 1, 3);
        }
        //------------------ a recycled table must not still pin a VM table it was copied from
        const uint16_t prev_flags_g = t->flags;
        if ((prev_flags_g & LFLAG_VM_ORIGIN) && clx_table_release_ptr)
            clx_table_release_ptr(this, t);
        if (!want_compact && !want_big && t->array && t->array != t->small_array) {
            //------------------ small creation drew big (small list drained): free the array it will never use instead of parking it
            table_free_array(t->array, t->array_types, t->small_array);
            t->array_cap = 0;
        }
        t->metatable = nullptr;
        if (want_compact)
            t->flags = static_cast<uint16_t>((prev_flags_g & ~(LFLAG_WEAK | LFLAG_SMALL_DYNAMIC | LFLAG_TABLE_META_MASK)) | LFLAG_COMPACT);
        else
            t->flags = static_cast<uint16_t>(prev_flags_g & ~(LFLAG_COMPACT | LFLAG_WEAK | LFLAG_SMALL_DYNAMIC | LFLAG_TABLE_META_MASK));
        if (t->shape && t->shape != table_shape_root())
            table_clear_props(t, t->shape->slot_count);
        t->shape = table_shape_root();
        t->prop_version = 0;
        if (t->ext) {
            table_ext_reset_reuse(t->ext, (prev_flags_g & LFLAG_TABLE_META_MASK) != 0);
        }
        allocated_bytes += table_alloc_bytes(t);
    } else {
        t = slab_alloc_table(want_compact);
        allocated_bytes += table_alloc_bytes(t);
    }

    if (asize > 0) {
        if (asize <= 2) {

            table_free_array(t->array, t->array_types, t->small_array);
            t->array = t->small_array;
            t->array_types = t->small_array_types;
            t->array_size = asize;
            t->array_cap = asize;
            t->array_types[0] = ValueType::Nil;
            t->array_types[1] = ValueType::Nil;
        } else if (t->array_cap >= asize) {
            t->array_size = asize;
            std::fill(t->array_types, t->array_types + asize, ValueType::Nil);
            t->array_cap = asize;
        } else {
            table_free_array(t->array, t->array_types, t->small_array);
            table_alloc_array(t->array, t->array_types, asize);
            t->array_size = asize;
            t->array_cap = asize;
        }
    } else {
        table_free_array(t->array, t->array_types, t->small_array);
        t->array_size = 0;
        t->array_cap = 0;
        t->flags &= ~LFLAG_SMALL_DYNAMIC;
    }
    t->array_lim = 0;

    allocated_bytes += table_heap_bytes(t);

    if (hsize > 0)
        t->presize_hash(hsize);

    t->type = static_cast<uint8_t>(Table);
    t->marked = 0;
    t->age = AGE_YOUNG;
    if (recycled_tbl && prev_age_tbl != AGE_YOUNG && (gc_phase == GCPhase::Sweeping || gc_minor_active)) {

        t->flags |= LFLAG_GC_PIN;
        gc_pinned.push(t);
    }

    t->next = allocated_objects;
    allocated_objects = t;
    gc_recent.push(t);
    gc_birth_mark(t);

    object_count++;
    return LValue(Table, t);
}

//------------------ LState::create_closure — allocate a closure
clx::LValue clx::LState::create_closure(CFunctionType func, LTable *env, std::vector<LUpValue> gc_cells) {
    gc_maybe_collect();

    LCFunction *f;
    bool recycled_fn = (free_functions != nullptr);
    uint8_t prev_age_fn = recycled_fn ? free_functions->age : AGE_YOUNG;
    if (free_functions) {
        f = free_functions;
        free_functions = static_cast<LCFunction *>(free_functions->next);
        f->func = std::move(func);
        f->lua_body = false;
        f->fast_unwind_safe = false;
        f->env = env ? env : _G;
        f->marked = 0;
        f->gc_cells = std::move(gc_cells);
    } else {
        f = new LCFunction(std::move(func));
        f->env = env ? env : _G;
        f->gc_cells = std::move(gc_cells);
        allocated_bytes += sizeof(LCFunction);
    }

    auto *fnptr = f->func.target<MultiValue (*)(LState *, const LValue *, size_t)>();
    f->direct = fnptr ? *fnptr : nullptr;
    f->box = f->func.box.get();
    f->invoke = f->func.invoke;
    f->invoke_one = f->func.invoke_one;
    f->box_free = nullptr;
    f->lua_body = false;
    f->self_ref = LValue();
    f->type = static_cast<uint8_t>(Function);
    f->marked = 0;
    f->age = AGE_YOUNG;
    if (recycled_fn && prev_age_fn != AGE_YOUNG && (gc_phase == GCPhase::Sweeping || gc_minor_active)) {

        f->flags |= LFLAG_GC_PIN;
        gc_pinned.push(f);
    }
    f->next = allocated_objects;
    allocated_objects = f;
    gc_recent.push(f);
    gc_birth_mark(f);
    object_count++;
    return clx::LValue(Function, f);
}

clx::LValue clx::LState::create_closure_lua(
    CFunctionType func, LTable *env, std::vector<LUpValue> gc_cells, bool fast_unwind_safe) {
    LValue fn = create_closure(std::move(func), env, std::move(gc_cells));
    LCFunction *f = static_cast<LCFunction *>(fn.as_pointer());
    f->lua_body = true;
    f->fast_unwind_safe = fast_unwind_safe;
    return fn;
}

clx::LValue clx::LState::create_native_closure(
    void *state, CFunctionType::InvokeFn invoke, void (*state_free)(void *)) {
    gc_maybe_collect();

    LCFunction *f;
    bool recycled_fn = (free_functions != nullptr);
    uint8_t prev_age_fn = recycled_fn ? free_functions->age : AGE_YOUNG;
    if (free_functions) {
        f = free_functions;
        free_functions = static_cast<LCFunction *>(free_functions->next);
        if (free_functions)
            __builtin_prefetch(free_functions, 1, 3);
        f->env = _G;
        f->marked = 0;
        f->gc_cells.clear();
    } else {
        f = new LCFunction(CFunctionType());
        f->env = _G;
        allocated_bytes += sizeof(LCFunction);
    }
    f->direct = nullptr;
    f->box = state;
    f->invoke = invoke;
    f->invoke_one = nullptr;
    f->box_free = state_free;
    f->lua_body = false;
    f->fast_unwind_safe = false;
    f->self_ref = LValue();
    f->type = static_cast<uint8_t>(Function);
    f->marked = 0;
    f->age = AGE_YOUNG;
    if (recycled_fn && prev_age_fn != AGE_YOUNG && (gc_phase == GCPhase::Sweeping || gc_minor_active)) {
        f->flags |= LFLAG_GC_PIN;
        gc_pinned.push(f);
    }
    f->next = allocated_objects;
    allocated_objects = f;
    gc_recent.push(f);
    gc_birth_mark(f);
    object_count++;
    return clx::LValue(Function, f);
}

//------------------ newuserdata — allocate userdata
LValue newuserdata(LState *L, size_t size) {
    L->gc_maybe_collect();

    char *mem = new char[sizeof(LUserdata) + size];
    LUserdata *ud = reinterpret_cast<LUserdata *>(mem);
    ud->type = static_cast<uint8_t>(UserData);
    ud->marked = 0;
    ud->flags = 0;
    ud->age = AGE_YOUNG;
    ud->metatable = nullptr;
    ud->meta_next = nullptr;
    ud->uservalue = LValue();
    ud->size = size;

    ud->next = L->allocated_objects;
    L->allocated_objects = ud;
    L->live_userdata.insert(ud);
    L->gc_recent.push(ud);
    L->gc_birth_mark(ud);
    L->object_count++;
    L->allocated_bytes += sizeof(LUserdata) + size;
    return LValue(UserData, ud);
}

//------------------ get_global — get global variable
LValue get_global(LState *L, const char *name) {
    LValue val = L->_G->gettable(LValue(L->intern_string(name)));
    return val.type != Nil ? val : LValue();
}

//------------------ set_global — set global variable
void set_global(LState *L, const char *name, const LValue &val) {
    LValue key = LValue(L->intern_string(name));
    gc_barrier_table(L, L->_G, val);
    if (key.is_gc_obj())
        gc_barrier_table(L, L->_G, key);
    L->_G->settable(key, val);
}

//------------------ open — create Lua state
extern thread_local LState *clx_current_L;
thread_local LState *clx_current_L = nullptr;

thread_local uint32_t clx_chain_epoch = 1;
thread_local LShapeLookupCacheEntry clx_shape_lookup_cache[LSHAPE_LOOKUP_CACHE] = {};

//------------------ next_table_ext_id: one process-wide serial for table ext method-cache identities
static std::atomic<uint64_t> table_ext_serial{1};
uint64_t next_table_ext_id() {
    return table_ext_serial.fetch_add(1, std::memory_order_relaxed);
}

//------------------ open_bare: create a Lua state without registering any std library, for filtered registration
LState *open_bare(int argc, char *argv[]) {
    LState *L = new LState();
    clx_current_L = L;

    LThread *main_th = new LThread();
    main_th->state = L;
    main_th->is_main = true;
    main_th->status = THREAD_RUNNING;
#if defined(_WIN32)
    main_th->fiber = ConvertThreadToFiber(nullptr);
    main_th->stack_low = L->stack_low;
#elif (defined(__APPLE__) || defined(__linux__)) && (defined(__aarch64__) || defined(__x86_64__))
    clx_coro_save(&main_th->ctx);
#else
    getcontext(&main_th->ctx);
#endif
    L->main_thread = main_th;
    L->running_thread = main_th;

    if (argc > 0 && argv) {
        LValue arg_table = L->create_table(argc);
        LTable *t = static_cast<LTable *>(arg_table.as_pointer());
        for (int i = 0; i < argc; ++i) {
            t->settable(LValue(static_cast<int64_t>(i)), LValue(L->intern_string(argv[i])));
        }
        L->_G->settable(LValue(L->intern_string("arg")), arg_table);
    }

    return L;
}

//------------------ open — create Lua state with the full minimal std set (legacy behavior)
LState *open(int argc, char *argv[]) {
    LState *L = open_bare(argc, argv);
    luastd_base(L);
    luastd_package(L);
    return L;
}

//------------------ close — close Lua state
void close(LState *L) {
    if (clx_current_L == L)
        clx_current_L = nullptr;
#if defined(_WIN32)
    ConvertFiberToThread();
#endif
    delete L;
}

}
