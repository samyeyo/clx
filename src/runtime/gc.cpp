// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  gc.cpp · Generational garbage collector    │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include "clx_runtime.h"
#include "internal.h"
#include "vm/vm_convert.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace clx {

void (*clx_mark_vm_proxies_ptr)(LState *clx_L, LState::GCStack &wl) = nullptr;
void (*clx_free_vm_proxy_ptr)(LState *clx_L, LHeader *proxy) = nullptr;
void (*clx_table_release_ptr)(LState *L, LTable *t) = nullptr;

extern thread_local LState *clx_current_L;
extern thread_local const LValue *clx_unwinding_error;

//------------------ release_table -- drop a converted table's VM-side reference before it is recycled
static void release_table(LState *L, LTable *t) {
    const uint16_t fl = t->flags;
    if ((fl & LFLAG_VM_ORIGIN) && clx_table_release_ptr)
        clx_table_release_ptr(L, t);
    if ((fl & LFLAG_WEAK) && t->ext) {
        t->ext->weak_mode = 0;
        t->ext->weak_stamp = 0;
        t->ext->weak_meta = nullptr;
    }
}

#define GC_SUB(TAG, PTR, amt)                                                                                          \
    do {                                                                                                               \
        if (static_cast<size_t>(amt) > allocated_bytes)                                                                \
            allocated_bytes = 0;                                                                                       \
        else                                                                                                           \
            allocated_bytes -= (amt);                                                                                  \
    } while (0)

//------------------ shared sweep helpers — used by both the incremental major sweep (gc_step)

static void gc_dispose_swept(LState *L, LHeader *curr) {
    auto &GC_SUB = L->allocated_bytes;
    (void)GC_SUB;
    curr->flags &= ~(LFLAG_REMEMBERED | LFLAG_GC_PIN | LFLAG_FINALIZABLE);
    //------------------ old-byte accounting only changes when an OLD object dies: skip the size computation otherwise
    if (curr->age == AGE_OLD)
        L->gc_update_old_bytes(curr, AGE_OLD, AGE_YOUNG);
    if (curr->flags & LFLAG_VM_PROXY) {
        if (clx_free_vm_proxy_ptr)
            clx_free_vm_proxy_ptr(L, curr);
    } else if (curr->type == static_cast<uint8_t>(Table)) {
        LTable *t = static_cast<LTable *>(curr);
        release_table(L, t);
        meta_list_remove(L, t);
        const size_t tbl_bytes = table_alloc_bytes(t) + table_heap_bytes(t);
        if (tbl_bytes > L->allocated_bytes)
            L->allocated_bytes = 0;
        else
            L->allocated_bytes -= tbl_bytes;
        if (t->ext && !(t->flags & (LFLAG_COMPACT | LFLAG_ARENA))) {
            LTableExt *ex = t->ext;
            t->ext = nullptr;
            ex->free_next = L->free_exts;
            L->free_exts = ex;
        }
        t->array_size = 0;
        t->array_lim = 0;
        if (t->flags & LFLAG_GC_MARKED) {
            if (L->gc_finalizer_marks)
                --L->gc_finalizer_marks;
        }
        t->flags &= ~(LFLAG_GC_MARKED | LFLAG_FINALIZABLE);
        if (t->flags & LFLAG_COMPACT)
            L->free_tables_compact.push_back(t);
        else if (t->array && t->array != t->small_array)
            L->free_tables_big.push_back(t);
        else
            L->free_tables.push_back(t);
    } else if (curr->type == static_cast<uint8_t>(Function)) {
        LCFunction *f = static_cast<LCFunction *>(curr);
        if (f->box_free) {
            f->box_free(f->box);
            f->box_free = nullptr;
        }
        f->func = nullptr;
        f->direct = nullptr;
        f->invoke = nullptr;
        f->invoke_one = nullptr;
        f->box = nullptr;
        f->env = nullptr;
        f->self_ref = LValue();
        f->gc_cells.clear();
        f->next = L->free_functions;
        L->free_functions = f;
        //------------------ the object keeps its bytes on free_functions, so the charge taken at creation comes off here
        if (sizeof(LCFunction) > L->allocated_bytes)
            L->allocated_bytes = 0;
        else
            L->allocated_bytes -= sizeof(LCFunction);
    } else if (curr->type == static_cast<uint8_t>(Thread)) {
        LThread *th = static_cast<LThread *>(curr);
        size_t th_bytes = sizeof(LThread) + th->stack_bytes;
        if (th_bytes > L->allocated_bytes)
            L->allocated_bytes = 0;
        else
            L->allocated_bytes -= th_bytes;
#if defined(_WIN32)
        if (th->fiber && L->free_fiber_threads < kMaxPooledFibers) {
            L->free_fiber_threads++;
        } else {
            if (th->fiber)
                DeleteFiber(th->fiber);
            th->fiber = nullptr;
            th->fiber_started = false;
            th->stack_low = nullptr;
            th->stack_capacity = 0;
        }
#endif
        th->next = L->free_threads;
        L->free_threads = th;
    } else if (curr->type == static_cast<uint8_t>(UserData)) {
        LUserdata *ud = static_cast<LUserdata *>(curr);
        meta_ud_list_remove(L, ud);
        if (ud->flags & LFLAG_GC_MARKED) {
            if (L->gc_finalizer_marks)
                --L->gc_finalizer_marks;
        }
        size_t ud_bytes = sizeof(LUserdata) + ud->size;
        if (ud_bytes > L->allocated_bytes)
            L->allocated_bytes = 0;
        else
            L->allocated_bytes -= ud_bytes;
        L->live_userdata.erase(ud);
        delete[] reinterpret_cast<char *>(ud);
    }
}

//------------------ gc_queue_finalizable: move a dead finalizable object from the heap chain to its finalizer queue
static void gc_queue_finalizable(LState *L, LHeader *h) {
    if (h->type == static_cast<uint8_t>(Table)) {
        LTable *t = static_cast<LTable *>(h);
        t->next = L->gc_finalizable;
        L->gc_finalizable = t;
    } else if (h->type == static_cast<uint8_t>(UserData)) {
        LUserdata *ud = static_cast<LUserdata *>(h);
        ud->next = L->gc_finalizable_ud;
        L->gc_finalizable_ud = ud;
    }
}

//------------------ gc_restore_finalized: a finalized object is reachable until the next cycle decides it is garbage
static void gc_restore_finalized(LState *L, LHeader *h) {
    h->flags &= ~LFLAG_FINALIZABLE;
    if (h->age == AGE_OLD) {
        h->next = L->old_objects;
        L->old_objects = h;
    } else {
        h->next = L->allocated_objects;
        L->allocated_objects = h;
    }
}

static void gc_drain_finalizables(LState *L) {
    while (L->gc_finalizable) {
        LTable *t = static_cast<LTable *>(L->gc_finalizable);
        L->gc_finalizable = static_cast<LHeader *>(t->next);
        //------------------ clear the registration before __gc, as udata2finalize does: a finalizer that reinstalls a __gc metatable arms the object again, and one that does not runs no second finalizer
        bool finalize = (t->flags & LFLAG_GC_MARKED) != 0;
        if (finalize && L->gc_finalizer_marks)
            --L->gc_finalizer_marks;
        t->flags &= ~(LFLAG_GC_MARKED | LFLAG_FINALIZABLE);
        if (finalize)
            L->invoke_gc_finalizer(t, "GC_Finalizer");
        gc_restore_finalized(L, t);
    }
    L->gc_finalizable = nullptr;
    while (L->gc_finalizable_ud) {
        LUserdata *ud = static_cast<LUserdata *>(L->gc_finalizable_ud);
        L->gc_finalizable_ud = static_cast<LHeader *>(ud->next);
        bool finalize = (ud->flags & LFLAG_GC_MARKED) != 0;
        if (finalize && L->gc_finalizer_marks)
            --L->gc_finalizer_marks;
        ud->flags &= ~(LFLAG_GC_MARKED | LFLAG_FINALIZABLE);
        if (finalize)
            L->invoke_gc_finalizer(ud, "GC_Finalizer");
        gc_restore_finalized(L, ud);
    }
    L->gc_finalizable_ud = nullptr;
}

//------------------ LState::gc_remember — record an old-generation owner for the next minor
void LState::gc_remember(LHeader *owner) {
    if (owner->flags & LFLAG_REMEMBERED)
        return;
    owner->flags |= LFLAG_REMEMBERED;
    gc_remembered.push_back(owner);
}

//------------------ GCStack growth (cold) + reserve/free
void LState::gc_stack_grow(LState::GCStack *s) {
    size_t ncap = s->cap ? s->cap * 2 : 1024;
    LHeader **nd = static_cast<LHeader **>(std::realloc(s->data, ncap * sizeof(LHeader *)));
    if (!nd)
        throw std::bad_alloc();
    s->data = nd;
    s->cap = ncap;
}

void LState::GCStack::reserve(size_t n) {
    if (n <= cap)
        return;
    LHeader **nd = static_cast<LHeader **>(std::realloc(data, n * sizeof(LHeader *)));
    if (!nd)
        throw std::bad_alloc();
    data = nd;
    cap = n;
}

void LState::GCStack::free() {
    std::free(data);
    data = nullptr;
    top = cap = 0;
}

//------------------ LState::gc_remember_cell — record an upvalue cell for the next minor
void LState::gc_remember_cell(const LUpValue &cell) {
    if (!cell)
        return;
    if (!gc_remembered_cell_set.insert(cell.get()).second)
        return;
    gc_remembered_cells.push_back(cell);
}

//------------------ gc_barrier_header — slow path of the write barrier
void gc_barrier_header(LState *L, LHeader *owner, const LValue &newval) {
    if (!newval.is_gc_obj())
        return;
    if (L->gc_phase == LState::GCPhase::Marking) {
        if (gc_is_marked(owner->marked, L->gc_epoch))
            gc_barrier_mark(L, newval);
        return;
    }
    LHeader *nv = static_cast<LHeader *>(newval.as_pointer());
    if (!nv || nv->age == AGE_OLD)
        return;
    if (owner->age == AGE_OLD || owner->age == AGE_SURVIVOR)
        L->gc_remember(owner);
}

//------------------ gc_barrier_cell — upvalue cell write barrier
void gc_barrier_cell(LState *L, const LUpValue &cell, const LValue &newval) {
    if (!newval.is_gc_obj())
        return;
    if (L->gc_phase == LState::GCPhase::Marking) {
        gc_barrier_mark(L, newval);
        return;
    }
    if (!cell.is_old())
        return;
    LHeader *nv = static_cast<LHeader *>(newval.as_pointer());
    if (!nv || nv->age == AGE_OLD)
        return;
    L->gc_remember_cell(cell);
}

//------------------ mark helpers shared by major and minor marking

//------------------ chain_contains — membership check on one GC chain
static bool chain_contains(LHeader *head, const LHeader *h) {
    for (LHeader *o = head; o; o = o->next)
        if (o == h)
            return true;
    return false;
}

//------------------ gc_mark_interned_string — mark one pooled string for the current major cycle; static literals are never swept
static CLX_INLINE_HOT void gc_mark_interned_string(LState *L, const char *s) {
    if (!s)
        return;
    uint32_t mark;
    clx_memcpy(&mark, s - 12, 4);
    if (mark & CLX_STRING_MARK_STATIC)
        return;
    uint32_t epoch = static_cast<uint32_t>(L->gc_epoch);
    if ((mark & 0x7Fu) == epoch)
        return;
    clx_memcpy(const_cast<char *>(s) - 12, &epoch, 4);
}

//------------------ gc_mark_string_value — mark an interned string LValue (inline short strings carry no header)
static CLX_INLINE_HOT void gc_mark_string_value(LState *L, const LValue &v) {
    uint64_t pay = v.val.payload.u64;
    if ((pay >> 56) != 0 || pay == 0)
        return;
    gc_mark_interned_string(L, static_cast<const char *>(v.val.payload.ptr));
}

static CLX_INLINE_HOT LHeader *gc_mark_value(LState *L, const LValue &v, uint8_t markval) {
    if (v.type == ValueType::String) {
        gc_mark_string_value(L, v);
        return nullptr;
    }
    if (!v.is_gc_obj())
        return nullptr;
    LHeader *h = v.as_pointer();
    if (!h)
        return nullptr;
    if (h->type != static_cast<uint8_t>(v.type))
        return nullptr;
    if (v.type == ValueType::UserData) {

        bool real = chain_contains(L->allocated_objects, h) || chain_contains(L->old_objects, h);
        if (!real)
            return nullptr;
    }
    if (gc_is_marked(h->marked, L->gc_epoch))
        return nullptr;
    h->marked = markval;
    return h;
}

static CLX_INLINE_HOT void gc_push_for_trace(LState::GCStack &wl, LHeader *h, LValue v) {
    ValueType t = v.type;
    if (t == Table || t == Thread || t == Function || t == UserData)
        wl.push(h);
}

//------------------ gc_mark_external_value — mark one value rooted outside the frame chains (a C API stack slot)
void gc_mark_external_value(LState *L, const LValue &v, LState::GCStack &wl) {
    if (v.type == ValueType::String) {
        gc_mark_string_value(L, v);
        return;
    }
    if (!v.is_gc_obj())
        return;
    LHeader *h = v.as_pointer();
    if (!h || h->type != static_cast<uint8_t>(v.type))
        return;
    if (v.type == ValueType::UserData && !L->is_allocated_userdata(h))
        return;
    if (gc_is_marked(h->marked, L->gc_epoch))
        return;
    //------------------ a minor only traces young objects: it never marks an old one
    if (L->gc_minor_active && h->age == AGE_OLD)
        return;
    h->marked = L->gc_epoch;
    gc_push_for_trace(wl, h, v);
}

//------------------ weak_mode_of — cached __mode bits of a table's metatable (1 = weak keys, 2 = weak values)
static uint8_t weak_mode_of(LState *L, LTable *t);
//------------------ weak_clearable — stock clears weak references only to these four kinds (never strings)
static bool weak_clearable(const LValue &v);

static bool gc_trace_table_young(LState *L, LTable *t, LState::GCStack &wl) {
    bool has_nonold = false;
    //------------------ weak entries are not traced through: the weak pass decides them from the strong graph
    uint8_t wm = weak_mode_of(L, t);
    const size_t asz = t->array_size;
    for (size_t i = 0; i < asz; ++i) {
        if (i + 8 < asz) {
            ValueType nt = t->array_types[i + 8];
            if (is_gc_obj_tag(nt))
                __builtin_prefetch(reinterpret_cast<const void *>(t->array[i + 8].payload.u64), 0, 2);
        }
        ValueType ty = t->array_types[i];
        if (ty == Nil || (wm & 2))
            continue;
        if (!is_gc_obj_tag(ty))
            continue;
        LHeader *h = reinterpret_cast<LHeader *>(t->array[i].payload.u64);
        if (!h || h->type != static_cast<uint8_t>(ty))
            continue;
        LValue v(t->array[i], ty);
        if (h->age == AGE_OLD)
            continue;
        has_nonold = true;
        if (gc_is_marked(h->marked, L->gc_epoch))
            continue;
        if (v.type == ValueType::UserData && !L->is_allocated_userdata(h))
            continue;
        h->marked = L->gc_epoch;
        gc_push_for_trace(wl, h, v);
    }
    {
        const LTableShape *dsh = t->shape;
        const LTableProps *dpv = table_props_ro(t);
        if (dsh && dpv) {
            for (uint32_t si = 0; si < dsh->slot_count; ++si) {
                if (dpv->types[si] == Nil)
                    continue;
                LValue v = prop_value(dpv, si);
                if (!v.is_gc_obj())
                    continue;
                LHeader *h = v.as_pointer();
                if (!h || h->type != static_cast<uint8_t>(v.type))
                    continue;
                if (h->age == AGE_OLD)
                    continue;
                has_nonold = true;
                if (gc_is_marked(h->marked, L->gc_epoch))
                    continue;
                if (v.type == ValueType::UserData && !L->is_allocated_userdata(h))
                    continue;
                h->marked = L->gc_epoch;
                gc_push_for_trace(wl, h, v);
            }
        }
    }
    LTableExt *ex = t->ext;
    if (!ex) {
        LTable *mt = tbl_metatable(t);
        if (mt && mt->age != AGE_OLD) {
            has_nonold = true;
            if (!gc_is_marked(mt->marked, L->gc_epoch)) {
                mt->marked = L->gc_epoch;
                wl.push(mt);
            }
        }
        return has_nonold;
    }
    auto trace_entry = [&](const HashEntry &e) {
        if (e.ktype == Nil)
            return;
        for (int which = 0; which < 2; ++which) {
            if (which == 0 ? (wm & 1) : (wm & 3))
                continue;
            LValue v(which == 0 ? e.key : e.val, which == 0 ? e.ktype : e.vtype);
            if (!v.is_gc_obj())
                continue;
            LHeader *h = v.as_pointer();
            if (!h || h->type != static_cast<uint8_t>(v.type))
                continue;
            if (h->age == AGE_OLD)
                continue;
            has_nonold = true;
            if (gc_is_marked(h->marked, L->gc_epoch))
                continue;
            if (v.type == ValueType::UserData && !L->is_allocated_userdata(h))
                continue;
            h->marked = L->gc_epoch;
            gc_push_for_trace(wl, h, v);
        }
    };
    if (ex->hash_bitmap) {
        size_t words = (ex->hash_size + 63) / 64;
        for (size_t w = 0; w < words; ++w) {
            uint64_t bits = ex->hash_bitmap[w];
            while (bits) {
                size_t b = static_cast<size_t>(clx_ctzll(bits));
                bits &= bits - 1;
                size_t _i = (w << 6) + b;
                if (_i >= ex->hash_size)
                    break;
                trace_entry(ex->entries[_i]);
            }
        }
    } else {
        for (size_t _i = 0; _i < ex->hash_size; ++_i)
            trace_entry(ex->entries[_i]);
    }
    LTable *mt = tbl_metatable(t);
    if (mt && mt->age != AGE_OLD && !gc_is_marked(mt->marked, L->gc_epoch)) {
        has_nonold = true;
        mt->marked = L->gc_epoch;
        wl.push(mt);
    } else if (mt && mt->age != AGE_OLD) {
        has_nonold = true;
    }
    return has_nonold;
}

static CLX_INLINE_HOT bool gc_mark_young(LState *L, const LValue &v, LState::GCStack &wl) {
    if (!v.is_gc_obj())
        return false;
    LHeader *h = v.as_pointer();
    if (!h || h->type != static_cast<uint8_t>(v.type) || h->age == AGE_OLD)
        return false;
    if (gc_is_marked(h->marked, L->gc_epoch))
        return true;
    if (v.type == ValueType::UserData && !L->is_allocated_userdata(h))
        return true;
    h->marked = L->gc_epoch;
    gc_push_for_trace(wl, h, v);
    return true;
}

static bool gc_trace_thread_young(LState *L, LThread *th, LState::GCStack &wl) {
    bool has_nonold = false;
    auto one = [&](const LValue &v) {
        if (gc_mark_young(L, v, wl))
            has_nonold = true;
    };
    one(th->function);
    if (th->caller)
        one(LValue(Thread, th->caller));
    for (size_t i = 0; i < th->yield_args.count; ++i)
        one(th->yield_args[i]);
    for (size_t i = 0; i < th->resume_args.count; ++i)
        one(th->resume_args[i]);
    gc_walk_roots(th->top_root, one);
    return has_nonold;
}

static bool gc_trace_function_young(LState *L, LCFunction *f, LState::GCStack &wl) {
    bool has_nonold = false;
    if (f->env) {
        LValue envv(Table, f->env);
        if (gc_mark_young(L, envv, wl))
            has_nonold = true;
    }
    for (const LUpValue &c : f->gc_cells)
        if (c && gc_mark_young(L, *c, wl))
            has_nonold = true;
    return has_nonold;
}

//------------------ is_allocated_userdata: membership check on both GC chains, plus the userdata whose __gc is running
bool LState::is_allocated_userdata(const LHeader *h) const {
    return live_userdata.find(h) != live_userdata.end();
}

//------------------ gc_trace_remember_nonold_children — write-barrier catch-up for

static void gc_trace_remember_nonold_children(LTable *t) {
    LState *L = clx_current_L;
    if (!L)
        return;
    for (size_t i = 0; i < t->array_size; ++i) {
        if (t->array_types[i] == Nil)
            continue;
        LValue v(t->array[i], t->array_types[i]);
        if (!v.is_gc_obj())
            continue;
        LHeader *h = v.as_pointer();
        if (h && h->type == static_cast<uint8_t>(v.type) && h->age != AGE_OLD) {
            L->gc_remember(t);
            return;
        }
    }
    if (t->ext) {
        for (size_t i = 0; i < t->ext->hash_size; ++i) {
            HashEntry &e = t->ext->entries[i];
            if (e.ktype == Nil)
                continue;
            for (int which = 0; which < 2; ++which) {
                LValue v(which == 0 ? e.key : e.val, which == 0 ? e.ktype : e.vtype);
                if (!v.is_gc_obj())
                    continue;
                LHeader *h = v.as_pointer();
                if (h && h->type == static_cast<uint8_t>(v.type) && h->age != AGE_OLD) {
                    L->gc_remember(t);
                    return;
                }
            }
        }
    }
    LTable *mt = tbl_metatable(t);
    if (mt && mt->age != AGE_OLD)
        L->gc_remember(t);
}

//------------------ LState::gc_clear_stale_marks — clear every object mark before the epoch counter wraps
void LState::gc_clear_stale_marks() {
    for (LHeader *o = allocated_objects; o; o = o->next)
        o->marked = 0;
    for (LHeader *o = old_objects; o; o = o->next)
        o->marked = 0;
    for (FuncArena *ar = active_arenas; ar; ar = ar->next_active)
        for (LTable *at = ar->tables; at; at = static_cast<LTable *>(at->next))
            at->marked = 0;
    if (main_thread)
        main_thread->marked = 0;
}

//------------------ LState::gc_minor — young-generation collection (generational mode)

void LState::gc_minor() {
    ensure_gc_buffers();
    //------------------ re-entrancy guard: draining finalizables runs Lua, which may allocate and re-enter collection
    if (gc_minor_active)
        return;
    ++gc_stats_minors;
    gc_minor_active = true;
    if (gc_stats_remembered_high < gc_remembered.size())
        gc_stats_remembered_high = gc_remembered.size();
    auto &wl = gc_worklist;
    wl.clear();
    //------------------ open a new epoch: every mark left on the heap by the previous collection is stale
    //------------------ now, so only objects the sweep never visits need clearing.
    gc_advance_epoch();
    for (FuncArena *ar = active_arenas; ar; ar = ar->next_active)
        for (LTable *at = ar->tables; at; at = static_cast<LTable *>(at->next))
            at->marked = 0;
    //------------------ the main thread is on neither GC chain, so a stale mark would skip its stashed root chain
    if (main_thread)
        main_thread->marked = 0;

    auto push_if_needed = [&](const LValue &v) {
        if (!v.is_gc_obj())
            return;
        LHeader *h = v.as_pointer();
        if (!h || h->type != static_cast<uint8_t>(v.type) || h->age == AGE_OLD || gc_is_marked(h->marked, gc_epoch))
            return;
        if (v.type == ValueType::UserData && !is_allocated_userdata(h))
            return;
        h->marked = gc_epoch;
        gc_push_for_trace(wl, h, v);
    };

    //------------------ roots: root-frame chain, state threads, permanent roots
    if (_G)
        push_if_needed(LValue(Table, _G));
    if (current_func)
        push_if_needed(LValue(Function, current_func));
    if (package_table)
        push_if_needed(LValue(Table, package_table));
    if (io_file_metatable)
        push_if_needed(LValue(Table, io_file_metatable));
    if (main_thread)
        push_if_needed(LValue(Thread, main_thread));
    if (running_thread && running_thread != main_thread)
        push_if_needed(LValue(Thread, running_thread));
    gc_walk_roots(top_root, push_if_needed);
    for (CapiRootNode *cr = capi_roots; cr; cr = cr->next)
        if (cr->mark)
            cr->mark(cr, this, wl);
    for (const LValue &r : permanent_roots)
        push_if_needed(r);

    //------------------ roots: metatables set through debug.setmetatable plus the debug registry
    if (string_metatable)
        push_if_needed(LValue(Table, string_metatable));
    for (LTable *mt : type_metatables)
        if (mt)
            push_if_needed(LValue(Table, mt));
    if (registry)
        push_if_needed(LValue(Table, registry));

    //------------------ roots: VM proxy wrappers and bridged callables, reachable only through the VM's own object graph
    if (clx_mark_vm_proxies_ptr)
        clx_mark_vm_proxies_ptr(this, wl);

    //------------------ roots: gc_recent is cleared because plain reachability decides those objects now

    gc_recent.clear();

    //------------------ roots: remembered old-generation owners and upvalue cells.

    for (LHeader *owner : gc_remembered) {
        if (!(owner->flags & LFLAG_REMEMBERED))
            continue;
        if (owner->flags & LFLAG_VM_PROXY)
            continue;
        if (owner->age != AGE_OLD) {
            if (!gc_is_marked(owner->marked, gc_epoch)) {
                owner->marked = gc_epoch;
                if (owner->type == static_cast<uint8_t>(Table) || owner->type == static_cast<uint8_t>(Thread)
                    || owner->type == static_cast<uint8_t>(Function) || owner->type == static_cast<uint8_t>(UserData))
                    wl.push(owner);
            }
        } else if (owner->type == static_cast<uint8_t>(Table)) {

            if (!gc_trace_table_young(this, static_cast<LTable *>(owner), wl))
                owner->flags &= ~LFLAG_REMEMBERED;
        } else if (owner->type == static_cast<uint8_t>(UserData)) {
            LUserdata *ud = static_cast<LUserdata *>(owner);
            bool keeps_young = false;
            if (ud->metatable && ud->metatable->age != AGE_OLD) {
                keeps_young = true;
                if (!gc_is_marked(ud->metatable->marked, gc_epoch)) {
                    ud->metatable->marked = gc_epoch;
                    wl.push(ud->metatable);
                }
            }
            if (ud->uservalue.is_gc_obj()) {
                LHeader *vh = ud->uservalue.as_pointer();
                if (vh && vh->age != AGE_OLD) {
                    keeps_young = true;
                    if (!gc_is_marked(vh->marked, gc_epoch)) {
                        vh->marked = gc_epoch;
                        wl.push(vh);
                    }
                }
            }
            if (!keeps_young)
                owner->flags &= ~LFLAG_REMEMBERED;
        } else if (owner->type == static_cast<uint8_t>(Thread)) {

            if (!gc_trace_thread_young(this, static_cast<LThread *>(owner), wl))
                owner->flags &= ~LFLAG_REMEMBERED;
        } else if (owner->type == static_cast<uint8_t>(Function)) {

            if (!gc_trace_function_young(this, static_cast<LCFunction *>(owner), wl))
                owner->flags &= ~LFLAG_REMEMBERED;
        } else {
            owner->flags &= ~LFLAG_REMEMBERED;
        }
    }
    for (const LUpValue &cell : gc_remembered_cells)
        if (cell)
            push_if_needed(*cell);

    //------------------ trace: descend only into YOUNG children

    bool meta_protected = false;
    bool finalizer_checked = false;
    std::vector<LHeader *> finalizing;
    while (!wl.empty() || !meta_protected || !finalizer_checked) {
        if (wl.empty()) {
            if (!meta_protected) {
                meta_protected = true;
                for (LTable *obj = metatabled_tables; obj; obj = obj->ext->meta_next) {
                    if (gc_is_marked(obj->marked, gc_epoch) || (obj->flags & LFLAG_VM_PROXY))
                        continue;
                    LTable *mt = tbl_metatable(obj);
                    if (!mt || gc_is_marked(mt->marked, gc_epoch) || mt->age == AGE_OLD)
                        continue;
                    mt->marked = gc_epoch;
                    wl.push(mt);
                }
                for (LUserdata *ud = metatabled_ud; ud; ud = ud->meta_next) {
                    if (gc_is_marked(ud->marked, gc_epoch))
                        continue;
                    LTable *mt = ud->metatable;
                    if (!mt || gc_is_marked(mt->marked, gc_epoch) || mt->age == AGE_OLD)
                        continue;
                    mt->marked = gc_epoch;
                    wl.push(mt);
                }
                continue;
            }
            if (!finalizer_checked) {
                finalizer_checked = true;
                if (gc_finalizer_marks == 0)
                    continue;
                for (LTable *o = metatabled_tables; o; o = o->ext->meta_next) {
                    if (o->age == AGE_OLD || (o->flags & (LFLAG_FINALIZABLE | LFLAG_GC_MARKED)) != LFLAG_GC_MARKED)
                        continue;
                    if (gc_is_marked(o->marked, gc_epoch))
                        continue;
                    if (o->age != AGE_SURVIVOR && (o->flags & (LFLAG_GC_PIN | LFLAG_REMEMBERED)))
                        continue;
                    o->flags |= LFLAG_FINALIZABLE;
                    finalizing.push_back(o);
                }
                for (LUserdata *o = metatabled_ud; o; o = o->meta_next) {
                    if (o->age == AGE_OLD || (o->flags & (LFLAG_FINALIZABLE | LFLAG_GC_MARKED)) != LFLAG_GC_MARKED)
                        continue;
                    if (gc_is_marked(o->marked, gc_epoch))
                        continue;
                    if (o->age != AGE_SURVIVOR && (o->flags & (LFLAG_GC_PIN | LFLAG_REMEMBERED)))
                        continue;
                    o->flags |= LFLAG_FINALIZABLE;
                    finalizing.push_back(o);
                }
                for (LHeader *o : finalizing) {
                    o->marked = gc_epoch;
                    wl.push(o);
                }
                continue;
            }
        }
        LHeader *curr = wl.back();
        wl.pop_back();
        if (curr->flags & LFLAG_VM_PROXY)
            continue;
        if (curr->type == static_cast<uint8_t>(Table)) {
            gc_trace_table_young(this, static_cast<LTable *>(curr), wl);
        } else if (curr->type == static_cast<uint8_t>(Thread)) {
            gc_trace_thread_young(this, static_cast<LThread *>(curr), wl);
        } else if (curr->type == static_cast<uint8_t>(Function)) {
            gc_trace_function_young(this, static_cast<LCFunction *>(curr), wl);
        }

        else if (curr->type == static_cast<uint8_t>(UserData)) {
            LUserdata *ud = static_cast<LUserdata *>(curr);
            if (ud->metatable && ud->metatable->age != AGE_OLD && !gc_is_marked(ud->metatable->marked, gc_epoch)) {
                ud->metatable->marked = gc_epoch;
                wl.push(ud->metatable);
            }
            if (ud->uservalue.is_gc_obj()) {
                LHeader *vh = ud->uservalue.as_pointer();
                if (vh && vh->age != AGE_OLD && !gc_is_marked(vh->marked, gc_epoch)) {
                    vh->marked = gc_epoch;
                    wl.push(vh);
                }
            }
        }
    }

    //------------------ weak tables: a young key this cycle did not reach is dead; weak-keyed tables are ephemerons
    if (metatabled_tables) {
        auto weak_dead_young = [&](const LValue &v) {
            if (!weak_clearable(v))
                return false;
            LHeader *h = v.as_pointer();
            if (!h || h->type != static_cast<uint8_t>(v.type))
                return false;
            return h->age != AGE_OLD && !gc_is_marked(h->marked, gc_epoch);
        };
        auto trace_young = [&](LHeader *start) {
            if (!gc_is_marked(start->marked, gc_epoch)) {
                start->marked = gc_epoch;
                wl.push(start);
            }
            while (!wl.empty()) {
                LHeader *curr = wl.back();
                wl.pop_back();
                if (curr->flags & LFLAG_VM_PROXY)
                    continue;
                if (curr->type == static_cast<uint8_t>(Table))
                    gc_trace_table_young(this, static_cast<LTable *>(curr), wl);
                else if (curr->type == static_cast<uint8_t>(Thread))
                    gc_trace_thread_young(this, static_cast<LThread *>(curr), wl);
                else if (curr->type == static_cast<uint8_t>(Function))
                    gc_trace_function_young(this, static_cast<LCFunction *>(curr), wl);
            }
        };
        for (;;) {
            bool progress = false;
            for (LTable *obj = metatabled_tables; obj; obj = obj->ext->meta_next) {
                LTableExt *ex = obj->ext;
                if (!ex || weak_mode_of(this, obj) != 1)
                    continue;
                for (size_t _i = 0; _i < obj->array_size; ++_i) {
                    if (obj->array_types[_i] == Nil)
                        continue;
                    LValue v(obj->array[_i], obj->array_types[_i]);
                    if (!weak_clearable(v) || gc_is_marked(v.as_pointer()->marked, gc_epoch))
                        continue;
                    if (v.as_pointer()->age == AGE_OLD)
                        continue;
                    trace_young(v.as_pointer());
                    progress = true;
                }
                for (size_t _i = 0; _i < ex->hash_size; ++_i) {
                    if (ex->entries[_i].ktype == Nil)
                        continue;
                    if (weak_dead_young(LValue(ex->entries[_i].key, ex->entries[_i].ktype)))
                        continue;
                    LValue v(ex->entries[_i].val, ex->entries[_i].vtype);
                    if (!weak_clearable(v) || gc_is_marked(v.as_pointer()->marked, gc_epoch))
                        continue;
                    if (v.as_pointer()->age == AGE_OLD)
                        continue;
                    trace_young(v.as_pointer());
                    progress = true;
                }
            }
            if (!progress)
                break;
        }
        for (LTable *obj = metatabled_tables; obj; obj = obj->ext->meta_next) {
            LTableExt *ex = obj->ext;
            if (!ex)
                continue;
            uint8_t wm = weak_mode_of(this, obj);
            if (!wm)
                continue;
            if (wm & 2) {
                for (size_t _i = 0; _i < obj->array_size; ++_i) {
                    if (obj->array_types[_i] == Nil)
                        continue;
                    if (!weak_dead_young(LValue(obj->array[_i], obj->array_types[_i])))
                        continue;
                    obj->array[_i] = TValue();
                    obj->array_types[_i] = Nil;
                    if (obj->array_lim > _i)
                        obj->array_lim = _i;
                }
            }
            if (ex->hash_size == 0)
                continue;
            bool removed = false;
            for (size_t _i = 0; _i < ex->hash_size; ++_i) {
                HashEntry &e = ex->entries[_i];
                if (e.ktype == Nil)
                    continue;
                bool dead = false;
                if (wm & 1)
                    dead = weak_dead_young(LValue(e.key, e.ktype));
                if (!dead && (wm & 2))
                    dead = weak_dead_young(LValue(e.val, e.vtype));
                if (!dead)
                    continue;
                e.key.payload.u64 = tombstone_payload(LValue(e.key, e.ktype));
                e.ktype = Nil;
                e.val = TValue();
                e.vtype = Nil;
                ex->hash_count--;
                ex->hash_tombs++;
                if (ex->hash_bitmap)
                    ex->hash_bitmap[_i / 64] &= ~(1ULL << (_i % 64));
                removed = true;
            }
            if (removed)
                ex->hash_version++;
        }
    }

    //------------------ single walk over the allocation chain: age/promote, then free.

    //------------------ promoted_tables: tables that survived this minor; they are scanned only when a young object stays young, because a promoted child cannot need a remembered owner
    std::vector<LTable *> promoted_tables;
    size_t young_kept = 0;

    auto age_and_promote = [&](LHeader *h) {
        uint8_t from = h->age;
        uint8_t to = (from == AGE_YOUNG) ? AGE_SURVIVOR : AGE_OLD;
        //------------------ young->survivor promotion never moves old-bytes: only survivor->old pays for the size
        if (to == AGE_OLD)
            gc_update_old_bytes(h, from, to);
        h->age = to;

        if (to == AGE_OLD && h->marked == gc_epoch && !(h->flags & LFLAG_VM_PROXY)) {
            if (h->type == static_cast<uint8_t>(Table)) {
                promoted_tables.push_back(static_cast<LTable *>(h));
            } else if (h->type == static_cast<uint8_t>(UserData)) {
                LUserdata *ud = static_cast<LUserdata *>(h);
                bool young_child = ud->metatable && ud->metatable->age != AGE_OLD;
                if (ud->uservalue.is_gc_obj()) {
                    LHeader *vh = ud->uservalue.as_pointer();
                    if (vh && vh->age != AGE_OLD)
                        young_child = true;
                }
                if (young_child)
                    gc_remember(ud);
            } else if (h->type == static_cast<uint8_t>(Thread)) {
                LThread *th = static_cast<LThread *>(h);
                auto needs_root = [&](const LValue &v) {
                    if (!v.is_gc_obj())
                        return false;
                    LHeader *ch = v.as_pointer();
                    return ch && ch->type == static_cast<uint8_t>(v.type) && ch->age != AGE_OLD;
                };
                bool young_ref = needs_root(th->function);
                if (th->caller && needs_root(LValue(Thread, th->caller)))
                    young_ref = true;
                for (size_t i = 0; !young_ref && i < th->yield_args.count; ++i)
                    if (needs_root(th->yield_args[i]))
                        young_ref = true;
                for (size_t i = 0; !young_ref && i < th->resume_args.count; ++i)
                    if (needs_root(th->resume_args[i]))
                        young_ref = true;
                gc_walk_roots(th->top_root, [&](const LValue &v) {
                    if (!young_ref && needs_root(v))
                        young_ref = true;
                });
                if (young_ref)
                    gc_remember(th);
            } else if (h->type == static_cast<uint8_t>(Function)) {
                LCFunction *fn = static_cast<LCFunction *>(h);
                if (fn->env && fn->env->age != AGE_OLD)
                    gc_remember(fn);
                for (const LUpValue &c : fn->gc_cells) {
                    c.mark_old();
                    if (c && c->is_gc_obj()) {
                        LHeader *ch = static_cast<LHeader *>(c->as_pointer());
                        if (ch && ch->type == static_cast<uint8_t>(c->type) && ch->age != AGE_OLD)
                            gc_remember_cell(c);
                    }
                }
            }
        }
    };

    //------------------ single walk over the allocation chain: age/promote,

    size_t before_sweep = allocated_bytes;
    LHeader **link = &allocated_objects;
    while (*link) {
        LHeader *o = *link;
        //------------------ read the chain link once up front: disposal overwrites it on the free-list push; prefetch the next object so its header load overlaps this object's sweep work
        LHeader *next_obj = o->next;
        if (next_obj) {
            __builtin_prefetch(reinterpret_cast<const char *>(next_obj), 0, 3);
            __builtin_prefetch(reinterpret_cast<const char *>(next_obj) + 64, 0, 3);
        }
        if (o->flags & LFLAG_FINALIZABLE) {
            *link = next_obj;
            gc_queue_finalizable(this, o);
            if (object_count)
                --object_count;
            continue;
        }
        if (o->age == AGE_OLD) {
            //------------------ should not happen (promotions move to old_objects); kept as a safety net
            *link = next_obj;
            o->next = old_objects;
            old_objects = o;
            continue;
        }
        if (o->marked == gc_epoch) {
            age_and_promote(o);
            if (o->age == AGE_OLD) {
                //------------------ segregate: minors never walk old_objects, killing the per-minor re-walk of the long-lived set
                *link = next_obj;
                o->next = old_objects;
                old_objects = o;
            } else {
                link = &o->next;
            }
        } else if (o->age == AGE_SURVIVOR) {
            gc_dispose_swept(this, o);
            *link = next_obj;
            object_count--;
        } else if (!(o->flags & (LFLAG_GC_PIN | LFLAG_REMEMBERED))) {
            //------------------ dead young: unmarked after gc_recent was cleared, so garbage; pinned objects are spared
            gc_dispose_swept(this, o);
            *link = next_obj;
            object_count--;
        } else {
            if (o->age != AGE_OLD)
                ++young_kept;
            link = &o->next;
        }
    }
    if (young_kept) {
        for (LTable *t : promoted_tables)
            gc_trace_remember_nonold_children(t);
    }
    gc_stats_minor_freed += (before_sweep > allocated_bytes) ? (before_sweep - allocated_bytes) : 0;

    //------------------ drop stale remembered entries and pins: this sweep cleared their mark bits

    {
        size_t w = 0;
        for (size_t i = 0; i < gc_remembered.size(); ++i) {
            LHeader *h = gc_remembered[i];
            if (h->flags & LFLAG_REMEMBERED) {
                gc_remembered[w++] = h;
            } else {
                h->flags &= ~LFLAG_REMEMBERED;
            }
        }
        gc_remembered.resize(w);
        w = 0;
        for (size_t i = 0; i < gc_remembered_cells.size(); ++i) {
            const LUpValue &cell = gc_remembered_cells[i];
            if (cell && cell->is_gc_obj()) {
                LHeader *ch = static_cast<LHeader *>(cell->as_pointer());
                if (ch && ch->type == static_cast<uint8_t>(cell->type) && ch->age != AGE_OLD
                    && (cell->type != ValueType::UserData || is_allocated_userdata(ch))) {
                    gc_remembered_cells[w++] = cell;
                    continue;
                }
            }
        }
        gc_remembered_cells.resize(w);
        gc_remembered_cell_set.clear();
        for (const LUpValue &cell : gc_remembered_cells)
            gc_remembered_cell_set.insert(cell.get());
        for (size_t _pi = 0; _pi < gc_pinned.top; ++_pi)
            gc_pinned.data[_pi]->flags &= ~LFLAG_GC_PIN;
        gc_pinned.clear();
    }

    //------------------ rebuild pacing state
    gc_recent.clear();

    //------------------ drain finalizables after every minor, not just the incremental major, so __gc never stalls

    if (gc_finalizable || gc_finalizable_ud)
        gc_drain_finalizables(this);

    gc_bytes_at_minor = allocated_bytes;
    gc_minor_active = false;

    //------------------ adaptive minor pacing: next trigger is about one heap-full, with hysteresis on the way down

    if (!gc_minor_threshold_env) {
        size_t next = allocated_bytes;
        size_t floor = gc_minor_threshold / 2;
        if (next < floor)
            next = floor;
        if (next < kMinorThresholdMin)
            next = kMinorThresholdMin;
        if (next > kMinorThresholdMax)
            next = kMinorThresholdMax;
        gc_minor_threshold = next;
    }

    //------------------ major scheduling: if the old set outgrew its budget, the next

    gc_major_pending = (gc_old_bytes >= gc_major_threshold);

    wl.clear();
}

//------------------ LState::gc_step: incremental step, 'size' scales the work done, zero meaning 'finish a cycle'
bool LState::gc_step(int64_t size) {
    ensure_gc_buffers();
    if (size == 0) {
        if (gc_phase == GCPhase::Sweeping)
            while (!gc_step(-1))
                ;
        collect_garbage();
        return true;
    }

    size_t budget = GC_STEP_BUDGET;
    if (size > 0) {
        size_t scaled = static_cast<size_t>((size * static_cast<int64_t>(gc_stepmul)) / 8);
        budget = scaled ? scaled : 1;
    }

    if (gc_phase != GCPhase::Sweeping) {
        if (gc_draining || gc_minor_active)
            return true;
        size_t mark_budget = budget;
        if (size < 0) {
            //------------------ pace the mark by allocation: about one traced object per 24 bytes allocated keeps the mark well inside one major threshold, so its garbage never outgrows the old bound
            size_t delta = allocated_bytes > gc_mark_bytes ? allocated_bytes - gc_mark_bytes : 0;
            gc_mark_bytes = allocated_bytes;
            mark_budget = 1 + delta / 24;
            if (mark_budget > 4096)
                mark_budget = 4096;
        }
        if (!gc_mark_run(mark_budget))
            return false;
        if (gc_phase != GCPhase::Sweeping)
            return true;
    }
    LHeader *curr = gc_sweep_cursor;
    LHeader *prev = gc_prev;

    while (curr && budget--) {
        LHeader *next_obj = curr->next;
        bool pending_final = (curr->flags & LFLAG_FINALIZABLE) != 0;

        if (pending_final || (!gc_is_marked(curr->marked, gc_epoch) && !(curr->flags & (LFLAG_REMEMBERED | LFLAG_GC_PIN)))) {
            if (prev) {
                prev->next = next_obj;
            } else {
                if (curr != allocated_objects) {
                    LHeader *h = allocated_objects;
                    while (h && h->next != curr)
                        h = h->next;
                    if (h) {
                        h->next = next_obj;
                        prev = h;
                    }
                } else {
                    allocated_objects = next_obj;
                }
            }
            if (pending_final)
                gc_queue_finalizable(this, curr);
            else
                gc_dispose_swept(this, curr);
            curr = next_obj;
        } else {
            if (gc_mode == GCMode::Generational && curr->age != AGE_OLD && !(curr->flags & LFLAG_REMEMBERED)
                && !(curr->flags & LFLAG_GC_PIN)) {
                bool promoting_to_old = curr->age == AGE_SURVIVOR;
                gc_update_old_bytes(curr, curr->age, AGE_OLD);
                curr->age = AGE_OLD;
                if ((promoting_to_old || curr->type == static_cast<uint8_t>(Function)) && curr->marked == gc_epoch) {
                    if (curr->type == static_cast<uint8_t>(Table))
                        gc_trace_remember_nonold_children(static_cast<LTable *>(curr));
                    else if (curr->type == static_cast<uint8_t>(Function)) {
                        LCFunction *fn = static_cast<LCFunction *>(curr);
                        if (fn->env && fn->env->age != AGE_OLD)
                            gc_remember(fn);
                        for (const LUpValue &c : fn->gc_cells) {
                            c.mark_old();
                            if (c && c->is_gc_obj()) {
                                LHeader *ch = static_cast<LHeader *>(c->as_pointer());
                                if (ch && ch->type == static_cast<uint8_t>(c->type) && ch->age != AGE_OLD)
                                    gc_remember_cell(c);
                            }
                        }
                    }
                }
            }
            object_count++;
            if (curr->age == AGE_OLD) {
                //------------------ unlink to old_objects while sweeping: minors walk only allocated_objects,
                //------------------ so leaving an old object here would force the end-of-cycle O(heap) pass.
                bool unlinked = true;
                if (prev) {
                    prev->next = next_obj;
                } else if (curr == allocated_objects) {
                    allocated_objects = next_obj;
                } else {
                    LHeader *h = allocated_objects;
                    while (h && h->next != curr)
                        h = h->next;
                    if (h) {
                        h->next = next_obj;
                        prev = h;
                    } else {
                        unlinked = false;
                    }
                }
                if (unlinked) {
                    curr->next = old_objects;
                    old_objects = curr;
                } else {
                    prev = curr;
                }
                curr = next_obj;
            } else {
                prev = curr;
                curr = next_obj;
            }
        }
    }

    gc_sweep_cursor = curr;
    gc_prev = prev;

    if (!gc_sweep_cursor) {
        if (gc_draining)
            return true;
        gc_draining = true;
        gc_drain_finalizables(this);
        gc_sweep_strings();
        gc_prev = nullptr;
        gc_phase = GCPhase::Idle;

        if (gc_mode == GCMode::Generational) {

            gc_bytes_at_minor = allocated_bytes;
        }
        if (gc_major_bytes_before > allocated_bytes)
            gc_stats_major_freed += gc_major_bytes_before - allocated_bytes;
        gc_major_bytes_before = allocated_bytes;

        size_t live = allocated_bytes;
        //------------------ Pacing: one collection is a synchronous mark+sweep of O(heap), so

        size_t headroom = std::clamp(live, size_t(1 * 1024 * 1024), size_t(256 * 1024 * 1024));
        gc_bytes_threshold = live + headroom;
        gc_draining = false;
        return true;
    }
    return false;
}

//------------------ LState::collect_garbage — full mark-sweep collection (entry point)

void LState::collect_garbage() {
    ensure_gc_buffers();
    //------------------ re-entrancy guard: a __gc that calls collectgarbage() must not start a full collection mid-drain
    if (gc_minor_active)
        return;
    gc_no_string_grace = true;
    if (gc_mode == GCMode::Generational && !gc_draining && gc_phase == GCPhase::Idle)
        gc_minor();
    collect_garbage_full();
    gc_no_string_grace = false;
    if (gc_mode == GCMode::Generational)
        gc_major_pending = false;
}

static uint8_t weak_mode_of(LState *L, LTable *t) {
    LTable *mt = tbl_metatable(t);
    if (!mt)
        return 0;
    LTableExt *ex = t->ext;
    uint32_t stamp = mt->ext ? mt->ext->hash_version : 0;
    if (ex && ex->weak_meta == mt && ex->weak_stamp == stamp)
        return ex->weak_mode;
    uint8_t mode = 0;
    LValue mv = mt->gettable(L->str_mode);
    if (mv.type == ValueType::String) {
        const char *s = mv.as_string();
        uint32_t len = mv.string_len();
        for (uint32_t i = 0; i < len; ++i) {
            if (s[i] == 'k')
                mode |= 1;
            else if (s[i] == 'v')
                mode |= 2;
        }
    }
    if (ex) {
        ex->weak_mode = mode;
        ex->weak_meta = mt;
        ex->weak_stamp = stamp;
    }
    return mode;
}

//------------------ weak_clearable — stock clears weak references only to these four kinds (never strings)
static bool weak_clearable(const LValue &v) {
    ValueType t = v.type;
    return t == Table || t == Thread || t == Function || t == UserData;
}

//------------------ weak_dead — a clearable value that this mark did not reach
static bool weak_dead(const LValue &v, uint8_t epoch) {
    if (!weak_clearable(v))
        return false;
    LHeader *h = v.as_pointer();
    return h && h->type == static_cast<uint8_t>(v.type) && !gc_is_marked(h->marked, epoch);
}

//------------------ LState::gc_sweep_strings — rebuild the pool after a major mark: keep static literals and epoch-marked strings
void LState::gc_sweep_strings() {
    StringPool &pool = string_pool;
    if (pool.image_only)
        return;
    size_t old_cap = pool.capacity;
    size_t kept = 0;
    size_t live = 0;
    size_t reclaimed = 0;
    bool removed_any = false;
    uint32_t epoch = static_cast<uint32_t>(gc_epoch) & 0x7Fu;
    for (size_t i = 0; i < old_cap; ++i) {
        const char *b = pool.slots[i].baked;
        if (!b)
            continue;
        uint32_t mark = clx_string_mark(b);
        if (mark & CLX_STRING_MARK_STATIC) {
            kept++;
            continue;
        }
        if (mark == 0) {
            if (gc_no_string_grace)
                continue;
            clx_string_set_mark(b, epoch);
        } else if ((mark & 0x7Fu) != epoch) {
            continue;
        }
        kept++;
        if (clx_string_flags(b) & CLX_STRING_FLAG_CHARGED)
            live += static_cast<size_t>(clx_string_header_word(b, 8)) + 32;
    }
    if (kept == pool.count && live == pool.live_bytes) {
        pool.live_bytes = live;
        //------------------ string reclamation is opportunistic: do not force a major collection for live strings below 32MB
        size_t threshold = live * 4;
        if (threshold < live + 1024 * 1024)
            threshold = live + 1024 * 1024;
        if (threshold < 32 * 1024 * 1024)
            threshold = 32 * 1024 * 1024;
        if (threshold <= live)
            threshold = live + 8 * 1024 * 1024;
        gc_string_threshold = threshold;
        return;
    }
    size_t new_cap = 64;
    while (new_cap < kept * 2 + 1)
        new_cap <<= 1;
    StringPool::Slot *new_slots = new StringPool::Slot[new_cap]();
    size_t new_mask = new_cap - 1;
    for (size_t i = 0; i < old_cap; ++i) {
        char *b = pool.slots[i].baked;
        if (!b)
            continue;
        uint32_t mark = clx_string_mark(b);
        bool keep = (mark & CLX_STRING_MARK_STATIC) || (mark & 0x7Fu) == epoch;
        if (mark == 0 && !gc_no_string_grace)
            keep = true;
        if (!keep) {
            removed_any = true;
            uint32_t len = clx_string_header_word(b, 8);
            if (clx_string_flags(b) & CLX_STRING_FLAG_CHARGED)
                reclaimed += static_cast<size_t>(len) + 32;
            size_t total = (16 + static_cast<size_t>(len) + 1 + 15) & ~size_t(15);
            pool.arena.deallocate(b - 16, total);
            continue;
        }
        uint32_t hash_low = clx_string_header_word(b, 0);
        size_t idx = static_cast<size_t>(hash_low) & new_mask;
        while (new_slots[idx].baked)
            idx = (idx + 1) & new_mask;
        new_slots[idx].baked = b;
    }
    if (pool.owns_slots)
        delete[] pool.slots;
    pool.slots = new_slots;
    pool.capacity = new_cap;
    pool.count = kept;
    pool.owns_slots = true;
    pool.image_only = false;
    pool.live_bytes = live;
    pool.clear_short_cache();
    if (removed_any) {
        clx_chain_epoch++;
        std::memset(clx_shape_lookup_cache, 0, sizeof(clx_shape_lookup_cache));
        std::memset(shape_transition_cache, 0, sizeof(shape_transition_cache));
    }
    if (reclaimed > allocated_bytes)
        allocated_bytes = 0;
    else
        allocated_bytes -= reclaimed;
    size_t threshold = live * 4;
    if (threshold < live + 1024 * 1024)
        threshold = live + 1024 * 1024;
    if (threshold < 32 * 1024 * 1024)
        threshold = 32 * 1024 * 1024;
    if (threshold <= live)
        threshold = live + 8 * 1024 * 1024;
    gc_string_threshold = threshold;
}

//------------------ LState::gc_mark_run — advances a mark from every root and arms the incremental sweep
bool LState::gc_mark_run(size_t budget) {
    if (gc_draining)
        return true;
    auto &wl = gc_worklist;

    auto mark_gc = [&](LValue v, uint8_t mark) -> LHeader * { return gc_mark_value(this, v, mark); };
    auto push_if_needed = [&](LValue v) {
        LHeader *h = mark_gc(v, gc_epoch);
        if (!h)
            return;
        ValueType t = v.type;
        if (t == Table || t == Thread || t == Function || t == UserData)
            wl.push(h);
    };

    auto scan_roots = [&]() {
    if (_G)
        push_if_needed(LValue(Table, _G));
    if (current_func)
        push_if_needed(LValue(Function, current_func));
    if (package_table)
        push_if_needed(LValue(Table, package_table));
    if (io_file_metatable)
        push_if_needed(LValue(Table, io_file_metatable));
    if (main_thread)
        push_if_needed(LValue(Thread, main_thread));
    if (running_thread && running_thread != main_thread)
        push_if_needed(LValue(Thread, running_thread));
    gc_walk_roots(top_root, push_if_needed);
    for (CapiRootNode *cr = capi_roots; cr; cr = cr->next)
        if (cr->mark)
            cr->mark(cr, this, wl);

    for (const LValue &r : permanent_roots)
        push_if_needed(r);

    //------------------ roots: metatables set through debug.setmetatable plus the debug registry
    if (string_metatable)
        push_if_needed(LValue(Table, string_metatable));
    for (LTable *mt : type_metatables)
        if (mt)
            push_if_needed(LValue(Table, mt));
    if (registry)
        push_if_needed(LValue(Table, registry));
    {
        LValue *string_fields[] = { &str_index, &str_newindex, &str_gc, &str_mode, &str_call, &str_close,
            &str_pairs, &str_tostring, &str_len, &str_eq, &str_lt, &str_le, &str_concat, &str_add, &str_sub,
            &str_mul, &str_div, &str_mod, &str_idiv, &str_pow, &str_unm, &str_band, &str_bor, &str_bxor,
            &str_shl, &str_shr, &str_bnot, &str_metatable, &str_name, &str_ipairs, &str_next, &str_ipairs_iter };
        for (LValue *sf : string_fields)
            push_if_needed(*sf);
        for (LValue &tn : type_names)
            push_if_needed(tn);
        push_if_needed(str_true);
        push_if_needed(str_false);
        if (has_close_err)
            push_if_needed(close_err);
        if (clx_unwinding_error && clx_current_L == this)
            push_if_needed(*clx_unwinding_error);
    }

    if (!gc_recent.empty()) {
        for (size_t _ri = 0; _ri < gc_recent.top; ++_ri) {
            LHeader *h = gc_recent.data[_ri];
            if (gc_is_marked(h->marked, gc_epoch))
                continue;
            h->marked = gc_epoch;
            uint8_t ty = h->type;
            if (ty == static_cast<uint8_t>(Table) || ty == static_cast<uint8_t>(Thread)
                || ty == static_cast<uint8_t>(Function) || ty == static_cast<uint8_t>(UserData))
                wl.push(h);
        }
        gc_recent.clear();
    }

    if (clx_mark_vm_proxies_ptr)
        clx_mark_vm_proxies_ptr(this, wl);
    };

    if (gc_phase == GCPhase::Idle) {
        while (old_objects) {
            LHeader *o = old_objects;
            old_objects = o->next;
            o->next = allocated_objects;
            allocated_objects = o;
        }
        wl.clear();
        gc_advance_epoch();
        for (FuncArena *ar = active_arenas; ar; ar = ar->next_active)
            for (LTable *at = ar->tables; at; at = static_cast<LTable *>(at->next))
                at->marked = 0;
        if (main_thread)
            main_thread->marked = 0;
        gc_weak_tables.clear();
        gc_mark_remarked = false;
        gc_major_bytes_before = allocated_bytes;
        ++gc_stats_collects;
        gc_phase = GCPhase::Marking;
        gc_mark_bytes = allocated_bytes;
        scan_roots();
    } else if (gc_phase != GCPhase::Marking) {
        return true;
    }

    //------------------ left: objects this step may trace; the worklist itself lives on across steps
    size_t left = budget;
    bool mark_stopped = false;

    auto propagate = [&]() {
    while (!wl.empty()) {
        if (left == 0) {
            mark_stopped = true;
            return;
        }
        if (left != SIZE_MAX)
            --left;
        LHeader *curr = wl.back();
        wl.pop_back();

        if (curr->flags & LFLAG_VM_PROXY) {
            continue;
        }

        if (curr->type == static_cast<uint8_t>(Table)) {
            LTable *t = static_cast<LTable *>(curr);
            uint8_t wm = weak_mode_of(this, t);
            if (wm) {
                gc_weak_tables.push_back(t);
            }
            //------------------ weak values are not traced from the array part: integer keys are always alive
            if (!(wm & 2)) {
                const uint8_t *types_raw = reinterpret_cast<const uint8_t *>(t->array_types);
                size_t i = 0;
#if defined(CLX_HAS_AVX2)
                const __m256i zero256 = _mm256_setzero_si256();
                for (; i + 32 <= t->array_size; i += 32) {
                    __m256i types = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(types_raw + i));
                    __m256i cmp = _mm256_cmpeq_epi8(types, zero256);
                    uint32_t mask = ~_mm256_movemask_epi8(cmp);
                    while (mask) {
                        int bit = clx_ctz(mask);
                        push_if_needed(LValue(t->array[i + bit], t->array_types[i + bit]));
                        mask &= mask - 1;
                    }
                }
                for (; i + 16 <= t->array_size; i += 16) {
                    __m128i types = _mm_loadu_si128(reinterpret_cast<const __m128i *>(types_raw + i));
                    __m128i cmp = _mm_cmpeq_epi8(types, _mm_setzero_si128());
                    uint32_t mask = static_cast<uint32_t>(~_mm_movemask_epi8(cmp)) & 0xFFFF;
                    while (mask) {
                        int bit = clx_ctz(mask);
                        push_if_needed(LValue(t->array[i + bit], t->array_types[i + bit]));
                        mask &= mask - 1;
                    }
                }
#elif defined(CLX_HAS_SSE2)
                const __m128i zero = _mm_setzero_si128();
                for (; i + 16 <= t->array_size; i += 16) {
                    __m128i types = _mm_loadu_si128(reinterpret_cast<const __m128i *>(types_raw + i));
                    __m128i cmp = _mm_cmpeq_epi8(types, zero);
                    uint32_t mask = static_cast<uint32_t>(~_mm_movemask_epi8(cmp)) & 0xFFFF;
                    while (mask) {
                        int bit = clx_ctz(mask);
                        push_if_needed(LValue(t->array[i + bit], t->array_types[i + bit]));
                        mask &= mask - 1;
                    }
                }
#elif defined(CLX_HAS_NEON)
                const uint8x16_t zero = vdupq_n_u8(0);
                for (; i + 16 <= t->array_size; i += 16) {
                    uint8x16_t types = vld1q_u8(types_raw + i);
                    uint8x16_t cmp = vceqq_u8(types, zero);
                    uint8_t lane_vals[16];
                    vst1q_u8(lane_vals, vmvnq_u8(cmp));
                    for (int k = 0; k < 16; ++k) {
                        if (lane_vals[k])
                            push_if_needed(LValue(t->array[i + k], t->array_types[i + k]));
                    }
                }
#endif
                for (; i < t->array_size; ++i)
                    push_if_needed(LValue(t->array[i], t->array_types[i]));
            } else {
                for (size_t _i = 0; _i < t->array_size; ++_i)
                    if (t->array_types[_i] == ValueType::String)
                        push_if_needed(LValue(t->array[_i], t->array_types[_i]));
            }
            {
                const LTableShape *dsh = t->shape;
                const LTableProps *dpv = table_props_ro(t);
                if (dsh && dpv) {
                    for (uint32_t si = 0; si < dsh->slot_count; ++si) {
                        if (dpv->types[si] == Nil)
                            continue;
                        push_if_needed(prop_value(dpv, si));
                    }
                }
            }
            LTableExt *ex = t->ext;
            bool weak_k = (wm & 1) != 0;
            bool weak_v = (wm & 2) != 0;
            if (ex)                    {
                if (ex->hash_bitmap) {
                    size_t bm_words = (ex->hash_size + 63) / 64;
                    size_t seen = 0;
                    for (size_t word = 0; word < bm_words; ++word) {
                        uint64_t bits = ex->hash_bitmap[word];
                        while (bits) {
                            size_t idx = word * 64 + clx_ctzll(bits);
                            if (idx >= ex->hash_size)
                                break;
                            ++seen;
                            if ((!weak_k || ex->entries[idx].ktype == ValueType::String)
                                && !(ex->entries[idx].vtype == ValueType::Nil && ex->entries[idx].ktype == ValueType::String))
                                push_if_needed(LValue(ex->entries[idx].key, ex->entries[idx].ktype));
                            if ((!weak_k && !weak_v) || (weak_v && ex->entries[idx].vtype == ValueType::String))
                                push_if_needed(LValue(ex->entries[idx].val, ex->entries[idx].vtype));
                            bits &= bits - 1;
                        }
                    }
                    (void)seen;
                } else {
                    for (size_t _i = 0; _i < ex->hash_size; ++_i) {
                        if (ex->entries[_i].ktype == Nil)
                            continue;
                        if (ex->entries[_i].vtype == ValueType::Nil && ex->entries[_i].ktype == ValueType::String)
                            continue;
                        if (!weak_k || ex->entries[_i].ktype == ValueType::String)
                            push_if_needed(LValue(ex->entries[_i].key, ex->entries[_i].ktype));
                        if ((!weak_k && !weak_v) || (weak_v && ex->entries[_i].vtype == ValueType::String))
                            push_if_needed(LValue(ex->entries[_i].val, ex->entries[_i].vtype));
                    }
                }
            }
            LTable *mt = tbl_metatable(t);
            if (mt && !gc_is_marked(mt->marked, gc_epoch)) {
                mt->marked = gc_epoch;
                wl.push(mt);
            }
        } else if (curr->type == static_cast<uint8_t>(Thread)) {
            LThread *th = static_cast<LThread *>(curr);
            push_if_needed(th->function);
            if (th->caller)
                push_if_needed(LValue(Thread, th->caller));
            for (size_t i = 0; i < th->yield_args.count; ++i)
                push_if_needed(th->yield_args[i]);
            for (size_t i = 0; i < th->resume_args.count; ++i)
                push_if_needed(th->resume_args[i]);
            gc_walk_roots(th->top_root, push_if_needed);
        } else if (curr->type == static_cast<uint8_t>(Function)) {
            LCFunction *f = static_cast<LCFunction *>(curr);
            if (f->env)
                push_if_needed(LValue(Table, f->env));
            for (const LUpValue &cell : f->gc_cells)
                if (cell)
                    push_if_needed(*cell);
        } else if (curr->type == static_cast<uint8_t>(UserData)) {
            LUserdata *ud = static_cast<LUserdata *>(curr);
            if (ud->metatable && !gc_is_marked(ud->metatable->marked, gc_epoch)) {
                ud->metatable->marked = gc_epoch;
                wl.push(ud->metatable);
            }
            push_if_needed(ud->uservalue);
        }
    }
    };

    propagate();
    if (mark_stopped)
        return false;

    left = SIZE_MAX;
    if (!gc_mark_remarked) {
        gc_mark_remarked = true;
        scan_roots();
        propagate();
    }

    //------------------ weak-keyed tables are ephemerons: values are marked in rounds until nothing new appears
    auto process_weak = [&]() {
    if (!gc_weak_tables.empty()) {
        for (;;) {
            size_t before_size = gc_weak_tables.size();
            bool progress = false;
            for (size_t ti = 0; ti < gc_weak_tables.size(); ++ti) {
                LTable *t = gc_weak_tables[ti];
                LTableExt *ex = t->ext;
                if (!ex || ex->weak_mode != 1)
                    continue;
                size_t before = wl.size();
                for (size_t _i = 0; _i < t->array_size; ++_i)
                    if (t->array_types[_i] != Nil)
                        push_if_needed(LValue(t->array[_i], t->array_types[_i]));
                for (size_t _i = 0; _i < ex->hash_size; ++_i) {
                    if (ex->entries[_i].ktype == Nil)
                        continue;
                    if (ex->entries[_i].vtype == ValueType::Nil && ex->entries[_i].ktype == ValueType::String)
                        continue;
                    LValue k(ex->entries[_i].key, ex->entries[_i].ktype);
                    if (k.type == ValueType::String)
                        push_if_needed(k);
                    if (weak_dead(k, gc_epoch))
                        continue;
                    push_if_needed(LValue(ex->entries[_i].val, ex->entries[_i].vtype));
                }
                if (wl.size() > before)
                    progress = true;
            }
            propagate();
            if (!progress && gc_weak_tables.size() == before_size)
                break;
        }
        for (size_t ti = 0; ti < gc_weak_tables.size(); ++ti) {
            LTable *t = gc_weak_tables[ti];
            LTableExt *ex = t->ext;
            if (!ex || !ex->weak_mode)
                continue;
            bool weak_k = (ex->weak_mode & 1) != 0;
            bool weak_v = (ex->weak_mode & 2) != 0;
            if (weak_v) {
                for (size_t _i = 0; _i < t->array_size; ++_i) {
                    if (t->array_types[_i] == Nil)
                        continue;
                    if (!weak_dead(LValue(t->array[_i], t->array_types[_i]), gc_epoch))
                        continue;
                    t->array[_i] = TValue();
                    t->array_types[_i] = Nil;
                    if (t->array_lim > _i)
                        t->array_lim = _i;
                }
            }
            if (ex->hash_size == 0)
                continue;
            bool removed = false;
            for (size_t _i = 0; _i < ex->hash_size; ++_i) {
                HashEntry &e = ex->entries[_i];
                if (e.ktype == Nil)
                    continue;
                bool dead = false;
                if (weak_k)
                    dead = weak_dead(LValue(e.key, e.ktype), gc_epoch);
                if (!dead && weak_v)
                    dead = weak_dead(LValue(e.val, e.vtype), gc_epoch);
                if (!dead)
                    continue;
                e.key.payload.u64 = tombstone_payload(LValue(e.key, e.ktype));
                e.ktype = Nil;
                e.val = TValue();
                e.vtype = Nil;
                ex->hash_count--;
                ex->hash_tombs++;
                if (ex->hash_bitmap)
                    ex->hash_bitmap[_i / 64] &= ~(1ULL << (_i % 64));
                removed = true;
            }
            if (removed)
                ex->hash_version++;
        }
    }
    };
    process_weak();

    //------------------ unreachable finalizable objects stay live through this cycle: mark their graph before sweep
    std::vector<LHeader *> finalizing;
    if (gc_finalizer_marks != 0) {
        for (LHeader *o = allocated_objects; o; o = o->next) {
            if (gc_is_marked(o->marked, gc_epoch))
                continue;
            if (o->flags & (LFLAG_FINALIZABLE | LFLAG_VM_PROXY | LFLAG_GC_PIN))
                continue;
            if (!(o->flags & LFLAG_GC_MARKED))
                continue;
            if (o->type != static_cast<uint8_t>(Table) && o->type != static_cast<uint8_t>(UserData))
                continue;
            o->flags |= LFLAG_FINALIZABLE;
            finalizing.push_back(o);
        }
    }
    if (!finalizing.empty()) {
        for (LHeader *o : finalizing) {
            if (!gc_is_marked(o->marked, gc_epoch)) {
                o->marked = gc_epoch;
                wl.push(o);
            }
        }
        propagate();
        process_weak();
    }

    std::vector<LHeader *> protect_wl;
    for (LTable *obj = metatabled_tables; obj; obj = obj->ext->meta_next) {
        if (!gc_is_marked(obj->marked, gc_epoch) && !(obj->flags & LFLAG_VM_PROXY)) {
            LTable *mt = tbl_metatable(obj);
            if (mt && !gc_is_marked(mt->marked, gc_epoch)) {
                mt->marked = gc_protect_mark();
                protect_wl.push_back(mt);
            }
        }
    }
    for (LUserdata *ud = metatabled_ud; ud; ud = ud->meta_next) {
        if (!gc_is_marked(ud->marked, gc_epoch)) {
            LTable *mt = ud->metatable;
            if (mt && !gc_is_marked(mt->marked, gc_epoch)) {
                mt->marked = gc_protect_mark();
                protect_wl.push_back(mt);
            }
        }
    }
    while (!protect_wl.empty()) {
        LHeader *curr = protect_wl.back();
        protect_wl.pop_back();
        if (curr->type == static_cast<uint8_t>(Table)) {
            LTable *tt = static_cast<LTable *>(curr);
            {
                const uint8_t *types_raw = reinterpret_cast<const uint8_t *>(tt->array_types);
                size_t i = 0;
#if defined(CLX_HAS_AVX2)
                const __m256i zero256 = _mm256_setzero_si256();
                for (; i + 32 <= tt->array_size; i += 32) {
                    __m256i types = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(types_raw + i));
                    __m256i cmp = _mm256_cmpeq_epi8(types, zero256);
                    uint32_t mask = ~_mm256_movemask_epi8(cmp);
                    while (mask) {
                        int bit = clx_ctz(mask);
                        LValue v = LValue(tt->array[i + bit], tt->array_types[i + bit]);
                        if (LHeader *h = mark_gc(v, gc_protect_mark()))
                            protect_wl.push_back(h);
                        mask &= mask - 1;
                    }
                }
                for (; i + 16 <= tt->array_size; i += 16) {
                    __m128i types = _mm_loadu_si128(reinterpret_cast<const __m128i *>(types_raw + i));
                    __m128i cmp = _mm_cmpeq_epi8(types, _mm_setzero_si128());
                    uint32_t mask = static_cast<uint32_t>(~_mm_movemask_epi8(cmp)) & 0xFFFF;
                    while (mask) {
                        int bit = clx_ctz(mask);
                        LValue v = LValue(tt->array[i + bit], tt->array_types[i + bit]);
                        if (LHeader *h = mark_gc(v, gc_protect_mark()))
                            protect_wl.push_back(h);
                        mask &= mask - 1;
                    }
                }
#elif defined(CLX_HAS_SSE2)
                const __m128i zero = _mm_setzero_si128();
                for (; i + 16 <= tt->array_size; i += 16) {
                    __m128i types = _mm_loadu_si128(reinterpret_cast<const __m128i *>(types_raw + i));
                    __m128i cmp = _mm_cmpeq_epi8(types, zero);
                    uint32_t mask = static_cast<uint32_t>(~_mm_movemask_epi8(cmp)) & 0xFFFF;
                    while (mask) {
                        int bit = clx_ctz(mask);
                        LValue v = LValue(tt->array[i + bit], tt->array_types[i + bit]);
                        if (LHeader *h = mark_gc(v, gc_protect_mark()))
                            protect_wl.push_back(h);
                        mask &= mask - 1;
                    }
                }
#elif defined(CLX_HAS_NEON)
                const uint8x16_t zero = vdupq_n_u8(0);
                for (; i + 16 <= tt->array_size; i += 16) {
                    uint8x16_t types = vld1q_u8(types_raw + i);
                    uint8x16_t cmp = vceqq_u8(types, zero);
                    uint8_t lane_vals[16];
                    vst1q_u8(lane_vals, vmvnq_u8(cmp));
                    for (int k = 0; k < 16; ++k) {
                        if (lane_vals[k]) {
                            LValue v = LValue(tt->array[i + k], tt->array_types[i + k]);
                            if (LHeader *h = mark_gc(v, gc_protect_mark()))
                                protect_wl.push_back(h);
                        }
                    }
                }
#endif
                for (; i < tt->array_size; ++i) {
                    LValue v = LValue(tt->array[i], tt->array_types[i]);
                    if (LHeader *h = mark_gc(v, gc_protect_mark()))
                        protect_wl.push_back(h);
                }
            }
            {
                const LTableShape *dsh = tt->shape;
                const LTableProps *dpv = table_props_ro(tt);
                if (dsh && dpv) {
                    for (uint32_t si = 0; si < dsh->slot_count; ++si) {
                        if (dpv->types[si] == Nil)
                            continue;
                        LValue v = prop_value(dpv, si);
                        if (LHeader *h = mark_gc(v, gc_protect_mark()))
                            protect_wl.push_back(h);
                    }
                }
            }
            LTableExt *tt_ex = tt->ext;
            if (tt_ex) {
                if (tt_ex->hash_bitmap) {
                    size_t bm_words = (tt_ex->hash_size + 63) / 64;
                    for (size_t word = 0; word < bm_words; ++word) {
                        uint64_t bits = tt_ex->hash_bitmap[word];
                        while (bits) {
                            size_t idx = word * 64 + clx_ctzll(bits);
                            if (idx >= tt_ex->hash_size)
                                break;
                            LValue kv(tt_ex->entries[idx].key, tt_ex->entries[idx].ktype);
                            for (LValue v : { kv, LValue(tt_ex->entries[idx].val, tt_ex->entries[idx].vtype) }) {
                                if (LHeader *h = mark_gc(v, gc_protect_mark()))
                                    protect_wl.push_back(h);
                            }
                            bits &= bits - 1;
                        }
                    }
                } else {
                    for (size_t _pi = 0; _pi < tt_ex->hash_size; ++_pi) {
                        if (tt_ex->entries[_pi].ktype == Nil)
                            continue;
                        LValue kv(tt_ex->entries[_pi].key, tt_ex->entries[_pi].ktype);
                        for (LValue v : { kv, LValue(tt_ex->entries[_pi].val, tt_ex->entries[_pi].vtype) }) {
                            if (LHeader *h = mark_gc(v, gc_protect_mark()))
                                protect_wl.push_back(h);
                        }
                    }
                }
            }
        }
    }
    //------------------ a major marks from roots, so remembered entries this mark proved dead are dropped before the sweep

    {
        size_t w = 0;
        for (size_t i = 0; i < gc_remembered.size(); ++i) {
            LHeader *h = gc_remembered[i];
            if (!h)
                continue;
            if (gc_is_marked(h->marked, gc_epoch))
                gc_remembered[w++] = h;
            else
                h->flags &= ~LFLAG_REMEMBERED;
        }
        gc_remembered.resize(w);

        size_t wc = 0;
        for (size_t i = 0; i < gc_remembered_cells.size(); ++i) {
            const LUpValue &cell = gc_remembered_cells[i];
            bool live = false;
            if (cell && cell->is_gc_obj()) {
                LHeader *ch = static_cast<LHeader *>(cell->as_pointer());
                live = ch && ch->type == static_cast<uint8_t>(cell->type) && gc_is_marked(ch->marked, gc_epoch);
            }
            if (live)
                gc_remembered_cells[wc++] = cell;
        }
        gc_remembered_cells.resize(wc);
        gc_remembered_cell_set.clear();
        for (size_t i = 0; i < gc_remembered_cells.size(); ++i)
            gc_remembered_cell_set.insert(gc_remembered_cells[i].get());
    }

    gc_phase = GCPhase::Sweeping;
    gc_sweep_cursor = allocated_objects;
    gc_prev = nullptr;
    gc_finalizable = nullptr;
    gc_finalizable_ud = nullptr;
    object_count = 0;
    return true;
}

//------------------ LState::gc_collect_mark — finish a mark synchronously and arm the sweep
void LState::gc_collect_mark() {
    ensure_gc_buffers();
    if (gc_draining || gc_phase == GCPhase::Sweeping)
        return;
    while (!gc_mark_run(SIZE_MAX))
        ;
}

//------------------ LState::collect_garbage_full — mark, then drain the sweep to completion
void LState::collect_garbage_full() {
    if (gc_draining)
        return;
    gc_collect_mark();
    while (!gc_step())
        ;
}

}
