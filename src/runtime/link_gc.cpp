// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  link_gc.cpp · Link-selected no-GC runtime  │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include "clx_runtime.h"
#include <cstdlib>

namespace clx {

//------------------ VM bridge hooks: unused when the VM bridge is not linked
void (*clx_mark_vm_proxies_ptr)(LState *clx_L, LState::GCStack &wl) = nullptr;
void (*clx_free_vm_proxy_ptr)(LState *clx_L, LHeader *proxy) = nullptr;
void (*clx_table_release_ptr)(LState *L, LTable *t) = nullptr;

//------------------ Collector entry points resolved by the linker only for scripts that do not need collection
void gc_barrier_header(LState *L, LHeader *owner, const LValue &newval) {
    (void)L;
    (void)owner;
    (void)newval;
}

void gc_barrier_cell(LState *L, const LUpValue &cell, const LValue &newval) {
    (void)L;
    (void)cell;
    (void)newval;
}

void gc_mark_external_value(LState *L, const LValue &v, LState::GCStack &wl) {
    (void)L;
    (void)v;
    (void)wl;
}

void LState::gc_remember(LHeader *owner) {
    (void)owner;
}

void LState::gc_remember_cell(const LUpValue &cell) {
    (void)cell;
}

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

bool LState::is_allocated_userdata(const LHeader *h) const {
    (void)h;
    return false;
}

void LState::gc_minor() {}

bool LState::gc_step(int64_t size) {
    (void)size;
    return true;
}

void LState::collect_garbage() {}

void LState::collect_garbage_full() {}

void LState::gc_collect_mark() {}

void LState::gc_sweep_strings() {}

bool LState::gc_mark_run(size_t budget) {
    (void)budget;
    return true;
}

}
