// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  link_threads.cpp · Link-selected main-thread object │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include "clx_runtime.h"

namespace clx {

//------------------ Main-thread object used when the script has no coroutine feature
LThread::LThread()
    : state(nullptr)
    , status(THREAD_SUSPENDED)
    , caller(nullptr)
    , is_main(false)
    , has_error(false)
    , close_requested(false)
    , self_close(false)
    , closing(false)
    , close_error(false) {
    type = static_cast<uint8_t>(Thread);
    marked = 0;
    next = nullptr;
#if defined(_WIN32)
    fiber = nullptr;
    stack_low = nullptr;
#else
    stack_memory = nullptr;
#endif
}

LThread::~LThread() {}

}

#if (defined(__linux__) && defined(__x86_64__)) || ((defined(__APPLE__) || defined(__linux__)) && defined(__aarch64__))
extern "C" {
void clx_coro_save(CoroutineContext *ctx) {
    (void)ctx;
}
void clx_coro_switch(CoroutineContext *from, CoroutineContext *to) {
    (void)from;
    (void)to;
}
void clx_coro_init(CoroutineContext *ctx, void *stack_top, void *entry) {
    (void)ctx;
    (void)stack_top;
    (void)entry;
}
}
#endif
