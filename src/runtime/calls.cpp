// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  calls.cpp · Function call dispatch         │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include "clx_runtime.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace clx {

//------------------ kMaxCallChain: stock resolves a '__call' chain iteratively and refuses more than 15 levels
static constexpr int kMaxCallChain = 15;

//------------------ CallChainScope: one '__call' dispatch, popped again when the nested call returns
struct CallChainScope {
    int &depth;

    explicit CallChainScope(int &d)
        : depth(d) {
        ++depth;
    }

    ~CallChainScope() { --depth; }
};

//------------------ ChainReset: a real function ends the chain, so its body starts dispatching at zero
struct ChainReset {
    int &depth;
    int saved;

    explicit ChainReset(int &d)
        : depth(d)
        , saved(d) {
        depth = 0;
    }

    ~ChainReset() { depth = saved; }
};

//------------------ raise_call_error: non-callable value error; a guarded pcall target takes a longjmp path
[[noreturn]] void raise_call_error(LState *L, const LValue &func, const CallSite *cs) {
    char msg[512];
    size_t len = 0;
    bool fits = true;
    auto add = [&](const char *s, size_t n) {
        if (len + n >= sizeof(msg)) {
            fits = false;
            return;
        }
        std::memcpy(msg + len, s, n);
        len += n;
    };
    if (cs && cs->file && cs->file[0] != '\0' && cs->line > 0) {
        add(cs->file, std::strlen(cs->file));
        add(":", 1);
        int64_t line = cs->line;
        char num[24];
        size_t nl = 0;
        do {
            num[nl++] = static_cast<char>('0' + line % 10);
            line /= 10;
        } while (line > 0);
        while (nl > 0)
            add(&num[--nl], 1);
        add(": ", 2);
    }
    add("attempt to call a ", 18);
    const char *tname = VALUE_TYPE_NAMES[static_cast<size_t>(func.type)];
    add(tname, std::strlen(tname));
    add(" value", 6);
    LValue err_obj;
    if (fits) {
        err_obj = LValue(L->intern_string(msg, len));
    } else {
        std::string err_msg;
        if (cs && cs->file && cs->file[0] != '\0' && cs->line > 0) {
            err_msg.reserve(std::strlen(cs->file) + sizeof(": attempt to call a value"));
            err_msg += cs->file;
            err_msg += ':';
            err_msg += std::to_string(cs->line);
            err_msg += ": ";
        }
        err_msg += "attempt to call a ";
        err_msg += tname;
        err_msg += " value";
        err_obj = LValue(L->intern_string(err_msg));
    }
    if (L->fast_jmp_buf && L->fast_unwind_block == 0) {
        L->fast_err_obj = err_obj;
        std::longjmp(*L->fast_jmp_buf, 1);
    }
    throw LRuntimeException(err_obj);
}

//------------------ call_function — call a value as function
MultiValue call_function(LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs) {
    stack_check(L);
    L->current_site = cs;

    if (func.type == Function) {
        LCFunction *f = static_cast<LCFunction *>(func.as_pointer());
        if (f->lua_body) {
            //------------------ a generated Lua body roots its own arguments and runs as L->current_func, so skip the RootRange that non-Lua callables need
            ChainReset chain_reset(L->call_chain_depth);
            LCFunction *saved_func = L->current_func;
            L->current_func = f;
            MultiValue ret;
            if (L->fast_jmp_buf && !f->fast_unwind_safe) {
                FastUnwindBlock _fub(L);
                ret = f->invoke ? f->invoke(f->box, L, args, count) : f->func(L, args, count);
            } else {
                ret = f->invoke ? f->invoke(f->box, L, args, count) : f->func(L, args, count);
            }
            L->current_func = saved_func;
            return ret;
        }
        LValue *func_ind[1] = { const_cast<LValue *>(&func) };
        RootRange rr(L, const_cast<LValue *>(args), args ? count : 0, func_ind, 1);
        ChainReset chain_reset(L->call_chain_depth);
        LCFunction *saved_func = L->current_func;
        L->current_func = f;
        if (f->direct) {
            MultiValue ret = f->direct(L, args, count);
            L->current_func = saved_func;
            return ret;
        }
        MultiValue ret = f->invoke ? f->invoke(f->box, L, args, count) : f->func(L, args, count);
        L->current_func = saved_func;
        return ret;
    }

    if (func.type == Table) {
        LTable *ft = static_cast<LTable *>(func.as_pointer());
        LTable *mt = tbl_metatable(ft);
        if (mt) {
            LValue m = mt->gettable(L->str_call);
            if (m.type != Nil) {
                if (L->call_chain_depth >= kMaxCallChain)
                    throw LRuntimeException(LValue(L->intern_string("'__call' chain too long")));
                const size_t nargs = count + 1;
                if (nargs <= 16) {
                    alignas(LValue) unsigned char stack_buf[16 * sizeof(LValue)];
                    LValue *new_args = reinterpret_cast<LValue *>(stack_buf);
                    new (new_args) LValue(func);
                    for (size_t i = 0; i < count; ++i)
                        new (new_args + i + 1) LValue(args[i]);
                    CallChainScope chain_scope(L->call_chain_depth);
                    return call_function(L, m, new_args, nargs, cs);
                }
                LValue *func_ind[1] = { const_cast<LValue *>(&func) };
                RootRange rr(L, const_cast<LValue *>(args), args ? count : 0, func_ind, 1);
                CallChainScope chain_scope(L->call_chain_depth);
                LValue *new_args = new LValue[nargs];
                new_args[0] = func;
                for (size_t i = 0; i < count; ++i)
                    new_args[i + 1] = args[i];
                FastUnwindBlock _fub(L);
                MultiValue ret = call_function(L, m, new_args, nargs, cs);
                delete[] new_args;
                return ret;
            }
        }
    }

    raise_call_error(L, func, cs);
}

//------------------ pcall_function — protected call
MultiValue pcall_function(LState *L, const LValue &func, const LValue *args, size_t count) {
    //------------------ the handler restores the root chain the call found: MSVC can skip cleanup while the error unwinds
    RootRange *root_mark = L->top_root;
    LCFunction *saved_func_mark = L->current_func;
    int saved_chain_mark = L->call_chain_depth;
    size_t saved_heaps = L->frame_heaps.size();
    std::jmp_buf jbuf;
    std::jmp_buf *prev_jmp = L->fast_jmp_buf;
    int prev_block = L->fast_unwind_block;
    struct PcallJmpGuard {
        LState *L;
        std::jmp_buf *prev_jmp;
        int prev_block;
        ~PcallJmpGuard() {
            L->fast_jmp_buf = prev_jmp;
            L->fast_unwind_block = prev_block;
        }
    } jmp_guard{ L, prev_jmp, prev_block };
    L->fast_jmp_buf = &jbuf;
    L->fast_unwind_block = 0;
    if (setjmp(jbuf) != 0) {
        L->fast_jmp_buf = prev_jmp;
        L->fast_unwind_block = prev_block;
        L->top_root = root_mark;
        L->current_func = saved_func_mark;
        L->call_chain_depth = saved_chain_mark;
        for (size_t i = saved_heaps; i < L->frame_heaps.size(); ++i)
            delete[] L->frame_heaps[i];
        L->frame_heaps.resize(saved_heaps);
        LValue err_obj = L->fast_err_obj;
        L->fast_err_obj = LValue();
        if (L->has_close_err) {
            err_obj = L->close_err;
            L->has_close_err = false;
        }
        if (err_obj.type == ValueType::Nil)
            return MultiValue(false, LValue(L->intern_string("<no error object>")));
        return MultiValue(false, err_obj);
    }
    try {
        //------------------ stock luaL_where sees a C pcall frame, so errors raised under pcall carry no file:line prefix
        L->pcall_site.file = L->current_site ? L->current_site->file : "";
        L->pcall_site.line = 0;
        L->pcall_site.is_method = false;
        L->pcall_site.name_short = false;
        MultiValue ret;
        if (func.type == Function) {
            LCFunction *f = static_cast<LCFunction *>(func.as_pointer());
            if (f->lua_body) {
                stack_check(L);
                L->current_site = &L->pcall_site;
                LCFunction *saved = L->current_func;
                int saved_depth = L->call_chain_depth;
                L->current_func = f;
                L->call_chain_depth = 0;
                if (L->fast_jmp_buf && !f->fast_unwind_safe) {
                    FastUnwindBlock _fub(L);
                    ret = f->invoke ? f->invoke(f->box, L, args, count) : f->func(L, args, count);
                } else {
                    ret = f->invoke ? f->invoke(f->box, L, args, count) : f->func(L, args, count);
                }
                L->call_chain_depth = saved_depth;
                L->current_func = saved;
            } else {
                ret = call_function(L, func, args, count, &L->pcall_site);
            }
        } else {
            ret = call_function(L, func, args, count, &L->pcall_site);
        }
        if (ret.count == 0)
            return MultiValue(true);
        if (ret.count == 1)
            return MultiValue(true, ret[0]);
        //------------------ one allocation for the whole result: push_back would grow the shared overflow heap quadratically
        std::vector<LValue> vals;
        vals.reserve(ret.count + 1);
        vals.push_back(LValue(true));
        for (size_t i = 0; i < ret.count; ++i)
            vals.push_back(ret[i]);
        return MultiValue(vals, L);
    } catch (const LRuntimeException &e) {
        L->top_root = root_mark;
        L->current_func = saved_func_mark;
        L->call_chain_depth = saved_chain_mark;
        L->fast_jmp_buf = prev_jmp;
        L->fast_unwind_block = prev_block;
        //------------------ a __close that raised while this error unwound replaced it, so report that one
        LValue err_obj = e.error_obj;
        if (L->has_close_err) {
            err_obj = L->close_err;
            L->has_close_err = false;
        }
        //------------------ pcall returns the raw error object, not a rendered message; nil becomes the placeholder
        if (err_obj.type == ValueType::Nil)
            return MultiValue(false, LValue(L->intern_string("<no error object>")));
        return MultiValue(false, err_obj);
    } catch (const std::exception &e) {
        L->top_root = root_mark;
        L->current_func = saved_func_mark;
        L->call_chain_depth = saved_chain_mark;
        L->fast_jmp_buf = prev_jmp;
        L->fast_unwind_block = prev_block;
        return MultiValue(false, LValue(L->intern_string(e.what())));
    } catch (...) {
        //------------------ a coroutine close or C-frame return unwinds the same way: restore the chain before rethrowing
        L->top_root = root_mark;
        L->current_func = saved_func_mark;
        L->call_chain_depth = saved_chain_mark;
        L->fast_jmp_buf = prev_jmp;
        L->fast_unwind_block = prev_block;
        throw;
    }
}

//------------------ call_direct — fast path for LCFunction direct calls
MultiValue call_direct(LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs) {
    stack_check(L);
    if (func.type == ValueType::Function) {
        LCFunction *f = static_cast<LCFunction *>(func.as_pointer());
        if (f->direct) {
            LValue *func_ind[1] = { const_cast<LValue *>(&func) };
            RootRange rr(L, const_cast<LValue *>(args), args ? count : 0, func_ind, 1);
            LCFunction *saved = L->current_func;
            L->current_func = f;
            if (cs && cs->line > 0)
                L->current_site = cs;
            MultiValue ret = f->direct(L, args, count);
            L->current_func = saved;
            return ret;
        }
    }
    return call_function(L, func, args, count, cs);
}

//------------------ callmeta — call metamethod
static MultiValue lazy_funcs_index(LState *L, const LValue *args, size_t n) {
    if (n < 2 || args[1].type != String)
        return MultiValue();

    const char *name = args[1].as_string();
    LTable *t = static_cast<LTable *>(args[0].as_pointer());
    LTable *mt = tbl_metatable(t);
    if (!mt)
        return MultiValue();

    LValue regs_key(L->intern_string("__lazy_regs"));
    LValue count_key(L->intern_string("__lazy_count"));

    LValue regs_val = mt->gettable(regs_key);
    LValue count_val = mt->gettable(count_key);
    if (regs_val.type != LightUserData || count_val.type == Nil || count_val.type != Int64)
        return MultiValue();

    const LazyReg *regs = reinterpret_cast<const LazyReg *>(regs_val.as_pointer());
    int64_t count = count_val.as_integer();

    for (int64_t i = 0; i < count; i++) {
        if (std::strcmp(regs[i].name, name) == 0) {
            LValue func = L->create_closure(CFunctionType(regs[i].func));
            t->settable(args[1], func);
            if (t->age == AGE_OLD && func.is_gc_obj())
                gc_barrier_header(L, t, func);
            return MultiValue(func);
        }
    }

    return MultiValue();
}

//------------------ set_lazy_funcs — set lazy function registrations
void set_lazy_funcs(LState *L, const LValue &table, const LazyReg *regs, size_t count) {
    if (table.type != Table)
        return;
    LTable *t = static_cast<LTable *>(table.as_pointer());

    LTable *mt = tbl_metatable(t);
    if (!mt) {
        mt = static_cast<LTable *>(L->create_table().as_pointer());
        tbl_set_metatable(t, mt);
        if (t->age == AGE_OLD)
            gc_barrier_header(L, t, LValue(Table, mt));
    }
    meta_list_add(L, t);
    mt->settable(LValue(L->intern_string("__lazy_regs")), LValue::light_udata(regs));
    mt->settable(LValue(L->intern_string("__lazy_count")), LValue(static_cast<int64_t>(count)));

    LValue existing = mt->gettable(L->str_index);
    if (existing.type == Nil) {
        LValue handler = L->create_closure(CFunctionType(lazy_funcs_index));
        mt->settable(L->str_index, handler);
    }
}

}
