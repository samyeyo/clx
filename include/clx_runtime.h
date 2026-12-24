// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  clx_runtime.h · Internal Runtime Header    │
// └─────────────────────────────────────────────┘

#pragma once

#include <cctype>
#include <charconv>
#include <cerrno>
#include <clocale>
#include <cmath>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__) && defined(__aarch64__) || defined(__linux__) && defined(__aarch64__)
struct CoroutineContext {
    uint64_t x19, x20, x21, x22, x23, x24, x25, x26, x27, x28;
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t d8, d9, d10, d11, d12, d13, d14, d15;
};

extern "C" {
void clx_coro_save(CoroutineContext *ctx);
void clx_coro_switch(CoroutineContext *from, CoroutineContext *to);
void clx_coro_init(CoroutineContext *ctx, void *stack_top, void *entry);
}
#elif defined(__linux__) && defined(__x86_64__)
struct CoroutineContext {
    uint64_t rbx, rbp, r12, r13, r14, r15, rsp;
};

extern "C" {
void clx_coro_save(CoroutineContext *ctx);
void clx_coro_switch(CoroutineContext *from, CoroutineContext *to);
void clx_coro_init(CoroutineContext *ctx, void *stack_top, void *entry);
}
#else
#if defined(__APPLE__)
#define _XOPEN_SOURCE
#endif
#include <ucontext.h>
#endif

//------------------ CLX_MUSTTAIL: GCC only (clang bans closure->free musttail), and only when optimizing since -O0 never tail-calls
#if defined(__clang__)
#define CLX_MUSTTAIL
#elif defined(__GNUC__) && defined(__has_cpp_attribute) && __has_cpp_attribute(gnu::musttail) && !defined(__aarch64__) \
    && defined(__OPTIMIZE__)
#define CLX_MUSTTAIL [[gnu::musttail]]
#else
#define CLX_MUSTTAIL
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define clx_strlen strlen
#define clx_memcpy memcpy
#define clx_memcmp memcmp
#else
#define clx_strlen __builtin_strlen
#define clx_memcpy __builtin_memcpy
#define clx_memcmp __builtin_memcmp
#endif

#if defined(_WIN32) && defined(CLX_BUILD_AS_DLL)
#define CLX_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define CLX_API __attribute__((visibility("default")))
#else
#define CLX_API
#endif

#if defined(_MSC_VER)
#ifndef CLX_INLINE_HOT
#define CLX_INLINE_HOT __forceinline
#endif
#ifndef CLX_INLINE_COLD
#define CLX_INLINE_COLD inline __declspec(noinline)
#endif
#ifndef CLX_INLINE
#define CLX_INLINE inline
#endif
#elif defined(__GNUC__) || defined(__clang__)
#ifndef CLX_INLINE_HOT
#define CLX_INLINE_HOT inline __attribute__((always_inline))
#endif
#ifndef CLX_INLINE_COLD
#define CLX_INLINE_COLD inline __attribute__((noinline))
#endif
#ifndef CLX_INLINE
#define CLX_INLINE inline
#endif
#else
#ifndef CLX_INLINE_HOT
#define CLX_INLINE_HOT inline
#endif
#ifndef CLX_INLINE_COLD
#define CLX_INLINE_COLD inline
#endif
#ifndef CLX_INLINE
#define CLX_INLINE inline
#endif
#endif

#if defined(__GNUC__) || defined(__clang__)
#define CLX_HOT_ALIGN __attribute__((aligned(64)))
#else
#define CLX_HOT_ALIGN
#endif

#include "clx_simd.h"

#if defined(_MSC_VER)
#if defined(CLX_HAS_SSE2)
#define clx_prefetch(p, rw, loc) _mm_prefetch(reinterpret_cast<const char *>(p), _MM_HINT_T0)
#else
#define clx_prefetch(p, rw, loc) ((void)0)
#endif
#else
#define clx_prefetch(p, rw, loc) __builtin_prefetch(p, rw, loc)
#endif

//------------------ clx_copy_bytes: exact short byte copy without a libc memcpy call
static CLX_INLINE_HOT void clx_copy_bytes(char *d, const char *s, size_t n) {
    if (n <= 16) {
        if (n >= 8) {
            uint64_t a, b;
            clx_memcpy(&a, s, 8);
            clx_memcpy(&b, s + n - 8, 8);
            clx_memcpy(d, &a, 8);
            clx_memcpy(d + n - 8, &b, 8);
        } else if (n >= 4) {
            uint32_t a, b;
            clx_memcpy(&a, s, 4);
            clx_memcpy(&b, s + n - 4, 4);
            clx_memcpy(d, &a, 4);
            clx_memcpy(d + n - 4, &b, 4);
        } else if (n >= 2) {
            uint16_t a, b;
            clx_memcpy(&a, s, 2);
            clx_memcpy(&b, s + n - 2, 2);
            clx_memcpy(d, &a, 2);
            clx_memcpy(d + n - 2, &b, 2);
        } else if (n == 1) {
            d[0] = s[0];
        }
    } else {
        clx_memcpy(d, s, n);
    }
}

namespace clx {

#if defined(_MSC_VER)

//------------------ 128-bit multiply helper
static CLX_INLINE_HOT uint64_t clx_umul128(uint64_t a, uint64_t b, uint64_t *hi) {
    return _umul128(a, b, hi);
}
#else

//------------------ 128-bit multiply helper
static CLX_INLINE_HOT uint64_t clx_umul128(uint64_t a, uint64_t b, uint64_t *hi) {
    __uint128_t r = static_cast<__uint128_t>(a) * static_cast<__uint128_t>(b);
    *hi = static_cast<uint64_t>(r >> 64);
    return static_cast<uint64_t>(r);
}
#endif

//------------------ Value type enum (shadow type discriminator)
enum class ValueType : uint8_t {
    Nil = 0,
    Boolean = 1,
    Int64 = 2,
    Double = 3,
    String = 4,
    Table = 5,
    Function = 6,
    UserData = 7,
    Thread = 8,
    LightUserData = 9
};

//------------------ ValueType short aliases (clx::Nil, clx::String, etc.)
constexpr auto Nil = ValueType::Nil;
constexpr auto Boolean = ValueType::Boolean;
constexpr auto Int64 = ValueType::Int64;
constexpr auto Double = ValueType::Double;
constexpr auto String = ValueType::String;
constexpr auto Table = ValueType::Table;
constexpr auto Function = ValueType::Function;
constexpr auto UserData = ValueType::UserData;
constexpr auto Thread = ValueType::Thread;
constexpr auto LightUserData = ValueType::LightUserData;

//------------------ Type name strings by ValueType index
static constexpr const char *VALUE_TYPE_NAMES[] = { "nil", "boolean", "integer", "number", "string", "table",
    "function", "userdata", "thread", "userdata" };

//------------------ type_meta_index: slot in LState::type_metatables for a type; numbers share one, light userdata none
CLX_INLINE size_t type_meta_index(ValueType t) {
    return static_cast<size_t>(t == ValueType::Double ? ValueType::Int64 : t);
}

//------------------ clx_format_double: Lua-compatible number-to-string
CLX_INLINE_HOT int clx_format_double(char *buf, size_t cap, double v) {
    int n = std::snprintf(buf, cap, "%.15g", v);
    if (std::strtod(buf, nullptr) != v)
        n = std::snprintf(buf, cap, "%.17g", v);
    if (buf[strspn(buf, "-0123456789")] == '\0' && n + 2 < static_cast<int>(cap)) {
        buf[n++] = '.';
        buf[n++] = '0';
    }
    return n;
}

//------------------ GC object header
struct LHeader {
    uint8_t type;
    uint8_t marked;
    uint16_t flags = 0;
    uint8_t age = 0;
    LHeader *next;
};

static constexpr uint8_t AGE_YOUNG = 0;
static constexpr uint8_t AGE_SURVIVOR = 1;
static constexpr uint8_t AGE_OLD = 2;

//------------------ Mark epoch — 'marked' carries the collection that stamped the object instead of a 0/1
//------------------ flag, so starting a cycle only bumps the epoch and every stale mark stops matching
//------------------ (no heap-wide clear pass). Bit 7 tags the protected marks the finalizer path makes.
static constexpr uint8_t GC_MARK_EPOCH_MASK = 0x7F;
static constexpr uint8_t GC_MARK_PROTECT = 0x80;

//------------------ gc_is_marked — 'mark' was stamped by the collection whose epoch is 'epoch'
static CLX_INLINE bool gc_is_marked(uint8_t mark, uint8_t epoch) {
    return (mark & GC_MARK_EPOCH_MASK) == epoch;
}

static constexpr uint16_t LFLAG_VM_PROXY = 0x01;
static constexpr uint16_t LFLAG_ARENA = 0x02;
static constexpr uint16_t LFLAG_META_LIST = 0x04;
static constexpr uint16_t LFLAG_SLAB = 0x08;
static constexpr uint16_t LFLAG_REMEMBERED = 0x10;
static constexpr uint16_t LFLAG_GC_PIN = 0x20;
static constexpr uint16_t LFLAG_FINALIZABLE = 0x40;
static constexpr uint16_t LFLAG_META_UD = 0x80;
static constexpr uint16_t LFLAG_GC_MARKED = 0x100;
//------------------ LFLAG_WEAK: the table has a __mode metatable and is scanned as a weak table
static constexpr uint16_t LFLAG_WEAK = 0x200;
//------------------ LFLAG_SMALL_DYNAMIC: a size-unknown table whose array still sits in the two inline slots
static constexpr uint16_t LFLAG_SMALL_DYNAMIC = 0x400;
//------------------ LFLAG_COMPACT: the table occupies an LTABLE_COMPACT_BYTES slot and has no inline fields
static constexpr uint16_t LFLAG_COMPACT = 0x800;
//------------------ metadata-cache flags in LTable::flags so an ordinary field write never touches a cold ext
static constexpr uint16_t LFLAG_CHAIN_NODE = 0x1000;
static constexpr uint16_t LFLAG_INDEX_CACHED = 0x2000;
static constexpr uint16_t LFLAG_VM_ORIGIN = 0x4000;
static constexpr uint16_t LFLAG_TABLE_META_MASK = LFLAG_CHAIN_NODE | LFLAG_INDEX_CACHED | LFLAG_VM_ORIGIN;

struct LState;
struct FuncArena;
struct TValue;
struct LValue;

//------------------ Binary metamethod dispatcher
LValue call_bin_metamethod(LState *L, const LValue &a, const LValue &b, const char *event);
LValue call_bin_metamethod(LState *L, const LValue &a, const LValue &b, const LValue &key, const char *event);

//------------------ find_bin_metamethod: returns the binary-op metamethod from either operand's metatable, or Nil
LValue find_bin_metamethod(LState *L, const LValue &a, const LValue &b, const char *event);
LValue find_bin_metamethod(LState *L, const LValue &a, const LValue &b, const LValue &key);

//------------------ Float/int string coercions (defined later in this header)
bool flt_to_integer(double d, int64_t &out);
bool parse_num_string(const char *s, double &out);

//------------------ 8-byte value payload --- pure data, no type bits
union alignas(8) TValuePayload {
    uint64_t u64;
    int64_t i64;
    double f64;
    void *ptr;
};

struct TValue {
    TValuePayload payload;

    CLX_INLINE_HOT TValue() { payload.u64 = 0; }

    CLX_INLINE_HOT TValue(int64_t i) { payload.i64 = i; }

    CLX_INLINE_HOT TValue(double d) { payload.f64 = d; }

    CLX_INLINE_HOT TValue(void *p) { payload.ptr = p; }

    CLX_INLINE_HOT TValue(uint64_t u) { payload.u64 = u; }
};

//------------------ is_gc_obj_tag: tag-only GC-object test, so raw TValue/ValueType pairs need no throwaway LValue
CLX_INLINE_HOT bool is_gc_obj_tag(ValueType t) {
    uint8_t tt = static_cast<uint8_t>(t);
    return tt >= static_cast<uint8_t>(ValueType::Table) && tt <= static_cast<uint8_t>(ValueType::Thread);
}

//------------------ 16-byte convenience wrapper (runtime C++ API)
struct LValue {
    TValue val;
    ValueType type;

    CLX_INLINE_HOT LValue()
        : val()
        , type(ValueType::Nil) { }

    CLX_INLINE_HOT explicit LValue(bool b)
        : val(static_cast<uint64_t>(b ? 1ULL : 0ULL))
        , type(ValueType::Boolean) { }

    CLX_INLINE_HOT explicit LValue(double n)
        : val(n)
        , type(ValueType::Double) { }

    CLX_INLINE_HOT explicit LValue(int64_t i)
        : val(i)
        , type(ValueType::Int64) { }

    CLX_INLINE_HOT explicit LValue(const char *s)
        : type(ValueType::String) {
        val.payload.ptr = const_cast<char *>(s);
    }

    CLX_INLINE_HOT LValue(const TValue &v, ValueType t)
        : val(v)
        , type(t) { }

    CLX_INLINE_HOT explicit LValue(ValueType t, LHeader *p)
        : val(static_cast<void *>(p))
        , type(t) { }

    CLX_INLINE_HOT explicit LValue(LHeader *p)
        : val(static_cast<void *>(p))
        , type(static_cast<ValueType>(p->type)) { }

    CLX_INLINE_HOT explicit LValue(std::nullptr_t)
        : val()
        , type(ValueType::Nil) { }

    //------------------ light_udata: a bare foreign pointer the runtime never dereferences, traces or gives a metatable
    CLX_INLINE_HOT static LValue light_udata(const void *p) {
        LValue v;
        v.val.payload.ptr = const_cast<void *>(p);
        v.type = ValueType::LightUserData;
        return v;
    }

    CLX_INLINE_HOT bool is_gc_obj() const { return is_gc_obj_tag(type); }

    CLX_INLINE_HOT bool is_light_udata() const { return type == ValueType::LightUserData; }

    CLX_INLINE_HOT double as_number() const {
        if (type == ValueType::Int64)
            return static_cast<double>(val.payload.i64);
        if (type == ValueType::Double)
            return val.payload.f64;
        return 0.0;
    }

    CLX_INLINE_HOT int64_t as_integer() const {
        if (type == ValueType::Int64)
            return val.payload.i64;
        if (type == ValueType::Double)
            return static_cast<int64_t>(val.payload.f64);
        return 0;
    }

    CLX_INLINE_HOT bool as_bool() const {
        if (type == ValueType::Nil)
            return false;
        if (type == ValueType::Boolean)
            return val.payload.u64 != 0;
        return true;
    }

    CLX_INLINE_HOT const char *as_string() const {
        if (type == ValueType::String && (val.payload.u64 >> 56))
            return reinterpret_cast<const char *>(&val.payload.u64);
        if (type == ValueType::String && val.payload.u64 == 0)
            return "";
        return static_cast<const char *>(val.payload.ptr);
    }

    CLX_INLINE_HOT LHeader *as_pointer() const { return static_cast<LHeader *>(val.payload.ptr); }

    CLX_INLINE_HOT uint32_t string_len() const {
        if (type == ValueType::String) {
            uint64_t top = val.payload.u64 >> 56;
            if (top)
                return static_cast<uint32_t>(top);
            if (val.payload.u64 == 0)
                return 0;
            uint32_t len;
            clx_memcpy(&len, static_cast<const char *>(val.payload.ptr) - 8, 4);
            return len;
        }
        return 0;
    }

    static CLX_INLINE_HOT LValue istr(const char *s, size_t len) {
        LValue v;
        v.type = ValueType::String;
        v.val.payload.u64 = 0;
        for (size_t i = 0; i < len && i < 6; i++)
            v.val.payload.u64 |= static_cast<uint64_t>(static_cast<uint8_t>(s[i])) << (i * 8);
        v.val.payload.u64 |= static_cast<uint64_t>(len) << 56;
        return v;
    }

    CLX_INLINE_HOT bool to_number(double &out) const {
        if (type == ValueType::Double) {
            out = val.payload.f64;
            return true;
        }
        if (type == ValueType::Int64) {
            out = static_cast<double>(val.payload.i64);
            return true;
        }
        if (type == ValueType::String)
            return parse_num_string(as_string(), out);
        return false;
    }

    CLX_INLINE_HOT LValue operator==(const LValue &other) const {
        if (val.payload.u64 == other.val.payload.u64 && type == other.type)
            return LValue(true);
        if (type == ValueType::Double && other.type == ValueType::Double)
            return LValue(val.payload.f64 == other.val.payload.f64);
        if (type == ValueType::Int64 && other.type == ValueType::Int64)
            return LValue(val.payload.i64 == other.val.payload.i64);
        if (type == ValueType::Int64 && other.type == ValueType::Double)
            return LValue(static_cast<double>(val.payload.i64) == other.val.payload.f64);
        if (type == ValueType::Double && other.type == ValueType::Int64)
            return LValue(val.payload.f64 == static_cast<double>(other.val.payload.i64));
        return slow_eq(other);
    }

    CLX_INLINE_HOT LValue operator!=(const LValue &other) const { return LValue(!(operator==(other)).as_bool()); }

    CLX_INLINE_HOT LValue operator<(const LValue &other) const {
        if (type == ValueType::Int64 && other.type == ValueType::Int64)
            return LValue(val.payload.i64 < other.val.payload.i64);
        if (type == ValueType::Double && other.type == ValueType::Double)
            return LValue(val.payload.f64 < other.val.payload.f64);
        if ((type == ValueType::Int64 || type == ValueType::Double)
            && (other.type == ValueType::Int64 || other.type == ValueType::Double)) {
            double l = (type == ValueType::Int64) ? static_cast<double>(val.payload.i64) : val.payload.f64;
            double r
                = (other.type == ValueType::Int64) ? static_cast<double>(other.val.payload.i64) : other.val.payload.f64;
            return LValue(l < r);
        }
        return slow_lt(other);
    }

    CLX_INLINE_HOT LValue operator>(const LValue &other) const { return other.operator<(*this); }

    CLX_INLINE_HOT LValue operator<=(const LValue &other) const {
        if (type == ValueType::Int64 && other.type == ValueType::Int64)
            return LValue(val.payload.i64 <= other.val.payload.i64);
        if (type == ValueType::Double && other.type == ValueType::Double)
            return LValue(val.payload.f64 <= other.val.payload.f64);
        if ((type == ValueType::Int64 || type == ValueType::Double)
            && (other.type == ValueType::Int64 || other.type == ValueType::Double)) {
            double l = (type == ValueType::Int64) ? static_cast<double>(val.payload.i64) : val.payload.f64;
            double r
                = (other.type == ValueType::Int64) ? static_cast<double>(other.val.payload.i64) : other.val.payload.f64;
            return LValue(l <= r);
        }
        return slow_le(other);
    }

    CLX_INLINE_HOT LValue operator>=(const LValue &other) const { return other.operator<=(*this); }

    std::string to_string(LState *L = nullptr) const;

private:
    LValue slow_eq(const LValue &other) const;
    LValue slow_lt(const LValue &other) const;
    LValue slow_le(const LValue &other) const;
};

static_assert(sizeof(LValue) == 16, "LValue must be 16 bytes");

//------------------ collate_is_c: true while string ordering may compare bytes instead of strcoll
bool collate_is_c();

//------------------ ctype_is_c: true while character classes and case folding may assume ASCII
bool ctype_is_c();

//------------------ refresh_locale_flags: re-reads LC_COLLATE/LC_CTYPE, called after os.setlocale succeeds
void refresh_locale_flags();

//------------------ locale_generation: bumped on every locale change, so cached locale tables know when to rebuild
uint64_t locale_generation();

//------------------ Integer: bare integer operand for hot comparison fast paths (no boxing)
struct Integer {
    int64_t v;

    CLX_INLINE_HOT Integer(int64_t value)
        : v(value) { }
};

//------------------ Multi-value return container
struct MultiValue {
    static constexpr size_t INLINE_CAP = 4;
    size_t count = 0;
    clx::LValue *overflow = nullptr;
    LState *alloc_L = nullptr;
    //------------------ Raw inline storage: only the first min(count, INLINE_CAP) slots are constructed, in place
    alignas(clx::LValue) unsigned char inline_buf[INLINE_CAP * sizeof(clx::LValue)];

    CLX_INLINE_HOT clx::LValue *inline_ptr() { return reinterpret_cast<clx::LValue *>(inline_buf); }

    CLX_INLINE_HOT const clx::LValue *inline_ptr() const { return reinterpret_cast<const clx::LValue *>(inline_buf); }

    MultiValue() = default;

    MultiValue(const clx::LValue &single)
        : count(1) {
        new (inline_buf) clx::LValue(single);
    }

    MultiValue(const clx::LValue &a, const clx::LValue &b)
        : count(2) {
        new (inline_buf) clx::LValue(a);
        new (inline_buf + sizeof(clx::LValue)) clx::LValue(b);
    }

    MultiValue(const clx::LValue &a, const clx::LValue &b, const clx::LValue &c)
        : count(3) {
        new (inline_buf) clx::LValue(a);
        new (inline_buf + sizeof(clx::LValue)) clx::LValue(b);
        new (inline_buf + 2 * sizeof(clx::LValue)) clx::LValue(c);
    }

    MultiValue(const clx::LValue &a, const clx::LValue &b, const clx::LValue &c, const clx::LValue &d)
        : count(4) {
        new (inline_buf) clx::LValue(a);
        new (inline_buf + sizeof(clx::LValue)) clx::LValue(b);
        new (inline_buf + 2 * sizeof(clx::LValue)) clx::LValue(c);
        new (inline_buf + 3 * sizeof(clx::LValue)) clx::LValue(d);
    }

    //------------------ Primitive ctors: construct the LValue in place, skipping the temporary of a single-value return
    MultiValue(int64_t i)
        : count(1) {
        new (inline_buf) clx::LValue(i);
    }

    MultiValue(bool b)
        : count(1) {
        new (inline_buf) clx::LValue(b);
    }

    MultiValue(bool a, const clx::LValue &b)
        : count(2) {
        new (inline_buf) clx::LValue(a);
        new (inline_buf + sizeof(clx::LValue)) clx::LValue(b);
    }

    MultiValue(int64_t a, int64_t b, int64_t c)
        : count(3) {
        new (inline_buf) clx::LValue(a);
        new (inline_buf + sizeof(clx::LValue)) clx::LValue(b);
        new (inline_buf + 2 * sizeof(clx::LValue)) clx::LValue(c);
    }

    //------------------ push_back: appends in place in the inline slots, overflowing to a bump-allocated block
    CLX_INLINE_HOT void push_back(const clx::LValue &v) { new (push_slot()) clx::LValue(v); }

    CLX_INLINE_HOT void push_back(bool b) { new (push_slot()) clx::LValue(b); }

    CLX_INLINE_HOT clx::LValue *push_slot() {
        if (count < INLINE_CAP)
            return inline_ptr() + count++;
        return push_grow();
    }

    //------------------ Defined out of line (below LState) like overflow_init: needs LState complete.
    clx::LValue *push_grow();

    MultiValue(const clx::LValue *arr, size_t c, LState *L = nullptr)
        : count(c)
        , alloc_L(L) {
        if (c <= INLINE_CAP) {
            copy_inline_from(arr, c);
        } else {
            copy_inline_from(arr, INLINE_CAP);
            overflow_init(arr, c);
        }
    }

    MultiValue(std::initializer_list<clx::LValue> init, LState *L = nullptr)
        : MultiValue(init.begin(), init.size(), L) { }

    MultiValue(const std::vector<clx::LValue> &vec, LState *L = nullptr)
        : MultiValue(vec.data(), vec.size(), L) { }

    CLX_INLINE_HOT void reset_empty() {
        count = 0;
        overflow = nullptr;
        alloc_L = nullptr;
    }

    CLX_INLINE_HOT void reset_two(const clx::LValue &a, const clx::LValue &b) {
        count = 2;
        overflow = nullptr;
        alloc_L = nullptr;
        new (inline_buf) clx::LValue(a);
        new (inline_buf + sizeof(clx::LValue)) clx::LValue(b);
    }

    //------------------ copy_inline: LValue is trivially copyable, so small counts copy as fixed-size words
    CLX_INLINE_HOT void copy_inline_from(const clx::LValue *src, size_t inline_c) {
        switch (inline_c) {
        case 1:
            clx_memcpy(inline_buf, src, 1 * sizeof(clx::LValue));
            break;
        case 2:
            clx_memcpy(inline_buf, src, 2 * sizeof(clx::LValue));
            break;
        case 3:
            clx_memcpy(inline_buf, src, 3 * sizeof(clx::LValue));
            break;
        case 4:
            clx_memcpy(inline_buf, src, 4 * sizeof(clx::LValue));
            break;
        default:
            break;
        }
    }

    MultiValue(const MultiValue &other)
        : count(other.count)
        , overflow(other.overflow)
        , alloc_L(other.alloc_L) {
        size_t inline_c = (count < INLINE_CAP) ? count : INLINE_CAP;
        copy_inline_from(other.inline_ptr(), inline_c);
    }

    MultiValue(MultiValue &&other) noexcept
        : count(other.count)
        , overflow(other.overflow)
        , alloc_L(other.alloc_L) {
        size_t inline_c = (count < INLINE_CAP) ? count : INLINE_CAP;
        copy_inline_from(other.inline_ptr(), inline_c);
        other.overflow = nullptr;
        other.count = 0;
        other.alloc_L = nullptr;
    }

    MultiValue &operator=(MultiValue &&other) noexcept {
        if (this != &other) {
            count = other.count;
            overflow = other.overflow;
            alloc_L = other.alloc_L;
            size_t inline_c = (count < INLINE_CAP) ? count : INLINE_CAP;
            copy_inline_from(other.inline_ptr(), inline_c);
            other.overflow = nullptr;
            other.count = 0;
            other.alloc_L = nullptr;
        }
        return *this;
    }

    MultiValue &operator=(const MultiValue &other) {
        if (this != &other) {
            count = other.count;
            alloc_L = other.alloc_L;
            size_t inline_c = (count < INLINE_CAP) ? count : INLINE_CAP;
            copy_inline_from(other.inline_ptr(), inline_c);
            overflow = other.overflow;
        }
        return *this;
    }

    //------------------ assign: in-place assign from an array; inline slots copy as fixed-size words
    CLX_INLINE_HOT void assign(const clx::LValue *arr, size_t c, LState *L = nullptr) {
        count = c;
        alloc_L = L;
        size_t inline_c = (c < INLINE_CAP) ? c : INLINE_CAP;
        copy_inline_from(arr, inline_c);
        if (c <= INLINE_CAP) {
            overflow = nullptr;
        } else {
            overflow_init(arr, c);
        }
    }

    ~MultiValue() = default;

    clx::LValue &operator[](size_t i) { return (i < INLINE_CAP) ? inline_ptr()[i] : overflow[i - INLINE_CAP]; }

    const clx::LValue &operator[](size_t i) const {
        return (i < INLINE_CAP) ? inline_ptr()[i] : overflow[i - INLINE_CAP];
    }

    void overflow_init(const clx::LValue *arr, size_t c);
};

//------------------ DynArgs: argument list for a call whose size is only known at run time (a trailing multi-value arg)
class DynArgs {
public:
    static constexpr size_t INLINE_CAP = 16;

    DynArgs()
        : buf_(reinterpret_cast<clx::LValue *>(inline_buf_)) { }

    DynArgs(const DynArgs &) = delete;
    DynArgs &operator=(const DynArgs &) = delete;

    ~DynArgs() {
        if (buf_ != reinterpret_cast<clx::LValue *>(inline_buf_))
            ::operator delete[](static_cast<void *>(buf_));
    }

    CLX_INLINE_HOT void push_back(const clx::LValue &v) {
        if (n_ == cap_)
            grow();
        new (buf_ + n_) clx::LValue(v);
        ++n_;
    }

    CLX_INLINE_HOT clx::LValue &operator[](size_t i) { return buf_[i]; }

    CLX_INLINE_HOT const clx::LValue &operator[](size_t i) const { return buf_[i]; }

    CLX_INLINE_HOT size_t size() const { return n_; }

    CLX_INLINE_HOT clx::LValue *data() { return buf_; }

    CLX_INLINE_HOT const clx::LValue *data() const { return buf_; }

private:
    CLX_INLINE_COLD void grow() {
        size_t new_cap = cap_ * 2;
        clx::LValue *nb = static_cast<clx::LValue *>(::operator new[](new_cap * sizeof(clx::LValue)));
        for (size_t i = 0; i < n_; ++i)
            new (nb + i) clx::LValue(buf_[i]);
        if (buf_ != reinterpret_cast<clx::LValue *>(inline_buf_))
            ::operator delete[](static_cast<void *>(buf_));
        buf_ = nb;
        cap_ = new_cap;
    }

    alignas(clx::LValue) unsigned char inline_buf_[INLINE_CAP * sizeof(clx::LValue)];
    clx::LValue *buf_;
    size_t n_ = 0;
    size_t cap_ = INLINE_CAP;
};

struct LState;
struct LTable;
struct RootRange;
struct CapiRootNode;
struct CallSite;

//------------------ default_call_site: no-file/no-line descriptor used when a call has no source context
const CallSite *default_call_site();

//------------------ Shared upvalue cell: the old flag marks a cell owned by an old closure, so a write of a young object can remember the cell without scanning every old closure each minor
struct LUpCell {
    LValue val;
    uint32_t refs = 1;
    bool old = false;
    explicit LUpCell(const LValue &v)
        : val(v) { }
};

LUpCell *upcell_alloc(const LValue &val);
void upcell_release(LUpCell *cell);
void *box_alloc_small(size_t size);
void box_free_small(void *p, size_t size);

class LUpValue {
public:
    LUpValue() = default;
    explicit LUpValue(LUpCell *p)
        : p_(p) { }
    LUpValue(const LUpValue &o)
        : p_(o.p_) {
        if (p_)
            ++p_->refs;
    }
    LUpValue(LUpValue &&o) noexcept
        : p_(o.p_) {
        o.p_ = nullptr;
    }
    LUpValue &operator=(const LUpValue &o) {
        if (o.p_ != p_) {
            if (o.p_)
                ++o.p_->refs;
            LUpCell *old = p_;
            p_ = o.p_;
            if (old && --old->refs == 0)
                upcell_release(old);
        }
        return *this;
    }
    LUpValue &operator=(LUpValue &&o) noexcept {
        if (this != &o) {
            if (p_ && --p_->refs == 0)
                upcell_release(p_);
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    ~LUpValue() {
        if (p_ && --p_->refs == 0)
            upcell_release(p_);
    }

    CLX_INLINE_HOT LValue &operator*() const { return p_->val; }
    CLX_INLINE_HOT LValue *operator->() const { return &p_->val; }
    CLX_INLINE_HOT explicit operator bool() const { return p_ != nullptr; }
    CLX_INLINE_HOT LUpCell *get() const { return p_; }
    CLX_INLINE_HOT bool is_old() const { return p_ && p_->old; }
    CLX_INLINE_HOT void mark_old() const {
        if (p_)
            p_->old = true;
    }

private:
    LUpCell *p_ = nullptr;
};

//------------------ Function call dispatcher (with error context)
MultiValue call_function(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs = default_call_site());
[[noreturn]] void raise_call_error(LState *L, const LValue &func, const CallSite *cs);
//------------------ Protected function call
MultiValue pcall_function(LState *L, const LValue &func, const LValue *args, size_t count);

//------------------ Creates a shared upvalue
CLX_INLINE_HOT LUpValue make_upvalue(const LValue &val) {
    return LUpValue(upcell_alloc(val));
}

//------------------ as_cell: accepts a shared upvalue as-is and boxes a plain value
CLX_INLINE_HOT LUpValue as_cell(const LUpValue &cell) {
    return cell;
}

CLX_INLINE_HOT LUpValue as_cell(const LValue &val) {
    return make_upvalue(val);
}

//------------------ BoxAllocator: recycle the small control blocks of closure lambdas in a per-thread pool so repeated closure creation does not touch malloc for every temporary pcall body
template<typename T> struct BoxAllocator {
    using value_type = T;
    BoxAllocator() noexcept = default;
    template<typename U> BoxAllocator(const BoxAllocator<U> &) noexcept { }
    T *allocate(size_t n) {
        if (n == 1 && sizeof(T) <= 256)
            return static_cast<T *>(box_alloc_small(sizeof(T)));
        return static_cast<T *>(::operator new(n * sizeof(T)));
    }
    void deallocate(T *p, size_t n) noexcept {
        if (n == 1 && sizeof(T) <= 256)
            box_free_small(p, sizeof(T));
        else
            ::operator delete(p);
    }
    template<typename U> bool operator==(const BoxAllocator<U> &) const noexcept { return true; }
    template<typename U> bool operator!=(const BoxAllocator<U> &) const noexcept { return false; }
};

//------------------ C function type: one static invoker frame over a shared box, replacing std::function's erasure frames
struct CFunctionType {
    using Sig = MultiValue (*)(LState *, const LValue *, size_t);
    using InvokeFn = MultiValue (*)(void *, LState *, const LValue *, size_t);
    //------------------ OneInvokeFn: a generated body that returns one value without building a MultiValue
    using OneInvokeFn = LValue (*)(void *, LState *, const LValue *, size_t);
    std::shared_ptr<void> box;
    InvokeFn invoke = nullptr;
    OneInvokeFn invoke_one = nullptr;
    const std::type_info *type = nullptr;

    CFunctionType() = default;
    CFunctionType(const CFunctionType &) = default;
    CFunctionType(CFunctionType &&) = default;
    CFunctionType &operator=(const CFunctionType &) = default;
    CFunctionType &operator=(CFunctionType &&) = default;

    CFunctionType &operator=(std::nullptr_t) {
        box.reset();
        invoke = nullptr;
        invoke_one = nullptr;
        type = nullptr;
        return *this;
    }

    template<typename F, typename = std::enable_if_t<!std::is_same_v<std::decay_t<F>, CFunctionType>>>
    CFunctionType(F &&f) {
        assign(std::forward<F>(f));
    }

    template<typename F, typename = std::enable_if_t<!std::is_same_v<std::decay_t<F>, CFunctionType>>>
    CFunctionType &operator=(F &&f) {
        assign(std::forward<F>(f));
        return *this;
    }

    CLX_INLINE_HOT MultiValue operator()(LState *L, const LValue *args, size_t count) const {
        if (!invoke)
            throw std::bad_function_call();
        return invoke(box.get(), L, args, count);
    }

    explicit operator bool() const { return invoke != nullptr; }

    template<typename T> const T *target() const {
        if (type && *type == typeid(T))
            return static_cast<const T *>(box.get());
        return nullptr;
    }

private:
    template<typename F> void assign(F &&f) {
        using D = std::decay_t<F>;
        //------------------ allocate_shared through the small pool: one allocation for the callable and its control block
        std::shared_ptr<D> sp = std::allocate_shared<D>(BoxAllocator<D>(), std::forward<F>(f));
        box = std::shared_ptr<void>(std::move(sp));
        type = &typeid(D);
        if constexpr (std::is_same_v<std::invoke_result_t<D &, LState *, const LValue *, size_t>, LValue>) {
            invoke = [](void *p, LState *L, const LValue *a, size_t n) -> MultiValue {
                return MultiValue((*static_cast<D *>(p))(L, a, n));
            };
            invoke_one = [](void *p, LState *L, const LValue *a, size_t n) -> LValue {
                return (*static_cast<D *>(p))(L, a, n);
            };
        } else {
            invoke = [](void *p, LState *L, const LValue *a, size_t n) -> MultiValue {
                return (*static_cast<D *>(p))(L, a, n);
            };
        }
    }
};

struct LCFunction : public LHeader {
    CFunctionType func;
    MultiValue (*direct)(LState *, const LValue *, size_t) = nullptr;
    //------------------ box/invoke/invoke_one: the callable's raw box and its entries, so a call site skips the CFunctionType load
    void *box = nullptr;
    CFunctionType::InvokeFn invoke = nullptr;
    CFunctionType::OneInvokeFn invoke_one = nullptr;
    //------------------ lua_body: a generated Lua body roots its own arguments, so call_lua skips the RootRange
    bool lua_body = false;
    //------------------ fast_unwind_safe: the generated body has no stack object whose destructor a longjmp would skip
    bool fast_unwind_safe = false;
    LTable *env = nullptr;
    LValue self_ref;
    std::vector<LUpValue> gc_cells;
    //------------------ box_free: native closures own raw state in box and release it here
    void (*box_free)(void *) = nullptr;
    LCFunction(CFunctionType f);
    ~LCFunction();
};

//------------------ Fast path for LCFunction direct calls
MultiValue call_direct(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs = default_call_site());

//------------------ Rooted call wrappers (defined after LState; alias func + args into a RootRange around a call)
MultiValue call_function_rooted(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs = default_call_site());
MultiValue call_direct_rooted(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs = default_call_site());
MultiValue call_cfunc_rooted(
    LState *L, CFunctionType f, const LValue *args, size_t count, const CallSite *cs = default_call_site());

//------------------ Userdata block
struct LUserdata : public LHeader {
    LTable *metatable;
    size_t size;
    LUserdata *meta_next = nullptr;
    //------------------ uservalue: debug library uservalues (one slot), marked by the collector with the block
    LValue uservalue;

    void *data() { return reinterpret_cast<char *>(this) + sizeof(LUserdata); }
};

//------------------ C function registration entry
struct LReg {
    const char *name;
    CFunctionType func;
};

//------------------ Raw C function pointer type
using RawCFunction = MultiValue (*)(LState *, const LValue *, size_t);

MultiValue call_cfunc_rooted(
    LState *L, RawCFunction f, const LValue *args, size_t count, const CallSite *cs = default_call_site());

//------------------ C function registration (lazy init)
struct LazyReg {
    const char *name;
    RawCFunction func;
};

//------------------ Hash/array table: EMPTY=0 makes calloc'd arrays valid; TOMBSTONE keeps evacuated slots probing.
static constexpr uint64_t HASH_EMPTY = 0;
static constexpr uint64_t HASH_TOMBSTONE = 0xFFFFFFFFFFFFFFFEULL;

struct alignas(8) HashEntry {
    TValue key;
    TValue val;
    ValueType ktype;
    ValueType vtype;
};

static_assert(sizeof(HashEntry) == 24, "HashEntry must be 24 bytes");

struct LTable;
struct LTableExt;

static constexpr int LTABLE_IC_SIZE = 8;
//------------------ LTABLE_INLINE_HASH: hash slots carried inside LTableExt, so a small table costs one allocation and one pointer chase instead of a separate calloc'd block
static constexpr size_t LTABLE_INLINE_HASH = 4;
//------------------ LTABLE_PROP_SLOTS: named string fields live in dense slots. A table points at a shared LTableShape that maps each key to its slot, so a small record needs no hash lookup and no per-table key storage. Tables with more fields, or weak tables, use the hash.
static constexpr int LTABLE_PROP_SLOTS = 12;
static constexpr uint32_t LTABLE_PROP_MISS = 0xFFFFFFFFu;

struct LTable;

struct LTableShape {
    const LTableShape *parent = nullptr;
    LValue key;
    //------------------ slot_keys: key of each dense slot, in slot order, so scans skip the parent walk
    LValue slot_keys[LTABLE_PROP_SLOTS];
    uint32_t slot = 0;
    uint32_t slot_count = 0;
    //------------------ hash: low 32 bits of the key's content hash, so a wrong field rejects without a string load
    uint32_t hash = 0;
    //------------------ bloom/bloom2: two bits per key hash of this shape chain, so a missing key skips the parent walk
    uint64_t bloom = 0;
    uint64_t bloom2 = 0;
};

//------------------ LTableProps: value storage for the dense slots; the keys live in the shared shape. types first: with props at LTable offset 104, every types[slot] byte shares the table's second cache line with shape and metatable, and vals[0] starts there too.
struct LTableProps {
    ValueType types[LTABLE_PROP_SLOTS];
    uint8_t types_pad[4];
    TValuePayload vals[LTABLE_PROP_SLOTS];
};
static_assert(sizeof(LTableProps) == 112, "LTableProps must hold twelve value slots");

//------------------ LTableFieldSite: compact per-source-site cache of (shape, slot) for one constant string key
struct LTableFieldSite {
    //------------------ two shape entries: the most recent shape first, then the previous one; slots are bytes (0..11 or 0xFF for a miss), so a hot site stays inside half a cache line
    const LTableShape *shape[2] = {};
    //------------------ hash receiver cache: slot of this site's string key in a hash table with this slot count, validated by the key stored at the slot, so instances with the same layout share it
    uint32_t hash_slot = 0;
    uint32_t hash_size = 0;
    uint8_t slot[2] = {};
    uint8_t site_pad[6] = {};
};
static_assert(sizeof(LTableFieldSite) == 32, "LTableFieldSite must stay 32 bytes");

struct LTableInlineCache {
    uint32_t entry_idx = 0;
    uint32_t table_ver = 0;
};

//------------------ table_ic_index: direct-mapped slot for the per-table inline lookup cache
CLX_INLINE_HOT uint32_t table_ic_index(const LValue &key) {
    const uint64_t p = key.val.payload.u64;
    return static_cast<uint32_t>(p ^ (p >> 17) ^ (p >> 33) ^ (p >> 5) ^ (p >> 11)) % LTABLE_IC_SIZE;
}

static constexpr int LTABLE_METHOD_CACHE = 64;

//------------------ LTableMethodCache: where a metatable's __index chain last found one method name, so a repeated method call skips the walk. 'owner' is a chain node, so the chain keeps it alive; clx_chain_epoch moves whenever any chain node changes shape.
struct LTableMethodCache {
    uint64_t key_payload = 0;
    LTable *owner = nullptr;
    const LTableShape *owner_shape = nullptr;
    uint32_t slot = 0;
    uint32_t stamp = 0;
    uint32_t owner_ver = 0;
    uint32_t epoch = 0;
    uint8_t where = 0;
};

static constexpr int LTABLE_METHOD_SITE = 4;

//------------------ LTableMethodSite: a call site's recent method hits, replaced round-robin. The ext id rejects a recycled class and the chain epoch rejects a changed __index chain, so a stale entry never wins. Four entries cover a site that sees a few classes.
struct LTableMethodSite {
    struct Entry {
        //------------------ each site has one constant method key, so an entry only needs the class table and a receiver marker: nullptr marks a string receiver, 1 marks a table receiver
        LTable *mt = nullptr;
        const void *recv_id = nullptr;
        TValue value;
        uint32_t ext_id = 0;
        //------------------ low 18 bits: method key hash for receiver bloom probes; bits 18+: result ValueType
        uint32_t kv = 0;
        CLX_INLINE uint32_t key_hash() const { return kv & 0x3FFFFu; }
        CLX_INLINE ValueType vtype() const { return static_cast<ValueType>(kv >> 18); }
    };
    struct Extra {
        Entry entries[LTABLE_METHOD_SITE - 1];
    };
    //------------------ first entry inline: a monomorphic site never allocates
    Entry first{};
    Extra *extra = nullptr;
    //------------------ last_shape: receiver shape already proven to hide no own field with this site's key
    const LTableShape *last_shape = nullptr;
    uint32_t epoch = 0;
    uint8_t next = 1;
    uint8_t site_pad[3] = {};
};
static_assert(sizeof(LTableMethodSite::Entry) == 32, "method site entry must stay 32 bytes");
static_assert(sizeof(LTableMethodSite) == 56, "method site must stay 56 bytes");

//------------------ Lazily-allocated hash/metatable state (keeps LTable compact)
struct LTableExt {
    //------------------ hot line: hash header + method-cache identity/blooms, reset together on table recycle
    HashEntry *entries = nullptr;
    uint64_t *hash_bitmap = nullptr;
    //------------------ ext_id: this ext's identity for call-site method caches, 0 until the first cache fill asks for one, and back to 0 when a recycled table takes the ext over
    uint64_t ext_id = 0;
    //------------------ string_key_bloom: bits of string hashes ever written to this table, so a method cache hit can prove that the receiver has no own field shadowing the method
    uint64_t string_key_bloom = 0;
    uint64_t string_key_bloom2 = 0;
    //------------------ absent_bloom: bits of method-name hashes probed absent on this hash-mode receiver, so a bloom false positive does not force an own-field probe on every call
    uint64_t absent_bloom = 0;
    uint64_t absent_bloom2 = 0;
    //------------------ 32-bit counts: a table with 4G hash slots is not a case worth 12 bytes per table
    uint32_t hash_size = 0;
    //------------------ hash_stale_cap: recycled ext with stale entries; capacity to restore on first hash use
    uint32_t hash_stale_cap = 0;
    //------------------ second line: reset/weak-cache state and hot lookup handles
    uint32_t hash_count = 0;
    uint32_t hash_tombs = 0;
    uint32_t hash_version = 0;
    uint32_t newindex_ver = 0;
    LTable *index_table = nullptr;
    LTableMethodCache *mcache = nullptr;
    //------------------ hash_inline: entries and hash_bitmap point at the block below, which the ext owns (no free, no heap accounting). hash_size is still the authoritative slot count.
    uint8_t hash_inline = 0;
    //------------------ index_kind: this metatable's __index, cached: 0 = unknown, 1 = absent, 2 = table; a value of any other type is left at 0, so the rare __index function is not cached
    uint8_t index_kind = 0;
    //------------------ chain_node: this table is a step of a cached method lookup, so a shape change must move clx_chain_epoch
    uint8_t chain_node = 0;
    //------------------ newindex_absent: metatable's __newindex was absent at newindex_ver (its prop_version)
    uint8_t newindex_absent = 0;
    //------------------ __mode cache: 1 = weak keys, 2 = weak values, valid while the metatable's hash version holds
    uint8_t weak_mode = 0;
    //------------------ vm_dirty: set when clx writes into the copy, so only a changed copy is written back
    uint8_t vm_dirty = 0;
    uint32_t weak_stamp = 0;
    LTable *weak_meta = nullptr;
    //------------------ ic: embedded, not a separate allocation; hash_version guards every entry, so a recycled ext cannot serve a stale slot
    LTableInlineCache ic[LTABLE_IC_SIZE];
    //------------------ inline hash storage follows the cache; small tables keep it in the same allocation
    HashEntry inl_entries[LTABLE_INLINE_HASH];
    uint64_t inl_bitmap = 0;
    LTable *meta_next = nullptr;
    LTable *meta_prev = nullptr;
    LTableExt *free_next = nullptr;
    //------------------ vm_origin: VM registry reference to the table this copy came from, or -1; it pins that VM table
    int vm_origin = -1;
    //------------------ dense property values for compact tables (full tables keep them inline)
    LTableProps props{};
    //------------------ third bloom word: only touched when the first two bits hit, so a method-name miss avoids the false positives that used to force a per-instance hash probe
    uint64_t string_key_bloom3 = 0;
    uint64_t absent_bloom3 = 0;
    ~LTableExt() {
        delete[] mcache;
    }
    LTableExt() = default;
    LTableExt(const LTableExt &) = delete;
    LTableExt &operator=(const LTableExt &) = delete;
};

struct LTable : public LHeader {
    TValue *array;
    ValueType *array_types;
    size_t array_size;
    size_t array_cap;
    //------------------ array_lim: array[0..array_lim-1] are all non-nil; a stale-low hint only costs a rescan. A 32-bit hint keeps the array-only table at 88 bytes; counts above 4G truncate low, and a low hint only costs one rescan.
    uint32_t array_lim;
    ValueType small_array_types[2];
    TValue small_array[2];

    LTableExt *ext;
    //------------------ metatable: kept here, so a table with a metatable and no hash needs no ext allocation
    LTable *metatable = nullptr;
    //------------------ shared shape of the dense string-key slots; nullptr means string keys use the hash
    const LTableShape *shape = nullptr;
    //------------------ prop_version: bumps when a field becomes present, so method caches reject a new shadow
    uint32_t prop_version = 0;
    //------------------ dense property values
    LTableProps props;

    LTable();
    ~LTable();

    LValue gettable(const LValue &key);
    void settable(const LValue &key, const LValue &val);
    //------------------ op_direct: fused single-walk t[k]=t[k]<op>amount; misses take the full generic path (arith-on-nil, metatables).
    void op_direct(LState *L, const LValue &obj, const LValue &key, double amount, int op_kind, bool nil_ok);

    LValue get_value(LState *L, const LValue &key);
    void set_value(LState *L, const LValue &key, const LValue &val, LTableFieldSite *site = nullptr);
    //------------------ gettable_after_ic_miss: skip the inline-cache probe the caller already did
    LValue gettable_after_ic_miss(const LValue &key, uint32_t *out_hash_slot = nullptr);
    //------------------ get_value_after_miss: the object's own key is known absent, so start at its metatable
    LValue get_value_after_miss(LState *L, const LValue &key);
    //------------------ get_value_after_miss_cached: the same walk, filling the metatable's method cache
    LValue get_value_after_miss_cached(LState *L, const LValue &key, LTableExt *mex);
    //------------------ shape_compact: rebuild the dense shape without deleted slots, or report false if full
    bool shape_compact();
    //------------------ materialize_props: move dense fields into the hash before weak tracking or hash fallback
    void materialize_props();

    void bind(const char *name, const LValue &val);
    void bind(LState *L, const char *name, CFunctionType func);
    void bind_all(LState *L, std::initializer_list<LReg> funcs);

    //------------------ presize_hash: pre-allocate storage for `expected` entries at 1/2 load; no-op if already large enough.
    void presize_hash(size_t expected);

private:
    void resize_hash(size_t new_size);
};

static_assert(sizeof(LTable) <= 256, "LTable must stay within four cache lines");

//------------------ LTABLE_COMPACT_BYTES: size of a table with no inline property block. Array-only constructors use this class, so {a, b} nodes do not pay for unused fields.
static constexpr size_t LTABLE_COMPACT_BYTES = sizeof(LTable) - sizeof(LTableProps);
static_assert(LTABLE_COMPACT_BYTES >= 88, "compact table must hold the header, array fields and two small slots");
static_assert(LTABLE_COMPACT_BYTES % alignof(LTable) == 0, "compact table slots must stay aligned");

//------------------ table_alloc_bytes: actual slab slot size for this table
CLX_INLINE size_t table_alloc_bytes(const LTable *t) {
    return (t->flags & LFLAG_COMPACT) ? LTABLE_COMPACT_BYTES : sizeof(LTable);
}

//------------------ table_props_ro: dense property values, or null for a compact table without an extension
CLX_INLINE_HOT const LTableProps *table_props_ro(const LTable *t) {
    if (t->flags & LFLAG_COMPACT)
        return t->ext ? &t->ext->props : nullptr;
    return &t->props;
}

//------------------ table_props_mut: dense property values, allocating the extension a compact table needs
CLX_INLINE_HOT LTableProps *table_props_mut(LTable *t) {
    if (t->flags & LFLAG_COMPACT) {
        if (!t->ext)
            t->ext = new LTableExt();
        return &t->ext->props;
    }
    return &t->props;
}

//------------------ table_props_existing: mutable dense properties, or null when a compact table has no extension
CLX_INLINE_HOT LTableProps *table_props_existing(LTable *t) {
    if (t->flags & LFLAG_COMPACT)
        return t->ext ? &t->ext->props : nullptr;
    return &t->props;
}

//------------------ table_clear_props: clear the value types of the first `count` property slots
CLX_INLINE_HOT void table_clear_props(LTable *t, uint32_t count) {
    LTableProps *pv = table_props_existing(t);
    if (!pv)
        return;
    const uint32_t n = count < static_cast<uint32_t>(LTABLE_PROP_SLOTS) ? count : static_cast<uint32_t>(LTABLE_PROP_SLOTS);
    std::memset(pv->types, 0, n * sizeof(ValueType));
}

//------------------ table_shape_root/add: interned shapes shared by tables with the same field order
extern const LTableShape clx_shape_root;
CLX_INLINE_HOT const LTableShape *table_shape_root() { return &clx_shape_root; }
const LTableShape *table_shape_add(const LTableShape *parent, const LValue &key);
struct ShapeTransitionCacheEntry {
    const LTableShape *parent = nullptr;
    uint64_t key_payload = 0;
    const LTableShape *child = nullptr;
};
static_assert(sizeof(ShapeTransitionCacheEntry) == 24, "shape transition cache entry must stay 24 bytes");
extern thread_local ShapeTransitionCacheEntry shape_transition_cache[2048];
CLX_INLINE_HOT size_t table_shape_transition_slot(const LTableShape *parent, uint64_t key_payload) {
    return static_cast<size_t>(
        ((reinterpret_cast<uintptr_t>(parent) >> 3) ^ (key_payload >> 4) ^ (key_payload >> 13)) & 2047u);
}
CLX_INLINE_HOT const LTableShape *table_shape_transition_find(const LTableShape *parent, const LValue &key) {
    if (!parent || parent->slot_count >= static_cast<uint32_t>(LTABLE_PROP_SLOTS))
        return nullptr;
    const uint64_t kp = key.val.payload.u64;
    size_t idx = table_shape_transition_slot(parent, kp);
    for (int probe = 0; probe < 8; ++probe) {
        const ShapeTransitionCacheEntry &ce = shape_transition_cache[idx];
        if (ce.parent == parent && ce.key_payload == kp)
            return ce.child;
        if (!ce.child)
            return nullptr;
        idx = (idx + 1) & 2047u;
    }
    return nullptr;
}
CLX_INLINE_HOT void table_shape_transition_insert(const LTableShape *parent, uint64_t kp, const LTableShape *child) {
    size_t idx = table_shape_transition_slot(parent, kp);
    const size_t home = idx;
    for (int probe = 0; probe < 8; ++probe) {
        ShapeTransitionCacheEntry &ce = shape_transition_cache[idx];
        if (!ce.child || (ce.parent == parent && ce.key_payload == kp)) {
            ce.parent = parent;
            ce.key_payload = kp;
            ce.child = child;
            return;
        }
        idx = (idx + 1) & 2047u;
    }
    ShapeTransitionCacheEntry &ce = shape_transition_cache[home];
    ce.parent = parent;
    ce.key_payload = kp;
    ce.child = child;
}
CLX_INLINE_HOT const LTableShape *table_shape_add_fast(const LTableShape *parent, const LValue &key) {
    const LTableShape *found = table_shape_transition_find(parent, key);
    if (found)
        return found;
    return table_shape_add(parent, key);
}

//------------------ table_hint_on_array_write: O(1) array_lim upkeep for a direct array-part write
CLX_INLINE_HOT void table_hint_on_array_write(LTable *t, size_t idx0, ValueType vt) {
    size_t h = t->array_lim;
    if (vt == Nil) {
        if (idx0 < h)
            t->array_lim = idx0;
    } else if (idx0 == h) {
        t->array_lim = h + 1;
    }
}

//------------------ table_array_prefix_len: first nil in the array part from the hint, healing array_lim
CLX_INLINE_HOT size_t table_array_prefix_len(LTable *t) {
    size_t h = t->array_lim;
    size_t n = t->array_size;
    if (h < n)
        h += clx_find_first_nil(reinterpret_cast<const uint8_t *>(t->array_types) + h, n - h);
    t->array_lim = h;
    return h;
}

//------------------ LTable layout: the hot array fields follow the 16-byte LHeader and fill the first cache line

//------------------ Generational write barrier

void gc_barrier_header(LState *L, LHeader *owner, const LValue &newval);

CLX_INLINE_HOT void gc_barrier(LState *L, LHeader *owner, const LValue &newval) {
    if (owner->age == AGE_YOUNG || !newval.is_gc_obj())
        return;
    gc_barrier_header(L, owner, newval);
}

CLX_INLINE_HOT void gc_barrier_table(LState *L, const LTable *owner, const LValue &newval) {
    if (owner->age == AGE_YOUNG || !newval.is_gc_obj())
        return;
    gc_barrier_header(L, const_cast<LTable *>(owner), newval);
}

//------------------ gc_barrier_table: tag-based barrier for sites already holding a raw TValue/ValueType pair
CLX_INLINE_HOT void gc_barrier_table(LState *L, const LTable *owner, const TValue &v, ValueType t) {
    if (owner->age == AGE_YOUNG || !is_gc_obj_tag(t))
        return;
    gc_barrier_header(L, const_cast<LTable *>(owner), LValue(v, t));
}

void gc_barrier_cell(LState *L, const LUpValue &cell, const LValue &newval);

//------------------ LTable accessor helpers (compact-layout indirection)
CLX_INLINE LTable *tbl_metatable(const LTable *t) {
    return t->metatable;
}

//------------------ next_table_ext_id: a fresh process-wide id, taken only by a method cache fill
uint64_t next_table_ext_id();

extern thread_local LState *clx_current_L;
LTableExt *tbl_alloc_ext_slow(size_t hash_capacity = 0);
//------------------ table_ext_reset_reuse: clear one table life's hash and lookup caches before a recycled owner reuses it
void table_ext_reset_reuse(LTableExt *ex, bool reset_meta);
CLX_INLINE LTableExt *tbl_ensure_ext(LTable *t, size_t hash_capacity = 0) {
    if (t->ext == nullptr)
        t->ext = tbl_alloc_ext_slow(hash_capacity);
    return t->ext;
}

//------------------ tbl_method_ext_id: the cache identity of this ext, assigned on first use so that table creation and table recycle take no atomic
CLX_INLINE_HOT uint64_t tbl_method_ext_id(LTableExt *ex) {
    uint64_t id = ex->ext_id;
    if (id == 0) {
        id = next_table_ext_id();
        ex->ext_id = id;
    }
    return id;
}

//------------------ clx_chain_epoch: moves when a table that a cached method lookup walked through changes its __index field or its metatable, so every cached chain result stops matching at once. Per thread, because each thread caches over its own tables.
extern thread_local uint32_t clx_chain_epoch;

//------------------ table_note_write: invalidate VM copy state / __index cache / method chain only when flagged
CLX_INLINE_HOT void table_note_write(LTable *t, bool string_key = true) {
    uint16_t fl = t->flags;
    if (!(fl & LFLAG_TABLE_META_MASK))
        return;
    LTableExt *ex = t->ext;
    if (fl & LFLAG_VM_ORIGIN) {
        if (ex && ex->vm_origin >= 0)
            ex->vm_dirty = 1;
    }
    if (string_key && (fl & (LFLAG_INDEX_CACHED | LFLAG_CHAIN_NODE))) {
        if (fl & LFLAG_INDEX_CACHED) {
            t->flags &= static_cast<uint16_t>(~LFLAG_INDEX_CACHED);
            if (ex)
                ex->index_kind = 0;
        }
        if (fl & LFLAG_CHAIN_NODE)
            clx_chain_epoch++;
    }
}

CLX_INLINE void tbl_set_metatable(LTable *t, LTable *m) {
    t->metatable = m;
    if (t->ext) {
        t->ext->hash_version++;
        if (t->flags & LFLAG_CHAIN_NODE)
            clx_chain_epoch++;
    }
}

//------------------ table_array_block_bytes: one block holding TValue[cap] then ValueType[cap], freed in one call
CLX_INLINE size_t table_array_block_bytes(size_t cap) {
    return cap * sizeof(TValue) + cap * sizeof(ValueType);
}

CLX_INLINE_HOT void table_alloc_array(TValue *&arr, ValueType *&types, size_t cap) {
    if (cap == 0) {
        arr = nullptr;
        types = nullptr;
        return;
    }
    char *mem = static_cast<char *>(std::calloc(1, table_array_block_bytes(cap)));
    if (!mem)
        throw std::bad_alloc();
    arr = reinterpret_cast<TValue *>(mem);
    types = reinterpret_cast<ValueType *>(mem + cap * sizeof(TValue));
}

CLX_INLINE_HOT void table_free_array(TValue *&arr, ValueType *&types, const TValue *small_block) {
    if (arr && arr != small_block)
        std::free(arr);
    arr = nullptr;
    types = nullptr;
}

//------------------ table_hash_block_bytes: one calloc holding entries[cap] then bitmap words, freed in one call
CLX_INLINE size_t table_hash_block_bytes(size_t cap) {
    return cap * sizeof(HashEntry) + ((cap + 63) / 64) * sizeof(uint64_t);
}

CLX_INLINE_HOT void table_alloc_hash(HashEntry *&entries, uint64_t *&bitmap, size_t cap) {
    if (cap == 0) {
        entries = nullptr;
        bitmap = nullptr;
        return;
    }
    char *mem = static_cast<char *>(std::calloc(1, table_hash_block_bytes(cap)));
    if (!mem)
        throw std::bad_alloc();
    entries = reinterpret_cast<HashEntry *>(mem);
    bitmap = reinterpret_cast<uint64_t *>(mem + cap * sizeof(HashEntry));
}

CLX_INLINE_HOT void table_free_hash(HashEntry *&entries, uint64_t *&bitmap) {
    if (entries)
        std::free(entries);
    entries = nullptr;
    bitmap = nullptr;
}


//------------------ table_heap_bytes: heap bytes owned by a table's side buffers (mirrors the free paths); arena tables own none
CLX_INLINE_HOT size_t table_heap_bytes(const LTable *t) {
    if (t->flags & LFLAG_ARENA)
        return 0;
    size_t b = 0;
    if (t->array && t->array != t->small_array)
        b += t->array_cap * (sizeof(TValue) + sizeof(ValueType));
    if (t->ext) {
        b += sizeof(LTableExt);
        LTableExt *ex = t->ext;
        if (ex->entries && !ex->hash_inline) {
            const size_t cap = ex->hash_size ? ex->hash_size : ex->hash_stale_cap;
            b += cap * sizeof(HashEntry);
            b += ((cap + 63) / 64) * sizeof(uint64_t);
        }
    }
    return b;
}

//------------------ Wyhash secret constants
static constexpr uint64_t WY_SECRET0 = 0xa0761d6478bd642fULL;
static constexpr uint64_t WY_SECRET1 = 0xe7037ed1a0b428dbULL;

//------------------ 64-bit wyhash mix
static CLX_INLINE_HOT uint64_t wyhash64(uint64_t v) {
    v ^= WY_SECRET0;
    uint64_t lo, hi;
    lo = clx_umul128(v, v ^ WY_SECRET1, &hi);
    return lo ^ hi;
}

//------------------ SWAR hash for <=8 byte strings
static CLX_INLINE uint64_t swar_hash_8(const char *p, size_t len) {
    uint64_t data = 0;
    if (len > 0 && len <= 8)
        clx_memcpy(&data, p, len);
    return wyhash64(data ^ static_cast<uint64_t>(len));
}

//------------------ Wyhash for arbitrary-length strings
static CLX_INLINE uint64_t wyhash_str(const char *p, size_t len) {
    uint64_t seed = WY_SECRET0 ^ static_cast<uint64_t>(len);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t chunk;
        clx_memcpy(&chunk, p + i, 8);
        chunk ^= WY_SECRET1;
        uint64_t lo, hi;
        lo = clx_umul128(seed, chunk, &hi);
        seed = lo ^ hi;
    }
    uint64_t tail = 0;
    size_t rem = len - i;
    if (rem > 0) {
        if (rem >= 4) {
            uint32_t lo, hi;
            clx_memcpy(&lo, p + i, 4);
            clx_memcpy(&hi, p + i + rem - 4, 4);
            tail = (static_cast<uint64_t>(hi) << 32) | lo;
        } else if (rem >= 2) {
            uint16_t lo;
            clx_memcpy(&lo, p + i, 2);
            tail = (static_cast<uint64_t>(p[i + rem - 1]) << 16) | lo;
        } else {
            tail = static_cast<uint8_t>(p[i]);
        }
        tail ^= WY_SECRET1;
        uint64_t lo, hi;
        lo = clx_umul128(seed, tail, &hi);
        seed = lo ^ hi;
    }
    return seed ^ (seed >> 32);
}

//------------------ Hash an LValue by type
static CLX_INLINE_HOT uint64_t lvalue_hash(const LValue &key) {
    if (key.type == ValueType::String) {
        if (key.val.payload.u64 >> 56) {
            uint32_t len = static_cast<uint32_t>(key.val.payload.u64 >> 56);
            const char *data = reinterpret_cast<const char *>(&key.val.payload.u64);
            return swar_hash_8(data, len);
        }
        if (key.val.payload.u64 == 0)
            return swar_hash_8("", 0);
        const char *ptr = static_cast<const char *>(key.val.payload.ptr);
        uint32_t h_low;
        clx_memcpy(&h_low, ptr - 16, 4);
        return h_low;
    }
    if (key.type == ValueType::Int64) {
        double vd = static_cast<double>(key.val.payload.i64);
        uint64_t v;
        clx_memcpy(&v, &vd, sizeof(uint64_t));
        v ^= WY_SECRET0;
        uint64_t lo, hi;
        lo = clx_umul128(v, v ^ WY_SECRET1, &hi);
        return lo ^ hi;
    }
    uint64_t v = key.val.payload.u64 ^ (static_cast<uint64_t>(static_cast<uint8_t>(key.type)) << 56);
    v ^= WY_SECRET0;
    uint64_t lo, hi;
    lo = clx_umul128(v, v ^ WY_SECRET1, &hi);
    return lo ^ hi;
}

//------------------ tombstone_payload: nonzero tag for a deleted hash slot that keeps the key hash
static CLX_INLINE uint64_t tombstone_payload(const LValue &key) {
    uint64_t h = lvalue_hash(key);
    return h == HASH_EMPTY ? HASH_TOMBSTONE : h;
}

//------------------ Fast cross-type equality (string/int/number/double)
static CLX_INLINE_HOT bool lvalue_eq_fast(const LValue &a, const LValue &b) {
    if (a.val.payload.u64 == b.val.payload.u64 && a.type == b.type)
        return true;
    bool a_str = a.type == ValueType::String;
    bool b_str = b.type == ValueType::String;
    if (a_str && b_str) {
        uint64_t pa = a.val.payload.u64;
        uint64_t pb = b.val.payload.u64;
        bool a_inl = (pa >> 56) != 0;
        bool b_inl = (pb >> 56) != 0;
        if (a_inl && b_inl)
            return false;
        if (!a_inl && !b_inl && pa != 0 && pb != 0) {
            uint32_t ha, hb;
            clx_memcpy(&ha, reinterpret_cast<const char *>(pa) - 16, 4);
            clx_memcpy(&hb, reinterpret_cast<const char *>(pb) - 16, 4);
            if (ha != hb)
                return false;
        }
        uint32_t al = a.string_len();
        uint32_t bl = b.string_len();
        return al == bl && clx_memcmp(a.as_string(), b.as_string(), al) == 0;
    }
    if ((a.type == ValueType::Int64 && b.type == ValueType::Double)
        || (a.type == ValueType::Double && b.type == ValueType::Int64)) {
        double da = a.as_number(), db = b.as_number();
        return da == db;
    }
    return false;
}

//------------------ table_shape_key_eq: callers already matched the low-32 hash; compare length and bytes
bool table_shape_key_eq(const LTableShape *shape, const LValue &key);

//------------------ shape lookup cache: (shape, key payload) -> slot, hit from dynamic-key reads
static constexpr uint32_t LSHAPE_LOOKUP_CACHE = 256;
struct LShapeLookupCacheEntry {
    const LTableShape *shape;
    uint64_t key_payload;
    uint32_t slot;
};
extern thread_local LShapeLookupCacheEntry clx_shape_lookup_cache[LSHAPE_LOOKUP_CACHE];

//------------------ table_shape_find_slow: unchanged parent-chain lookup for cache misses
CLX_INLINE_HOT uint32_t table_shape_find_slow(const LTableShape *shape, const LValue &key) {
    uint32_t kh = static_cast<uint32_t>(lvalue_hash(key));
    if (shape->slot_count >= 3
        && (!(shape->bloom & (1ULL << (kh & 63))) || !(shape->bloom2 & (1ULL << ((kh >> 6) & 63)))))
        return LTABLE_PROP_MISS;
    for (; shape && shape->slot_count != 0; shape = shape->parent) {
        if (shape->hash == kh) {
            const LValue &sk = shape->key;
            if (sk.type == key.type && sk.val.payload.u64 == key.val.payload.u64)
                return shape->slot;
            if (table_shape_key_eq(shape, key))
                return shape->slot;
        }
    }
    return LTABLE_PROP_MISS;
}

//------------------ table_shape_find: slot of a string key in a shape chain, or LTABLE_PROP_MISS
CLX_INLINE_HOT uint32_t table_shape_find(const LTableShape *shape, const LValue &key) {
    if (!shape || shape->slot_count == 0)
        return LTABLE_PROP_MISS;
    if (key.type != ValueType::String)
        return table_shape_find_slow(shape, key);
    const uint64_t kp = key.val.payload.u64;
    const uint32_t ci = static_cast<uint32_t>(((reinterpret_cast<uintptr_t>(shape) >> 4) ^ (kp >> 5) ^ (kp >> 17))
                                             ) & (LSHAPE_LOOKUP_CACHE - 1);
    LShapeLookupCacheEntry &ce = clx_shape_lookup_cache[ci];
    if (ce.shape == shape && ce.key_payload == kp)
        return ce.slot;
    const uint32_t r = table_shape_find_slow(shape, key);
    ce.shape = shape;
    ce.key_payload = kp;
    ce.slot = r;
    return r;
}

//------------------ table_shape_key_at: the string key stored at one property slot of a shape
CLX_INLINE_HOT LValue table_shape_key_at(const LTableShape *shape, uint32_t slot) {
    if (shape && slot < shape->slot_count)
        return shape->slot_keys[slot];
    while (shape && shape->slot > slot)
        shape = shape->parent;
    return (shape && shape->slot == slot) ? shape->key : LValue();
}

//------------------ prop_value: one dense property slot as an LValue
CLX_INLINE_HOT LValue prop_value(const LTableProps *p, uint32_t slot) {
    return LValue(TValue(p->vals[slot].u64), p->types[slot]);
}

//------------------ Interned string header: [hash_lo u32][mark u32][len u32][flags u32] 16 bytes before the chars
static constexpr uint32_t CLX_STRING_MARK_STATIC = 0x80;
static constexpr uint32_t CLX_STRING_FLAG_CHARGED = 1;

//------------------ clx_string_header_word — read one 32-bit header word at byte offset off (0..12) before the chars
CLX_INLINE uint32_t clx_string_header_word(const char *s, size_t off) {
    uint32_t v;
    clx_memcpy(&v, s - 16 + off, 4);
    return v;
}

//------------------ clx_string_set_header_word — write one 32-bit header word at byte offset off (0..12) before the chars
CLX_INLINE void clx_string_set_header_word(const char *s, size_t off, uint32_t v) {
    clx_memcpy(const_cast<char *>(s) - 16 + off, &v, 4);
}

//------------------ clx_string_mark — collection mark word of an interned string (offset 4)
CLX_INLINE uint32_t clx_string_mark(const char *s) { return clx_string_header_word(s, 4); }

//------------------ clx_string_set_mark — set the collection mark word of an interned string
CLX_INLINE void clx_string_set_mark(const char *s, uint32_t v) { clx_string_set_header_word(s, 4, v); }

//------------------ clx_string_flags — accounting flags of an interned string (offset 12)
CLX_INLINE uint32_t clx_string_flags(const char *s) { return clx_string_header_word(s, 12); }

//------------------ clx_string_set_flags — set the accounting flags of an interned string
CLX_INLINE void clx_string_set_flags(const char *s, uint32_t v) { clx_string_set_header_word(s, 12, v); }

//------------------ Bump arena for interned strings
struct StringArena {
    struct Block {
        char *base;
        size_t used;
        size_t capacity;
        Block *next;

        Block(size_t cap)
            : base(new char[cap])
            , used(0)
            , capacity(cap)
            , next(nullptr) { }

        ~Block() { delete[] base; }
    };

    Block *head = nullptr;
    Block *current = nullptr;
    size_t block_size;
    std::vector<char *> free_lists;

    static constexpr size_t DEFAULT_BLOCK_SIZE = 65536;

    StringArena(size_t bs = DEFAULT_BLOCK_SIZE)
        : block_size(bs) {
        head = current = new Block(block_size);
    }

    ~StringArena() {
        Block *b = head;
        while (b) {
            Block *n = b->next;
            delete b;
            b = n;
        }
    }

    StringArena(const StringArena &) = delete;
    StringArena &operator=(const StringArena &) = delete;

    CLX_INLINE char *allocate(size_t size) {
        size = (size + 15) & ~size_t(15);
        size_t cls = size >> 4;
        if (cls < free_lists.size()) {
            char *mem = free_lists[cls];
            if (mem) {
                char *next;
                clx_memcpy(&next, mem, sizeof(next));
                free_lists[cls] = next;
                return mem;
            }
        }
        if (!current || current->used + size > current->capacity) {
            Block *b = new Block(std::max(block_size, size));
            current->next = b;
            current = b;
        }
        char *result = current->base + current->used;
        current->used += size;
        return result;
    }

    //------------------ deallocate: push a swept string block onto its rounded-size free list for reuse
    CLX_INLINE void deallocate(char *mem, size_t size) {
        size = (size + 15) & ~size_t(15);
        size_t cls = size >> 4;
        if (cls >= free_lists.size()) {
            free_lists.reserve(cls + 1);
            while (free_lists.size() <= cls)
                free_lists.push_back(nullptr);
        }
        char *next = free_lists[cls];
        clx_memcpy(mem, &next, sizeof(next));
        free_lists[cls] = mem;
    }
};

//------------------ String pool: slots hold only the baked pointer; hash-low/length live in the string header (8-byte slots).
struct StringPool {
    struct Slot {
        char *baked;

        bool empty() const { return baked == nullptr; }
    };

    Slot *slots = nullptr;
    size_t capacity = 0;
    size_t count = 0;
    //------------------ live_bytes: charged bytes of live dynamic strings, rebuilt by each major sweep
    size_t live_bytes = 0;
    //------------------ owns_slots: false while slots point at a generated image, which the pool must never free
    bool owns_slots = true;
    //------------------ image_only: a generated image is read-only, so the first intern moves the slots to the heap
    bool image_only = false;
    StringArena arena;
    static constexpr size_t SHORT_CACHE_SIZE = 256;
    static constexpr size_t SHORT_STRING_MAX = 32;
    const char *short_cache[SHORT_CACHE_SIZE] = {};

    static constexpr size_t INIT_CAP = 64;

    StringPool()
        : arena(65536) {
        rehash(INIT_CAP);
    }

    ~StringPool() {
        if (owns_slots)
            delete[] slots;
    }

    //------------------ adopt: point the pool at a compile-time slot image; the image is read-only and stays owned by the binary
    void adopt(const Slot *image, size_t cap, size_t n) {
        if (owns_slots)
            delete[] slots;
        slots = const_cast<Slot *>(image);
        capacity = cap;
        count = n;
        owns_slots = false;
        image_only = true;
        clear_short_cache();
    }

    StringPool(const StringPool &) = delete;
    StringPool &operator=(const StringPool &) = delete;

    const char *intern(const char *str, size_t len, uint64_t h) {
        if (image_only || count * 2 >= capacity)
            rehash(capacity * 2);
        size_t mask = capacity - 1;
        size_t idx = h & mask;
        for (;;) {
            Slot &s = slots[idx];
            if (s.empty()) {
                s = make_slot(str, len, h);
                count++;
                return s.baked;
            }
            if (slot_matches(s.baked, str, len, h))
                return s.baked;
            idx = (idx + 1) & mask;
        }
    }

    const char *intern_preallocated(char *prealloc, uint64_t h, size_t len) {
        if (image_only || count * 2 >= capacity)
            rehash(capacity * 2);
        size_t mask = capacity - 1;
        size_t idx = h & mask;
        for (;;) {
            Slot &s = slots[idx];
            if (s.empty()) {
                s = make_slot(prealloc, len, h);
                delete[] (prealloc - 16);
                count++;
                return s.baked;
            }
            if (slot_matches(s.baked, prealloc, len, h)) {
                delete[] (prealloc - 16);
                return s.baked;
            }
            idx = (idx + 1) & mask;
        }
    }

    const char *lookup(const char *str, size_t len, uint64_t h) const {
        if (count == 0)
            return nullptr;
        size_t mask = capacity - 1;
        size_t idx = h & mask;
        for (;;) {
            const Slot &s = slots[idx];
            if (s.empty())
                return nullptr;
            if (slot_matches(s.baked, str, len, h))
                return s.baked;
            idx = (idx + 1) & mask;
        }
    }

    //------------------ intern_short: small direct-mapped cache for short temporary strings
    const char *intern_short(const char *str, size_t len, uint64_t h) {
        size_t idx = static_cast<size_t>((h >> 32) ^ (h >> 16)) & (SHORT_CACHE_SIZE - 1);
        const char *cached = short_cache[idx];
        if (cached && slot_matches(cached, str, len, h))
            return cached;
        const char *res = intern(str, len, h);
        short_cache[idx] = res;
        return res;
    }

    void clear_short_cache() {
        for (size_t i = 0; i < SHORT_CACHE_SIZE; ++i)
            short_cache[i] = nullptr;
    }

    void reserve(size_t n) {
        if (n > capacity)
            rehash(n);
    }

    struct PrecomputedEntry {
        const char *s;
        uint32_t len;
        uint64_t hash;
        uint32_t slot;
    };

    void bulk_fill_precomputed(const PrecomputedEntry *entries, size_t n) {
        size_t total_arena = 0;
        for (size_t i = 0; i < n; ++i) {
            size_t entry_size = 16 + entries[i].len + 1;
            total_arena += (entry_size + 15) & ~size_t(15);
        }

        char *arena_base = arena.allocate(total_arena);
        char *arena_ptr = arena_base;

        for (size_t i = 0; i < n; ++i) {
            uint32_t len32 = entries[i].len;
            uint32_t h_low = static_cast<uint32_t>(entries[i].hash);
            uint32_t mark_static = CLX_STRING_MARK_STATIC;
            uint32_t flags_zero = 0;
            clx_memcpy(arena_ptr, &h_low, 4);
            clx_memcpy(arena_ptr + 4, &mark_static, 4);
            clx_memcpy(arena_ptr + 8, &len32, 4);
            clx_memcpy(arena_ptr + 12, &flags_zero, 4);
            clx_memcpy(arena_ptr + 16, entries[i].s, entries[i].len);
            arena_ptr[16 + entries[i].len] = '\0';

            Slot &s = slots[entries[i].slot];
            s.baked = arena_ptr + 16;

            size_t entry_size = 16 + entries[i].len + 1;
            arena_ptr += (entry_size + 15) & ~size_t(15);
        }
        count += n;
    }

private:
    static CLX_INLINE uint64_t short_load8(const char *p, size_t len) {
        if (len >= 4) {
            uint32_t lo, hi;
            clx_memcpy(&lo, p, 4);
            clx_memcpy(&hi, p + len - 4, 4);
            return (static_cast<uint64_t>(hi) << 32) | lo;
        }
        if (len >= 2) {
            uint16_t lo;
            clx_memcpy(&lo, p, 2);
            return (static_cast<uint64_t>(static_cast<uint8_t>(p[len - 1])) << 16) | lo;
        }
        return len ? static_cast<uint64_t>(static_cast<uint8_t>(p[0])) : 0;
    }

    //------------------ slot_matches: probe compare via the baked header (h_low at -16, len at -8)
    static bool slot_matches(const char *baked, const char *str, size_t len, uint64_t h) {
        uint32_t s_low;
        uint32_t s_len;
        clx_memcpy(&s_low, baked - 16, 4);
        clx_memcpy(&s_len, baked - 8, 4);
        if (s_low != static_cast<uint32_t>(h) || s_len != static_cast<uint32_t>(len))
            return false;
        if (len <= 8)
            return short_load8(baked, len) == short_load8(str, len);
        if (len <= 16) {
            uint64_t a0, b0, a1, b1;
            clx_memcpy(&a0, baked, 8);
            clx_memcpy(&b0, str, 8);
            if (a0 != b0)
                return false;
            clx_memcpy(&a1, baked + len - 8, 8);
            clx_memcpy(&b1, str + len - 8, 8);
            return a1 == b1;
        }
        if (len <= SHORT_STRING_MAX) {
            uint64_t a0, b0, a1, b1;
            clx_memcpy(&a0, baked, 8);
            clx_memcpy(&b0, str, 8);
            clx_memcpy(&a1, baked + 8, 8);
            clx_memcpy(&b1, str + 8, 8);
            if ((a0 ^ b0) | (a1 ^ b1))
                return false;
            clx_memcpy(&a0, baked + len - 16, 8);
            clx_memcpy(&b0, str + len - 16, 8);
            clx_memcpy(&a1, baked + len - 8, 8);
            clx_memcpy(&b1, str + len - 8, 8);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0;
        }
        return clx_memcmp(baked, str, len) == 0;
    }

    //------------------ slot_hash: cached header hash low 32 bits; index bits match the full hash below capacity 2^31.
    static uint64_t slot_hash(const char *baked) {
        uint32_t s_low;
        clx_memcpy(&s_low, baked - 16, 4);
        return s_low;
    }

    Slot make_slot(const char *str, size_t len, uint64_t h) {
        size_t total = 16 + len + 1;
        total = (total + 15) & ~size_t(15);
        char *mem = arena.allocate(total);
        uint32_t len32 = static_cast<uint32_t>(len);
        uint32_t h_low = static_cast<uint32_t>(h);
        uint32_t zero = 0;
        clx_memcpy(mem, &h_low, 4);
        clx_memcpy(mem + 4, &zero, 4);
        clx_memcpy(mem + 8, &len32, 4);
        clx_memcpy(mem + 12, &zero, 4);
        clx_copy_bytes(mem + 16, str, len);
        mem[16 + len] = '\0';
        return Slot { mem + 16 };
    }

    void rehash(size_t new_cap) {
        Slot *old = slots;
        size_t old_cap = capacity;
        bool old_owned = owns_slots;
        slots = new Slot[new_cap]();
        capacity = new_cap;
        owns_slots = true;
        image_only = false;
        size_t mask = new_cap - 1;
        for (size_t i = 0; i < old_cap; ++i) {
            if (!old[i].empty()) {
                size_t idx = slot_hash(old[i].baked) & mask;
                while (!slots[idx].empty())
                    idx = (idx + 1) & mask;
                slots[idx] = old[i];
            }
        }
        if (old_owned)
            delete[] old;
    }
};

//------------------ Coroutine thread status enum
enum ThreadStatus { THREAD_SUSPENDED = 0, THREAD_RUNNING = 1, THREAD_DEAD = 2, THREAD_NORMAL = 3 };

//------------------ Coroutine thread
struct LThread : public LHeader {
    LState *state;
    LValue function;
    int status;
    LThread *caller;
    MultiValue yield_args;
    MultiValue resume_args;
    bool is_main;
    bool has_error;
    bool close_requested;
    //---------- self_close: coroutine.close() was called on this running thread; its pending error is discarded
    bool self_close = false;
    //---------- closing: the thread is unwinding because it is being closed
    bool closing = false;
    //---------- close_error: a __close raised while closing; yield_args holds that error
    bool close_error = false;
    size_t stack_bytes = 0;
    bool fiber_started = false;
    bool pre_unwind = false;
    //------------------ yield_tail: the last yield ran as a return value, so resuming this body again only returns it
    bool yield_tail = false;
    //---------- started: true once the thread has been resumed at least once in its current incarnation
    bool started = false;
    //---------- yield_count: how often this thread continued after a yield; lua_callk/lua_pcallk diff it across a call to detect one
    int yield_count = 0;
    //---------- luaapi: backing ApiBundle for the Lua 5.5 C API (owned by libclx_capi)
    void *luaapi = nullptr;
    //---------- top_root: this thread's root-frame chain head; empty while the thread is running (the head lives in LState)
    RootRange *top_root = nullptr;
    //------------------ fast_jmp_buf: per-thread pcall state, stashed on every coroutine switch
    std::jmp_buf *fast_jmp_buf = nullptr;
    int fast_unwind_block = 0;
#if defined(_WIN32)
    LPVOID fiber;
    //------------------ stack_low: this fiber's own stack-overflow threshold, installed in LState on a switch
    char *stack_low = nullptr;
#elif (defined(__APPLE__) || defined(__linux__)) && (defined(__aarch64__) || defined(__x86_64__))
    CoroutineContext ctx;
    char *stack_memory;
#else
    ucontext_t ctx;
    char *stack_memory;
#endif
    //------------------ stack_capacity: bytes actually allocated for the reused stack/fiber
    size_t stack_capacity = 0;

    LThread();
    ~LThread();
};

//------------------ VM state
struct TableSlab {
    TableSlab *next;
};

//------------------ CallSite: immutable source location + name/method flags for one call site
struct CallSite {
    const char *file;
    int line;
    bool is_method;
    bool name_short;
    //------------------ is_tail: the call is its enclosing function's return value, so nothing runs after it returns
    bool is_tail = false;
};

inline const CallSite *default_call_site() {
    static constexpr CallSite site = { "", 0, false, false };
    return &site;
}


struct LState {
    //------------------ call-hot block: these fields share one cache line, so a generated call touches one line
    LCFunction *current_func = nullptr;
    const CallSite *current_site = nullptr;
    std::jmp_buf *fast_jmp_buf = nullptr;
    LValue fast_err_obj;
    int fast_unwind_block = 0;
    int call_chain_depth = 0;
    char *stack_low = nullptr;
    LTable *string_metatable;
    LTable *_G;
    //------------------ package_table: the table the package library created, which require() reads through an upvalue
    LTable *package_table = nullptr;
    LHeader *allocated_objects;
    //------------------ old_objects: old-generation chain; minors never walk it, majors reunite and re-partition
    LHeader *old_objects = nullptr;
    std::vector<LTable *> free_tables;
    //------------------ free_tables_big: tables retaining a heap array park here, off the size-unknown free list
    std::vector<LTable *> free_tables_big;
    //------------------ free_tables_compact: 96-byte array-only tables, kept apart from the full-size list
    std::vector<LTable *> free_tables_compact;
    //------------------ free_exts: detached table side buffers, reset lazily when a table first needs one
    LTableExt *free_exts = nullptr;
    LCFunction *free_functions;
    LThread *free_threads = nullptr;
    //------------------ close_err: a __close raised while an error unwinds replaces the pending error
    LValue close_err;
    bool has_close_err = false;
    size_t free_fiber_threads = 0;
    LTable *metatabled_tables = nullptr;
    //------------------ metatabled_ud: userdata registering here get their metatable and __gc closure protected
    LUserdata *metatabled_ud = nullptr;
    //------------------ finalizing_ud: userdata whose __gc is running, kept allocated across the sweep
    std::vector<LUserdata *> finalizing_ud;
    //------------------ live_userdata: allocated userdata addresses, for an O(1) liveness check without walking the GC chain
    std::unordered_set<const LHeader *> live_userdata;

    //------------------ LTable slab arena: bump-allocated object slabs (freed whole at close)

    static constexpr size_t SLAB_TABLE_COUNT = 4096;
    char *slab_current = nullptr;
    char *slab_end = nullptr;
    TableSlab *slab_blocks = nullptr;
    //------------------ slab_table_target: tables per slab for the next slab, doubled up to SLAB_TABLE_COUNT
    size_t slab_table_target = 64;
    //------------------ compact slab: a second bump arena for 96-byte array-only tables
    char *compact_slab_current = nullptr;
    char *compact_slab_end = nullptr;
    TableSlab *compact_slab_blocks = nullptr;
    //------------------ compact_slab_table_target: same growth rule for the compact (array-only) slab arena
    size_t compact_slab_table_target = 64;
    LTable *slab_alloc_table(bool compact = false);
    void slab_release();

    LThread *main_thread = nullptr;
    LThread *running_thread = nullptr;

    //---------- top_root: head of the running thread's RootRange chain (one frame per generated function)
    RootRange *top_root = nullptr;
    //------------------ capi_roots: C API stack frames registered by the bridge, marked through the node callback
    CapiRootNode *capi_roots = nullptr;

    //------------------ pcall_site: stable descriptor for errors raised directly under pcall (file, no line)
    CallSite pcall_site = { "", 0, false, false };
    //------------------ frame_heaps: heap arrays of live FrameBase objects, freed by pcall after a longjmp
    std::vector<LValue **> frame_heaps;

    //---------- luaapi: backing ApiBundle for the Lua 5.5 C API (src/runtime/luaapi.cpp)
    void *luaapi = nullptr;

    //---------- luaapi_cleanup: teardown hook installed by the optional clx_capi bridge archive
    void (*luaapi_cleanup)(LState *) = nullptr;
    //---------- luaapi_thread_reset: recycle hook installed by the optional clx_capi bridge archive
    void (*luaapi_thread_reset)(LState *, void *) = nullptr;

    size_t object_count;
    //------------------ stack_overflow_site: a fast body returns a sentinel, so the overflow is raised at the wrapper
    const CallSite *stack_overflow_site = nullptr;
    //------------------ live nesting of coroutine resumes (each one is a real C stack frame)
    size_t resume_depth = 0;
    //------------------ non-zero while a runtime C function calls back into Lua without a continuation
    size_t c_yield_blocked = 0;
    size_t gc_bytes_threshold;
    //------------------ gc_string_threshold: live interned string bytes that force a major collection
    size_t gc_string_threshold = 32 * 1024 * 1024;
    size_t allocated_bytes = 0;

    size_t get_memory_usage() const { return allocated_bytes; }

    //------------------ account_delta: track side-buffer growth/shrink so GC pacing sees real bytes, not just headers
    CLX_INLINE void account_delta(size_t before, size_t after) {
        if (after > before)
            allocated_bytes += after - before;
        else if (before > after) {
            size_t d = before - after;
            allocated_bytes = (d > allocated_bytes) ? 0 : allocated_bytes - d;
        }
    }

    LValue str_index;
    LValue str_newindex;
    LValue str_gc;
    LValue str_mode;
    LValue str_call;
    LValue str_close;
    LValue str_pairs;
    LValue str_tostring;
    LValue str_len;
    LValue str_eq;
    LValue str_lt;
    LValue str_le;
    LValue str_concat;
    LValue str_add;
    LValue str_sub;
    LValue str_mul;
    LValue str_div;
    LValue str_mod;
    LValue str_idiv;
    LValue str_pow;
    LValue str_unm;
    LValue str_band;
    LValue str_bor;
    LValue str_bxor;
    LValue str_shl;
    LValue str_shr;
    LValue str_bnot;
    LValue str_metatable;
    LValue str_name;
    LValue str_ipairs;
    LValue str_next;
    LValue str_ipairs_iter;
    //------------------ cached result strings for type() and tostring() of basic values
    LValue type_names[10];
    LValue str_true;
    LValue str_false;
    //------------------ type_metatables: metatables set through debug.setmetatable, marked as roots by the collector
    LTable *type_metatables[10] = { nullptr };
    //------------------ debug.getregistry table: a plain table, rooted by the collector
    LTable *registry = nullptr;

    StringPool string_pool;

    CLX_INLINE LValue intern_lvalue(const char *str, size_t len) {
        if (len <= 6)
            return LValue::istr(str, len);
        return LValue(intern_string(str, len));
    }

    CLX_INLINE LValue intern_lvalue(const std::string &s) { return intern_lvalue(s.data(), s.size()); }

    //------------------ finish_intern: stamp a pooled string for the collector, charge new strings and optionally pace
    CLX_INLINE const char *finish_intern(const char *res, size_t len, bool pace) {
        uint32_t flags = clx_string_flags(res);
        bool fresh = false;
        if (flags & CLX_STRING_FLAG_CHARGED) {
            if (gc_phase == GCPhase::Idle) {
                if (clx_string_mark(res) != 0)
                    clx_string_set_mark(res, 0);
            } else {
                clx_string_set_mark(res, static_cast<uint32_t>(gc_epoch));
            }
        } else if (clx_string_mark(res) & CLX_STRING_MARK_STATIC) {
            return res;
        } else {
            clx_string_set_flags(res, flags | CLX_STRING_FLAG_CHARGED);
            string_pool.live_bytes += len + 32;
            allocated_bytes += len + 32;
            fresh = true;
            if (gc_phase != GCPhase::Idle)
                clx_string_set_mark(res, static_cast<uint32_t>(gc_epoch));
        }
        if (fresh && pace)
            gc_maybe_collect();
        return res;
    }

    CLX_INLINE const char *intern_string(const char *str, size_t len) {
        uint64_t h = len <= 8 ? swar_hash_8(str, len) : wyhash_str(str, len);
        if (len <= StringPool::SHORT_STRING_MAX)
            return finish_intern(string_pool.intern_short(str, len, h), len, true);
        return finish_intern(string_pool.intern(str, len, h), len, true);
    }

    //------------------ intern_string_pooled: intern without pacing, for builders that allocate in bulk
    CLX_INLINE const char *intern_string_pooled(const char *str, size_t len) {
        uint64_t h = len <= 8 ? swar_hash_8(str, len) : wyhash_str(str, len);
        if (len <= StringPool::SHORT_STRING_MAX)
            return finish_intern(string_pool.intern_short(str, len, h), len, false);
        return finish_intern(string_pool.intern(str, len, h), len, false);
    }

    CLX_INLINE const char *intern_string_preallocated(char *prealloc, uint64_t h, size_t len) {
        return finish_intern(string_pool.intern_preallocated(prealloc, h, len), len, true);
    }

    CLX_INLINE const char *intern_string(const std::string &s) { return intern_string(s.data(), s.size()); }

    CLX_INLINE const char *intern_string(const char *str) { return intern_string(str, clx_strlen(str)); }

    LState();
    ~LState();

    //------------------ GCStack: raw pointer stack for GC worklists.

    struct GCStack {
        LHeader **data = nullptr;
        size_t top = 0;
        size_t cap = 0;

        CLX_INLINE_HOT void push(LHeader *h) {
            if (top >= cap)
                gc_stack_grow(this);
            data[top++] = h;
        }

        CLX_INLINE_HOT LHeader *back() const { return data[top - 1]; }

        CLX_INLINE_HOT void pop_back() { --top; }

        CLX_INLINE_HOT bool empty() const { return top == 0; }

        CLX_INLINE_HOT void clear() { top = 0; }

        CLX_INLINE_HOT size_t size() const { return top; }

        void reserve(size_t n);
        void free();
    };

    static void gc_stack_grow(GCStack *s);

    LValue create_table(size_t asize = 0, size_t hsize = 0);
    LValue create_closure(CFunctionType func, LTable *env = nullptr, std::vector<LUpValue> gc_cells = { });
    //------------------ create_closure_lua: mark the body safe for the caller-root-free call path
    LValue create_closure_lua(
        CFunctionType func, LTable *env = nullptr, std::vector<LUpValue> gc_cells = { }, bool fast_unwind_safe = false);
    //------------------ create_native_closure: a C closure whose state needs no shared_ptr box or Lua cells
    LValue create_native_closure(void *state, CFunctionType::InvokeFn invoke, void (*state_free)(void *));
    LValue create_closure_lua(CFunctionType func, LTable *env, bool fast_unwind_safe) {
        return create_closure_lua(std::move(func), env, std::vector<LUpValue>(), fast_unwind_safe);
    }

    GCStack gc_worklist;
    std::vector<LValue> permanent_roots;
    GCStack gc_recent;
    //------------------ gc_no_string_grace: an explicit full collection keeps fresh strings only when reachable
    bool gc_no_string_grace = false;

    void root_value(const LValue &v) {
        if (v.is_gc_obj() || v.type == ValueType::String)
            permanent_roots.push_back(v);
    }

    void unroot_value(const LValue &v) {
        if (v.type == ValueType::String) {
            for (size_t i = permanent_roots.size(); i-- > 0;) {
                if (permanent_roots[i].type == ValueType::String
                    && permanent_roots[i].val.payload.u64 == v.val.payload.u64) {
                    permanent_roots.erase(permanent_roots.begin() + i);
                    return;
                }
            }
            return;
        }
        if (!v.is_gc_obj())
            return;
        for (size_t i = permanent_roots.size(); i-- > 0;) {
            if (permanent_roots[i].is_gc_obj() && permanent_roots[i].as_pointer() == v.as_pointer()) {
                permanent_roots.erase(permanent_roots.begin() + i);
                return;
            }
        }
    }

    enum class GCPhase : uint8_t { Idle, Marking, Sweeping };
    enum class GCMode : uint8_t { Incremental, Generational };
    GCPhase gc_phase = GCPhase::Idle;
    uint8_t gc_epoch = 1;
    bool gc_minor_active = false;
    //------------------ gc_buffers_ready: the GC work stacks were pre-sized at the first collection
    bool gc_buffers_ready = false;
    GCMode gc_mode = GCMode::Generational;
    LHeader *gc_sweep_cursor = nullptr;
    //------------------ gc_mark_remarked: the atomic root rescan already ran for the cycle in flight
    bool gc_mark_remarked = false;
    //------------------ gc_mark_bytes: allocation mark at the last mark step, so a step is paced by the bytes allocated since
    size_t gc_mark_bytes = 0;
    size_t gc_major_bytes_before = 0;
    std::vector<LTable *> gc_weak_tables;
    LHeader *gc_prev = nullptr;
    LHeader *gc_finalizable = nullptr;
    LHeader *gc_finalizable_ud = nullptr;
    //------------------ gc_finalizer_marks: number of live objects marked for a __gc finalizer
    uint32_t gc_finalizer_marks = 0;
    bool gc_draining = false;
    static constexpr size_t GC_STEP_BUDGET = 512;
    bool gc_running = true;
    int gc_pause = 200;
    int gc_stepmul = 200;
    int gc_stepsize = 13;
    int gc_minormul = 20;
    int gc_majorminor = 0;
    int gc_minormajor = 0;

    //------------------ Generational GC state

    //------------------ gc_minor_threshold: adaptive trigger, about one heap-full; it must start at the MIN, not the MAX
    size_t gc_minor_threshold = kMinorThresholdMin;
    bool gc_minor_threshold_env = false;
    static constexpr size_t kMinorThresholdMin = 256 * 1024;
    static constexpr size_t kMinorThresholdMax = 8 * 1024 * 1024;
    size_t gc_major_threshold = 32 * 1024 * 1024;
    size_t gc_old_bytes = 0;
    size_t gc_bytes_at_minor = 0;
    bool gc_major_pending = false;
    std::vector<LHeader *> gc_remembered;
    GCStack gc_pinned;
    std::vector<LUpValue> gc_remembered_cells;
    std::unordered_set<const LUpCell *> gc_remembered_cell_set;

    //------------------ Per-function arenas: their tables live outside allocated_objects; each mark phase clears their marks.

    FuncArena *active_arenas = nullptr;

    //------------------ GC instrumentation (generational.md step 1)
    size_t gc_stats_collects = 0;
    size_t gc_stats_minors = 0;
    size_t gc_stats_minor_freed = 0;
    size_t gc_stats_major_freed = 0;
    size_t gc_stats_remembered_high = 0;

    CLX_INLINE size_t gc_heap_object_size(const LHeader *h) const {
        switch (h->type) {
        case static_cast<uint8_t>(Table):
            return table_alloc_bytes(static_cast<const LTable *>(h));
        case static_cast<uint8_t>(Function):
            return sizeof(LCFunction);
        case static_cast<uint8_t>(Thread): {
            const LThread *th = static_cast<const LThread *>(h);
            return sizeof(LThread) + th->stack_bytes;
        }
        case static_cast<uint8_t>(UserData): {
            const LUserdata *ud = static_cast<const LUserdata *>(h);
            return sizeof(LUserdata) + ud->size;
        }
        default:
            return 0;
        }
    }

    //------------------ gc_advance_epoch — open a new collection generation (0 and 128 are never live epochs)
    CLX_INLINE void gc_advance_epoch() {
        if (gc_epoch < GC_MARK_EPOCH_MASK) {
            gc_epoch = static_cast<uint8_t>(gc_epoch + 1);
            return;
        }
        gc_clear_stale_marks();
        gc_epoch = 1;
    }
    //------------------ gc_clear_stale_marks — clear marks before an epoch counter wrap can reuse a stale value
    void gc_clear_stale_marks();

    //------------------ gc_protect_mark — mark value for objects kept alive only for a pending finalizer
    CLX_INLINE uint8_t gc_protect_mark() const { return static_cast<uint8_t>(gc_epoch | GC_MARK_PROTECT); }

    //------------------ gc_birth_mark — an object born during a mark is live: stamp it and let the trace visit it
    CLX_INLINE_HOT void gc_birth_mark(LHeader *h) {
        if (gc_phase != GCPhase::Marking)
            return;
        h->marked = gc_epoch;
        gc_worklist.push(h);
    }

    CLX_INLINE void gc_update_old_bytes(LHeader *h, uint8_t from, uint8_t to) {
        if (h->flags & LFLAG_VM_PROXY)
            return;
        size_t sz = gc_heap_object_size(h);
        if (sz == 0)
            return;
        if (to == AGE_OLD && from != AGE_OLD)
            gc_old_bytes += sz;
        else if (from == AGE_OLD && to != AGE_OLD)
            gc_old_bytes -= (sz <= gc_old_bytes ? sz : gc_old_bytes);
    }

    //------------------ ensure_gc_buffers: grow the GC work stacks at the first collection, not at state creation
    void ensure_gc_buffers() {
        if (gc_buffers_ready)
            return;
        gc_buffers_ready = true;
        gc_worklist.reserve(1 << 18);
        gc_recent.reserve(1 << 18);
        gc_remembered.reserve(1 << 16);
        gc_pinned.reserve(1 << 16);
    }

    //------------------ Allocation-site GC trigger (shared by the allocator paths)
    CLX_INLINE_HOT void gc_maybe_collect() {
        if (!gc_running)
            return;
        //------------------ a __gc draining at the end of gc_minor() must not start another collection
        if (gc_minor_active)
            return;
        if (gc_phase != GCPhase::Idle) {
            gc_step();
            return;
        }
        if (gc_mode == GCMode::Generational) {
            if (allocated_bytes - gc_bytes_at_minor >= gc_minor_threshold)
                gc_minor();
            if (gc_mode == GCMode::Generational
                && ((gc_old_bytes >= gc_major_threshold && allocated_bytes >= gc_bytes_threshold)
                    || string_pool.live_bytes >= gc_string_threshold))
                gc_step();
        } else if (allocated_bytes >= gc_bytes_threshold || string_pool.live_bytes >= gc_string_threshold) {
            gc_step();
        }
    }

    //------------------ Generational write barrier helpers
    void gc_remember(LHeader *owner);
    void gc_remember_cell(const LUpValue &cell);

    void gc_minor();
    void collect_garbage();
    void collect_garbage_full();
    void gc_collect_mark();
    void gc_sweep_strings();
    bool gc_mark_run(size_t budget);
    bool gc_step(int64_t size = -1);
    void invoke_gc_finalizer(LUserdata *ud, const char *tag);
    void invoke_gc_finalizer(LTable *t, const char *tag);
    void run_exit_finalizers();
    bool is_allocated_userdata(const LHeader *h) const;

    //------------------ overflow_heap: MultiValue overflow blocks are never moved, so a live pointer stays valid
    LValue *overflow_heap = nullptr;
    void *overflow_blocks = nullptr;
    size_t overflow_heap_cap = 0;
    size_t overflow_heap_used = 0;

    CLX_INLINE_HOT LValue *alloc_overflow(size_t n) {
        if (overflow_heap_used + n > overflow_heap_cap) {
            size_t new_cap = overflow_heap_cap ? overflow_heap_cap * 2 : 64;
            while (new_cap < n)
                new_cap *= 2;
            char *raw = static_cast<char *>(std::malloc(sizeof(void *) + new_cap * sizeof(LValue)));
            *reinterpret_cast<void **>(raw) = overflow_blocks;
            overflow_blocks = raw;
            overflow_heap = reinterpret_cast<LValue *>(raw + sizeof(void *));
            overflow_heap_cap = new_cap;
            overflow_heap_used = 0;
        }
        LValue *result = overflow_heap + overflow_heap_used;
        overflow_heap_used += n;
        return result;
    }

    void register_module(const std::string &name, LValue (*func)(LState *));
    void register_loaded_module(const std::string &name, const LValue &module);
    //------------------ io_file_metatable: the shared FILE* metatable that identifies real file userdata
    LTable *io_file_metatable = nullptr;
    //------------------ _layout_reserve: holds sizeof(LState) at its pre-refactor footprint; resizing shifts hot layouts
    char _layout_reserve[248] = { };
};

//------------------ CapiRootNode: one C API stack block on a doubly linked list, unlinked in O(1) from anywhere
struct CapiRootNode {
    CapiRootNode *prev = nullptr;
    CapiRootNode *next = nullptr;
    LState *owner = nullptr;
    //------------------ ctx: the block this node belongs to (the ApiFrame that owns it)
    void *ctx = nullptr;
    //------------------ mark: hand every live slot of the block to the collector
    void (*mark)(CapiRootNode *self, LState *L, LState::GCStack &wl) = nullptr;

    CLX_INLINE_HOT explicit CapiRootNode(LState *L)
        : owner(L) { }

    CLX_INLINE_HOT ~CapiRootNode() { unlink(); }

    CLX_INLINE_HOT void link() {
        if (!owner || prev || owner->capi_roots == this)
            return;
        next = owner->capi_roots;
        if (next)
            next->prev = this;
        owner->capi_roots = this;
    }

    CLX_INLINE_HOT void unlink() {
        if (!owner)
            return;
        if (prev)
            prev->next = next;
        else if (owner->capi_roots == this)
            owner->capi_roots = next;
        if (next)
            next->prev = prev;
        prev = nullptr;
        next = nullptr;
    }

    CapiRootNode(const CapiRootNode &) = delete;
    CapiRootNode &operator=(const CapiRootNode &) = delete;
};

//------------------ gc_mark_external_value: mark one value rooted outside the frame chains (a C API stack slot)
void gc_mark_external_value(LState *L, const LValue &v, LState::GCStack &wl);

//------------------ RootRange: one GC-root frame, linked by the constructor and unlinked by the destructor
struct RootRange {
    RootRange *prev;
    LState *owner;
    LValue *base;
    size_t n;
    LValue **ind;
    size_t ind_n;

    CLX_INLINE_HOT RootRange(LState *L, LValue *b, size_t count, LValue **iv = nullptr, size_t iv_count = 0)
        : prev(L->top_root)
        , owner(L)
        , base(b)
        , n(count)
        , ind(iv)
        , ind_n(iv_count) {
        L->top_root = this;
    }

    CLX_INLINE_HOT ~RootRange() {
        if (owner->top_root == this)
            owner->top_root = prev;
    }

    RootRange(const RootRange &) = delete;
    RootRange &operator=(const RootRange &) = delete;
};

//------------------ FrameBase: watermark logic shared by every Frame; blocks save and restore the slot count
struct FrameBase : RootRange {
    LValue **_heap = nullptr;
    size_t _cap = 0;

    CLX_INLINE_HOT explicit FrameBase(LState *L)
        : RootRange(L, nullptr, 0, nullptr, 0) { }

    CLX_INLINE_HOT ~FrameBase() {
        if (_heap) {
            unregister_heap();
            delete[] _heap;
        }
    }

    CLX_INLINE_COLD void unregister_heap() {
        if (!_heap || !owner)
            return;
        std::vector<LValue **> &heaps = owner->frame_heaps;
        for (size_t i = heaps.size(); i-- > 0;) {
            if (heaps[i] == _heap) {
                heaps[i] = heaps.back();
                heaps.pop_back();
                return;
            }
        }
    }

    CLX_INLINE_COLD void grow() {
        size_t ncap = _cap ? _cap * 2 : 64;
        LValue **nh = new LValue *[ncap];
        for (size_t i = 0; i < ind_n; ++i)
            nh[i] = ind[i];
        if (_heap) {
            unregister_heap();
            delete[] _heap;
        }
        _heap = nh;
        ind = nh;
        _cap = ncap;
        if (owner)
            owner->frame_heaps.push_back(nh);
    }

    //------------------ push lives on the base so fast lambdas can root their locals in the caller's frame
    CLX_INLINE_HOT void push(const LValue &v) {
        if (ind_n >= _cap) [[unlikely]]
            grow();
        ind[ind_n++] = const_cast<LValue *>(&v);
    }

    CLX_INLINE_HOT size_t mark() const { return ind_n; }

    CLX_INLINE_HOT void restore(size_t m) { ind_n = m; }

    CLX_INLINE_HOT void pop() { --ind_n; }

    CLX_INLINE_HOT void compact(size_t base, size_t mid) {
        if (ind_n > mid) {
            size_t tail = ind_n - mid;
            for (size_t i = 0; i < tail; ++i)
                ind[base + i] = ind[mid + i];
            ind_n = base + tail;
        } else {
            ind_n = base;
        }
    }
};

//------------------ Frame<N>: the root frame emitted at the top of every function; slots alias LValues by address
template<size_t N> struct Frame : FrameBase {
    LValue *_inline_buf[N];

    CLX_INLINE_HOT explicit Frame(LState *L)
        : FrameBase(L) {
        ind = _inline_buf;
        _cap = N;
    }

    Frame(const Frame &) = delete;
    Frame &operator=(const Frame &) = delete;
};

//------------------ CallAdopt: first result of a call plus the Int64 subtype and shadow a numeric target needs
struct CallAdopt {
    LValue value;
    bool is_int;
    int64_t i64;
};

//------------------ adopt_call_result: roots every result at the caller's watermark and returns the first slot
template<typename FrameT> CLX_INLINE_HOT CallAdopt adopt_call_result(FrameT &fr, const MultiValue &mv) {
    for (size_t i = 0; i < mv.count; ++i)
        fr.push(mv[i]);
    CallAdopt r;
    r.is_int = mv.count > 0 && mv[0].type == ValueType::Int64;
    r.value = (mv.count > 0) ? mv[0] : LValue();
    r.i64 = r.is_int ? mv[0].val.payload.i64 : 0;
    return r;
}

//------------------ FrameGuard — RAII watermark save/restore for one block scope (unwind-safe by construction)
struct FrameGuard {
    FrameBase *f;
    size_t m;

    CLX_INLINE_HOT explicit FrameGuard(FrameBase &fr)
        : f(&fr)
        , m(fr.mark()) { }

    CLX_INLINE_HOT ~FrameGuard() { f->restore(m); }

    FrameGuard(const FrameGuard &) = delete;
    FrameGuard &operator=(const FrameGuard &) = delete;
};

//------------------ gc_walk_roots — mark every root in one thread's frame chain
template<typename F> static void gc_walk_roots(RootRange *head, F &&mark) {
    for (RootRange *r = head; r; r = r->prev) {
        //------------------ a frame whose destructor was skipped (longjmp) or whose storage was dropped is garbage
        if (r->n > (size_t(1) << 24) || r->ind_n > (size_t(1) << 24))
            continue;
        //------------------ a dropped frame can keep a null base: skipping it is right, there is no slot to mark
        if (r->base)
            for (size_t i = 0; i < r->n; ++i)
                mark(r->base[i]);
        if (r->ind)
            for (size_t i = 0; i < r->ind_n; ++i)
                if (r->ind[i])
                    mark(*r->ind[i]);
    }
}

//------------------ throw_stack_overflow: raises stock's "stack overflow" error
[[noreturn]] void throw_stack_overflow(LState *L);

//------------------ raise_stack_overflow: raises the error a fast body deferred when it reached stack_low
[[noreturn]] void raise_stack_overflow(LState *L);

//------------------ stack_probe: current stack pointer, read without an addressable local so no frame is forced
CLX_INLINE_HOT char *stack_probe() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    return reinterpret_cast<char *>(_AddressOfReturnAddress());
#elif defined(__x86_64__) || defined(__i386__)
    char *probe;
    __asm__ volatile("mov %%rsp, %0" : "=r"(probe));
    return probe;
#elif defined(__aarch64__)
    char *probe;
    __asm__ volatile("mov %0, sp" : "=r"(probe));
    return probe;
#else
    char probe_local;
    return &probe_local;
#endif
}

//------------------ windows_stack_low: bottom of the running stack region plus a reserve for the deepest frame
#if defined(_WIN32)
CLX_INLINE_HOT char *windows_stack_low(size_t reserve = 64 * 1024) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(stack_probe(), &mbi, sizeof(mbi)) == 0 || !mbi.AllocationBase)
        return nullptr;
    return static_cast<char *>(mbi.AllocationBase) + reserve;
}
#endif

//------------------ stack_check: raises "stack overflow" before the C stack is exhausted
CLX_INLINE_HOT void stack_check(LState *L) {
    if (L->stack_low && stack_probe() < L->stack_low)
        throw_stack_overflow(L);
}

//------------------ FastUnwindBlock: stops a longjmp from skipping a live stack object in the guarded call
struct FastUnwindBlock {
    LState *L;

    CLX_INLINE_HOT explicit FastUnwindBlock(LState *state)
        : L(state) {
        if (L->fast_jmp_buf)
            ++L->fast_unwind_block;
    }

    CLX_INLINE_HOT ~FastUnwindBlock() {
        if (L->fast_jmp_buf)
            --L->fast_unwind_block;
    }

    FastUnwindBlock(const FastUnwindBlock &) = delete;
    FastUnwindBlock &operator=(const FastUnwindBlock &) = delete;
};

//------------------ call_function_rooted/call_direct_rooted: alias func + args into a RootRange around the call
CLX_INLINE_HOT MultiValue call_function_rooted(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs) {
    stack_check(L);
    FastUnwindBlock _fub(L);
    return call_function(L, func, args, count, cs);
}

//------------------ call_lua: generated call sites. A generated Lua body roots its arguments in its own frame and the running closure is a GC root, so the hot path skips RootRange and one frame.
CLX_INLINE_HOT MultiValue call_lua(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs) {
    if (func.type == ValueType::Function) {
        LCFunction *f = static_cast<LCFunction *>(func.as_pointer());
        if (f->lua_body) {
            stack_check(L);
            L->current_site = cs;
            LCFunction *saved = L->current_func;
            int saved_depth = L->call_chain_depth;
            L->current_func = f;
            L->call_chain_depth = 0;
            MultiValue ret;
            if (L->fast_jmp_buf && !f->fast_unwind_safe) {
                FastUnwindBlock _fub(L);
                ret = f->invoke(f->box, L, args, count);
            } else {
                ret = f->invoke(f->box, L, args, count);
            }
            L->call_chain_depth = saved_depth;
            L->current_func = saved;
            return ret;
        }
        if (f->direct) {
            stack_check(L);
            L->current_site = cs;
            LCFunction *saved = L->current_func;
            int saved_depth = L->call_chain_depth;
            L->current_func = f;
            L->call_chain_depth = 0;
            MultiValue ret = f->direct(L, args, count);
            L->call_chain_depth = saved_depth;
            L->current_func = saved;
            return ret;
        }
    }
    if (func.type == ValueType::Nil && L->fast_jmp_buf && L->fast_unwind_block == 0
        && L->type_metatables[0] == nullptr)
        raise_call_error(L, func, cs);
    return call_function(L, func, args, count, cs);
}

//------------------ call_lua_one: a generated call site that needs one result. A Lua body still returns a MultiValue, so this path saves the caller's result buffer, its move and its count test.
CLX_INLINE_HOT LValue call_lua_one(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs) {
    if (func.type == ValueType::Function) {
        LCFunction *f = static_cast<LCFunction *>(func.as_pointer());
        if (f->lua_body) {
            stack_check(L);
            L->current_site = cs;
            LCFunction *saved = L->current_func;
            int saved_depth = L->call_chain_depth;
            L->current_func = f;
            L->call_chain_depth = 0;
            LValue one;
            if (L->fast_jmp_buf && !f->fast_unwind_safe) {
                FastUnwindBlock _fub(L);
                if (f->invoke_one) {
                    one = f->invoke_one(f->box, L, args, count);
                } else {
                    MultiValue ret = f->invoke(f->box, L, args, count);
                    one = ret.count > 0 ? ret[0] : LValue();
                }
            } else if (f->invoke_one) {
                one = f->invoke_one(f->box, L, args, count);
            } else {
                MultiValue ret = f->invoke(f->box, L, args, count);
                one = ret.count > 0 ? ret[0] : LValue();
            }
            L->call_chain_depth = saved_depth;
            L->current_func = saved;
            return one;
        }
        if (f->direct) {
            stack_check(L);
            L->current_site = cs;
            LCFunction *saved = L->current_func;
            int saved_depth = L->call_chain_depth;
            L->current_func = f;
            L->call_chain_depth = 0;
            MultiValue ret = f->direct(L, args, count);
            L->call_chain_depth = saved_depth;
            L->current_func = saved;
            return ret.count > 0 ? ret[0] : LValue();
        }
    }
    if (func.type == ValueType::Nil && L->fast_jmp_buf && L->fast_unwind_block == 0
        && L->type_metatables[0] == nullptr)
        raise_call_error(L, func, cs);
    MultiValue ret = call_function(L, func, args, count, cs);
    return ret.count > 0 ? ret[0] : LValue();
}

CLX_INLINE_HOT MultiValue call_direct_rooted(
    LState *L, const LValue &func, const LValue *args, size_t count, const CallSite *cs) {
    stack_check(L);
    return call_direct(L, func, args, count, cs);
}

//------------------ call_cfunc_rooted_impl: shared body for the direct C function pointer overloads
template<typename CFunc>
CLX_INLINE_HOT MultiValue call_cfunc_rooted_impl(
    LState *L, CFunc f, const LValue *args, size_t count, const CallSite *cs) {
    stack_check(L);
    RootRange rr(L, const_cast<LValue *>(args), args ? count : 0);
    if (cs && cs->line > 0)
        L->current_site = cs;
    return f(L, args, count);
}

CLX_INLINE_HOT MultiValue call_cfunc_rooted(
    LState *L, CFunctionType f, const LValue *args, size_t count, const CallSite *cs) {
    FastUnwindBlock _fub(L);
    return call_cfunc_rooted_impl(L, f, args, count, cs);
}

//------------------ Raw pointer overload: skips CFunctionType construction on hot builtin calls
CLX_INLINE_HOT MultiValue call_cfunc_rooted(
    LState *L, RawCFunction f, const LValue *args, size_t count, const CallSite *cs) {
    return call_cfunc_rooted_impl(L, f, args, count, cs);
}

//------------------ Roots args[] across the direct-call fast path; else collections inside the callee miss survivor-aged args.
CLX_INLINE_HOT MultiValue call_cfunc_direct(
    LState *L, const CFunctionType &f, const LValue *args, size_t count, const CallSite *cs = default_call_site()) {
    stack_check(L);
    FastUnwindBlock _fub(L);
    RootRange rr(L, const_cast<LValue *>(args), args ? count : 0);
    if (cs && cs->line > 0)
        L->current_site = cs;
    return f(L, args, count);
}

//------------------ unboxed overload: invokes a concrete callable with no type erasure, visible to the compiler
template<typename F>
CLX_INLINE_HOT MultiValue call_cfunc_direct(
    LState *L, const F &f, const LValue *args, size_t count, const CallSite *cs = default_call_site()) {
    stack_check(L);
    FastUnwindBlock _fub(L);
    RootRange rr(L, const_cast<LValue *>(args), args ? count : 0);
    if (cs && cs->line > 0)
        L->current_site = cs;
    return f(L, args, count);
}

//------------------ meta_mark_finalizable: a __gc metatable marks the object when installed, as luaC_checkfinalizer does
CLX_INLINE void meta_mark_finalizable(LState *L, LHeader *h, LTable *mt) {
    if (mt && mt->gettable(L->str_gc).type != ValueType::Nil && !(h->flags & LFLAG_GC_MARKED)) {
        h->flags |= LFLAG_GC_MARKED;
        ++L->gc_finalizer_marks;
    }
}

//------------------ Metatabled-tables list (protect-pass fast path)
CLX_INLINE void meta_list_add(LState *L, LTable *t) {
    LTable *mt = tbl_metatable(t);
    if (!mt)
        return;
    LValue gc = mt->gettable(L->str_gc);
    if (gc.type != ValueType::Nil) {
        if (!(t->flags & LFLAG_GC_MARKED)) {
            t->flags |= LFLAG_GC_MARKED;
            ++L->gc_finalizer_marks;
        }
    }
    else if (mt->gettable(L->str_mode).type == ValueType::Nil)
        return;
    if (t->flags & LFLAG_META_LIST)
        return;
    LTableExt *ex = tbl_ensure_ext(t);
    ex->meta_prev = nullptr;
    ex->meta_next = L->metatabled_tables;
    if (ex->meta_next)
        ex->meta_next->ext->meta_prev = t;
    L->metatabled_tables = t;
    t->flags |= LFLAG_META_LIST;
}

//------------------ meta_list_remove: unlink in O(1) with the doubly linked list; a per-free walk was O(N)
CLX_INLINE void meta_list_remove(LState *L, LTable *t) {
    if (!(t->flags & LFLAG_META_LIST))
        return;
    if (t->ext) {
        LTable *prev = t->ext->meta_prev;
        LTable *next = t->ext->meta_next;
        if (prev)
            prev->ext->meta_next = next;
        else
            L->metatabled_tables = next;
        if (next)
            next->ext->meta_prev = prev;
        t->ext->meta_next = nullptr;
        t->ext->meta_prev = nullptr;
    }
    t->flags &= ~LFLAG_META_LIST;
}

//------------------ Metatabled-userdata list (dead-__gc protection fast path)
CLX_INLINE void meta_ud_list_add(LState *L, LUserdata *ud) {
    meta_mark_finalizable(L, ud, ud->metatable);
    if (ud->flags & LFLAG_META_UD)
        return;
    ud->meta_next = L->metatabled_ud;
    L->metatabled_ud = ud;
    ud->flags |= LFLAG_META_UD;
}

CLX_INLINE void meta_ud_list_remove(LState *L, LUserdata *ud) {
    if (!(ud->flags & LFLAG_META_UD))
        return;
    LUserdata **pp = &L->metatabled_ud;
    while (*pp && *pp != ud)
        pp = &(*pp)->meta_next;
    if (*pp == ud)
        *pp = ud->meta_next;
    ud->meta_next = nullptr;
    ud->flags &= ~LFLAG_META_UD;
}

inline std::string file_line_prefix(LState *L) {
    const CallSite *cs = L->current_site;
    if (cs && cs->file && cs->file[0] != '\0' && cs->line > 0)
        return std::string(cs->file) + ":" + std::to_string(cs->line) + ": ";
    return "";
}

//------------------ stock_type_name: luaL_typename mapping (Int64 and Double are both "number")
inline const char *stock_type_name(const LValue &v) {
    if (v.type == ValueType::Int64 || v.type == ValueType::Double)
        return "number";
    return VALUE_TYPE_NAMES[static_cast<size_t>(v.type)];
}

//------------------ err_func_name: stock luaL_argerror's short name, else the pushglobalfuncname fallback
inline const char *err_func_name(LState *L, const char *fname) {
    if (L->current_site && (L->current_site->is_method || L->current_site->name_short)) {
        const char *dot = std::strrchr(fname, '.');
        if (dot)
            return dot + 1;
    }
    return fname;
}

//------------------ bad_arg_msg: stock luaL_argerror's message, incl. method index shift and bad-self form
inline std::string bad_arg_msg(LState *L, int idx, const char *fname, const std::string &expected_got) {
    const char *nm = err_func_name(L, fname);
    int eidx = idx;
    if (L->current_site && L->current_site->is_method) {
        if (idx == 1)
            return file_line_prefix(L) + "calling '" + nm + "' on bad self (" + expected_got + ")";
        eidx = idx - 1;
    }
    return file_line_prefix(L) + "bad argument #" + std::to_string(eidx) + " to '" + nm + "' (" + expected_got + ")";
}

inline void MultiValue::overflow_init(const clx::LValue *arr, size_t c) {
    if (!alloc_L)
        throw std::runtime_error(
            "clx: MultiValue overflow requires an LState; pass L when returning more than 4 values");
    overflow = alloc_L->alloc_overflow(c - INLINE_CAP);
    for (size_t i = INLINE_CAP; i < c; ++i)
        overflow[i - INLINE_CAP] = arr[i];
}

CLX_INLINE_COLD clx::LValue *MultiValue::push_grow() {
    if (!alloc_L)
        throw std::runtime_error(
            "clx: MultiValue overflow requires an LState; pass L when returning more than 4 values");
    size_t have = count - INLINE_CAP;
    std::vector<clx::LValue> tmp;
    tmp.reserve(have);
    for (size_t i = 0; i < have; ++i)
        tmp.push_back(overflow[i]);
    LValue *nb = alloc_L->alloc_overflow(have + 1);
    for (size_t i = 0; i < have; ++i)
        nb[i] = tmp[i];
    overflow = nb;
    return nb + (count++ - INLINE_CAP);
}

//------------------ String builder (part list)
class StringBuilder {
    static constexpr size_t INLINE_CAP = 8;
    static constexpr size_t ARENA_BLOCK = 4096;

    const char *parts_[INLINE_CAP];
    uint32_t lens_[INLINE_CAP];
    const char **parts;
    uint32_t *lens;
    size_t count;
    size_t cap;
    size_t total_len;

    //------------------ OwnedBlock: arena chunk with its capacity (clear() rewinds to blocks[0], so sizes stay known)
    struct OwnedBlock {
        std::unique_ptr<char[]> mem;
        size_t cap = 0;
    };

    std::vector<OwnedBlock> arena_blocks;
    char *arena_cur = nullptr;
    char *arena_end = nullptr;
    //------------------ ARENA_FIRST: small first block so number/short-string appends never cost a 4KB chunk
    static constexpr size_t ARENA_FIRST = 256;

    void grow() {
        size_t new_cap = cap * 2;
        auto *np = new const char *[new_cap];
        auto *nl = new uint32_t[new_cap];
        for (size_t i = 0; i < count; ++i) {
            np[i] = parts[i];
            nl[i] = lens[i];
        }
        if (parts != parts_) {
            delete[] parts;
            delete[] lens;
        }
        parts = np;
        lens = nl;
        cap = new_cap;
    }

    char *arena_alloc(size_t n) {
        if (static_cast<size_t>(arena_end - arena_cur) < n) {
            size_t blk;
            if (arena_blocks.empty())
                blk = n > ARENA_FIRST ? n : ARENA_FIRST;
            else
                blk = n > ARENA_BLOCK ? n : ARENA_BLOCK;
            OwnedBlock ob;
            ob.mem = std::make_unique<char[]>(blk);
            ob.cap = blk;
            arena_cur = ob.mem.get();
            arena_end = arena_cur + blk;
            arena_blocks.push_back(std::move(ob));
        }
        char *p = arena_cur;
        arena_cur += n;
        return p;
    }

public:
    StringBuilder()
        : parts(parts_)
        , lens(lens_)
        , count(0)
        , cap(INLINE_CAP)
        , total_len(0) { }

    ~StringBuilder() {
        if (parts != parts_) {
            delete[] parts;
            delete[] lens;
        }
    }

    StringBuilder(const StringBuilder &o)
        : parts(parts_)
        , lens(lens_)
        , count(0)
        , cap(INLINE_CAP)
        , total_len(0) {
        for (size_t i = 0; i < o.count; ++i)
            append_owned(o.parts[i], o.lens[i]);
    }

    StringBuilder &operator=(const StringBuilder &o) {
        if (this != &o) {
            if (parts != parts_) {
                delete[] parts;
                delete[] lens;
            }
            parts = parts_;
            lens = lens_;
            count = 0;
            cap = INLINE_CAP;
            total_len = 0;
            arena_blocks.clear();
            arena_cur = nullptr;
            arena_end = nullptr;
            for (size_t i = 0; i < o.count; ++i)
                append_owned(o.parts[i], o.lens[i]);
        }
        return *this;
    }

    StringBuilder(StringBuilder &&o) noexcept
        : parts(o.parts == o.parts_ ? parts_ : o.parts)
        , lens(o.lens == o.lens_ ? lens_ : o.lens)
        , count(o.count)
        , cap(o.cap)
        , total_len(o.total_len)
        , arena_blocks(std::move(o.arena_blocks))
        , arena_cur(o.arena_cur)
        , arena_end(o.arena_end) {
        if (o.parts == o.parts_) {
            for (size_t i = 0; i < count; ++i) {
                parts_[i] = o.parts_[i];
                lens_[i] = o.lens_[i];
            }
        }
        o.parts = o.parts_;
        o.lens = o.lens_;
        o.count = 0;
        o.cap = INLINE_CAP;
        o.total_len = 0;
        o.arena_cur = nullptr;
        o.arena_end = nullptr;
    }

    StringBuilder &operator=(StringBuilder &&o) noexcept {
        if (parts != parts_) {
            delete[] parts;
            delete[] lens;
        }
        parts = o.parts == o.parts_ ? parts_ : o.parts;
        lens = o.lens == o.lens_ ? lens_ : o.lens;
        count = o.count;
        cap = o.cap;
        total_len = o.total_len;
        arena_blocks = std::move(o.arena_blocks);
        arena_cur = o.arena_cur;
        arena_end = o.arena_end;
        if (o.parts == o.parts_) {
            for (size_t i = 0; i < count; ++i) {
                parts_[i] = o.parts_[i];
                lens_[i] = o.lens_[i];
            }
        }
        o.parts = o.parts_;
        o.lens = o.lens_;
        o.count = 0;
        o.cap = INLINE_CAP;
        o.total_len = 0;
        o.arena_cur = nullptr;
        o.arena_end = nullptr;
        return *this;
    }

    CLX_INLINE_HOT void clear() {
        count = 0;
        total_len = 0;
        if (!arena_blocks.empty()) {
            arena_cur = arena_blocks[0].mem.get();
            arena_end = arena_cur + arena_blocks[0].cap;
        } else {
            arena_cur = nullptr;
            arena_end = nullptr;
        }
    }

    void reserve(size_t n) {
        if (n <= cap)
            return;
        auto *np = new const char *[n];
        auto *nl = new uint32_t[n];
        for (size_t i = 0; i < count; ++i) {
            np[i] = parts[i];
            nl[i] = lens[i];
        }
        if (parts != parts_) {
            delete[] parts;
            delete[] lens;
        }
        parts = np;
        lens = nl;
        cap = n;
    }

    CLX_INLINE StringBuilder &append(const char *s, uint32_t len) {
        if (count >= cap)
            grow();
        parts[count] = s;
        lens[count] = len;
        count++;
        total_len += len;
        return *this;
    }

    CLX_INLINE StringBuilder &append_owned(const char *s, uint32_t len) {
        char *p = arena_alloc(len);
        clx_memcpy(p, s, len);
        return append(p, len);
    }

    CLX_INLINE StringBuilder &append(StringBuilder &other) {
        for (size_t i = 0; i < other.count; ++i)
            append_owned(other.parts[i], other.lens[i]);
        return *this;
    }

    CLX_INLINE StringBuilder &append(LState *L, const LValue &v) {
        (void)L;
        if (v.type == ValueType::String) {
            uint32_t sl = v.string_len();
            if (sl == 0)
                return append("", 0);
            return append_owned(v.as_string(), sl);
        }
        if (v.type == ValueType::Int64) {
            char buf[32];
            size_t n = static_cast<size_t>(
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v.val.payload.i64)));
            return append_owned(buf, static_cast<uint32_t>(n));
        }
        if (v.type == ValueType::Double) {
            char buf[32];
            size_t n = static_cast<size_t>(std::snprintf(buf, sizeof(buf), "%.14g", v.val.payload.f64));
            return append_owned(buf, static_cast<uint32_t>(n));
        }
        if (v.type == ValueType::Nil)
            return append("nil", 3);
        if (v.type == ValueType::Boolean)
            return append(v.as_bool() ? "true" : "false", v.as_bool() ? 4 : 5);
        return append("(unknown)", 9);
    }

    const char *to_string(LState *L) const {
        if (count == 0)
            return L->intern_string("", 0);
        if (total_len <= 256) {
            char tmp[256];
            char *p = tmp;
            for (size_t i = 0; i < count; ++i) {
                clx_memcpy(p, parts[i], lens[i]);
                p += lens[i];
            }
            return L->intern_string(tmp, total_len);
        }
        char *mem = new char[total_len + 1];
        char *p = mem;
        for (size_t i = 0; i < count; ++i) {
            clx_memcpy(p, parts[i], lens[i]);
            p += lens[i];
        }
        *p = '\0';
        const char *res = L->intern_string(mem, total_len);
        delete[] mem;
        return res;
    }

    CLX_INLINE_HOT size_t size() const { return total_len; }

    CLX_INLINE_HOT bool empty() const { return count == 0; }

    CLX_INLINE LValue to_lvalue(LState *L) const {
        if (count == 0)
            return LValue::istr("", 0);
        if (total_len <= 6) {
            char buf[8];
            char *p = buf;
            for (size_t i = 0; i < count; ++i) {
                clx_memcpy(p, parts[i], lens[i]);
                p += lens[i];
            }
            return LValue::istr(buf, static_cast<uint32_t>(total_len));
        }
        return LValue(to_string(L));
    }
};

//------------------ clx_unwinding_error: error object of the exception in flight, handed to __close on unwind
extern thread_local const clx::LValue *clx_unwinding_error;

//------------------ Runtime error exception
class LRuntimeException : public std::exception {
public:
    clx::LValue error_obj;
    mutable std::string cached_msg;
    const clx::LValue *prev_unwinding;

    LRuntimeException(clx::LValue err);
    virtual ~LRuntimeException() noexcept;
    virtual const char *what() const noexcept override;
};

//------------------ CoroutineClose: unwinds a self-closing coroutine; not an LRuntimeException, so pcall cannot catch it
struct CoroutineClose { };

//------------------ Interns an error message raised without an LState
const char *intern_error_message(const char *msg, size_t len);

//------------------ Throws an LRuntimeException
[[noreturn]] CLX_INLINE_COLD void throw_runtime_error(const char *msg) {
    throw LRuntimeException(LValue(intern_error_message(msg, clx_strlen(msg))));
}

[[noreturn]] CLX_INLINE_COLD void throw_runtime_error(const std::string &msg) {
    throw LRuntimeException(LValue(intern_error_message(msg.data(), msg.size())));
}

//------------------ throw_index_error: raises "attempt to index a nil value" (or the type name), with file:line
[[noreturn]] CLX_INLINE_COLD void throw_index_error(LState *L, const LValue &obj) {
    std::string msg = file_line_prefix(L) + "attempt to index a " + stock_type_name(obj) + " value";
    throw LRuntimeException(LValue(intern_error_message(msg.data(), msg.size())));
}

//------------------ pure_array_bounds_error: an index outside a promoted array can only be a nil read or a non-array key
[[noreturn]] CLX_INLINE_COLD void pure_array_bounds_error(LState *L) {
    std::string msg = file_line_prefix(L) + "array index out of range";
    throw LRuntimeException(LValue(intern_error_message(msg.data(), msg.size())));
}

//------------------ pure_array_index: 1-based index into a promoted numeric array, checked against the vector size
CLX_INLINE_HOT size_t pure_array_index(LState *L, double key, size_t size) {
    size_t i = static_cast<size_t>(key);
    if (static_cast<double>(i) != key || i < 1 || i > size) [[unlikely]]
        pure_array_bounds_error(L);
    return i - 1;
}

//------------------ pure_array_index_i: exact integer key into a promoted numeric array
CLX_INLINE_HOT size_t pure_array_index_i(LState *L, int64_t key, size_t size) {
    if ((static_cast<uint64_t>(key) - 1) >= size) [[unlikely]]
        pure_array_bounds_error(L);
    return static_cast<size_t>(key - 1);
}

//------------------ pure_array_write_index: a write may grow the array, so only the lower bound is checked
CLX_INLINE_HOT size_t pure_array_write_index(LState *L, double key) {
    size_t i = static_cast<size_t>(key);
    if (static_cast<double>(i) != key || i < 1) [[unlikely]]
        pure_array_bounds_error(L);
    return i - 1;
}

//------------------ pure_array_write_index_i: exact integer write key for a promoted numeric array
CLX_INLINE_HOT size_t pure_array_write_index_i(LState *L, int64_t key) {
    if (key < 1) [[unlikely]]
        pure_array_bounds_error(L);
    return static_cast<size_t>(key - 1);
}

//------------------ CLX_ARENA_DEFAULT_FIELDS: least capacity a per-function arena table gets
static constexpr size_t CLX_ARENA_DEFAULT_FIELDS = 8;

//------------------ Per-function bump arena for short-lived tables.
struct FuncArenaBlock {
    FuncArenaBlock *next;
    size_t cap;
};

struct FuncArena {
    FuncArenaBlock *blocks = nullptr;
    char *ptr = nullptr;
    char *end = nullptr;
    size_t block_size = 0;
    LState *owner = nullptr;
    FuncArena *next_active = nullptr;
    LTable *tables = nullptr;

    FuncArena() = default;
    FuncArena(const FuncArena &) = delete;
    FuncArena &operator=(const FuncArena &) = delete;
    ~FuncArena();
};

//------------------ Unlink an arena from the state's active-arena registry.
CLX_INLINE void arena_unregister(FuncArena *a) {
    LState *L = a->owner;
    if (!L)
        return;
    FuncArena **pp = &L->active_arenas;
    while (*pp && *pp != a)
        pp = &(*pp)->next_active;
    if (*pp == a)
        *pp = a->next_active;
    a->owner = nullptr;
    a->next_active = nullptr;
    a->tables = nullptr;
}

CLX_INLINE_HOT void arena_init(FuncArena *a, size_t size) {
    if (size < 64)
        size = 64;
    arena_unregister(a);
    a->blocks = nullptr;
    a->ptr = nullptr;
    a->end = nullptr;
    a->block_size = size;
}

CLX_INLINE_HOT void *arena_alloc(FuncArena *a, size_t bytes, size_t align = 8) {
    uintptr_t aligned = (reinterpret_cast<uintptr_t>(a->ptr) + align - 1) & ~(align - 1);
    if (aligned + bytes > reinterpret_cast<uintptr_t>(a->end)) {
        size_t need = bytes + align;
        size_t bcap = need > a->block_size ? need : a->block_size;
        FuncArenaBlock *b = static_cast<FuncArenaBlock *>(std::malloc(sizeof(FuncArenaBlock) + bcap));
        b->next = a->blocks;
        a->blocks = b;
        char *data = reinterpret_cast<char *>(b + 1);
        a->ptr = data;
        a->end = data + bcap;
        aligned = (reinterpret_cast<uintptr_t>(data) + align - 1) & ~(align - 1);
    }
    a->ptr = reinterpret_cast<char *>(aligned + bytes);
    return reinterpret_cast<char *>(aligned);
}

CLX_INLINE_HOT void arena_reset(FuncArena *a) {
    arena_unregister(a);
    FuncArenaBlock *b = a->blocks;
    while (b) {
        FuncArenaBlock *n = b->next;
        std::free(b);
        b = n;
    }
    a->blocks = nullptr;
    a->ptr = nullptr;
    a->end = nullptr;
}

//------------------ Runs on unwind too, so a Lua error unregisters the arena (no dangling entry).
CLX_INLINE FuncArena::~FuncArena() {
    arena_reset(this);
}

CLX_INLINE_HOT LValue arena_create_table(LState *L, FuncArena *a, size_t asize, size_t hsize) {
    if (asize < CLX_ARENA_DEFAULT_FIELDS)
        asize = CLX_ARENA_DEFAULT_FIELDS;
    if (hsize < CLX_ARENA_DEFAULT_FIELDS)
        hsize = CLX_ARENA_DEFAULT_FIELDS;
    size_t header_sz = ((sizeof(LTable) + 7) & ~static_cast<size_t>(7));
    size_t array_sz = asize > 0 ? ((sizeof(TValue) * asize + 7) & ~static_cast<size_t>(7)) : 0;
    size_t types_sz = asize > 0 ? ((sizeof(ValueType) * asize + 7) & ~static_cast<size_t>(7)) : 0;
    size_t hash_sz = hsize > 0 ? ((sizeof(HashEntry) * hsize + 7) & ~static_cast<size_t>(7)) : 0;
    size_t total = header_sz + array_sz + types_sz + hash_sz;
    char *mem = static_cast<char *>(arena_alloc(a, total));
    LTable *t = new (mem) LTable();
    t->flags |= LFLAG_ARENA;
    //------------------ Per-arena table list (via LHeader::next) + registry for mark-phase clearing.
    t->next = a->tables;
    a->tables = t;
    if (!a->owner) {
        a->owner = L;
        a->next_active = L->active_arenas;
        L->active_arenas = a;
    }
    if (asize > 0) {
        t->array = reinterpret_cast<TValue *>(mem + header_sz);
        t->array_types = reinterpret_cast<ValueType *>(mem + header_sz + array_sz);
        t->array_cap = asize;
        for (size_t i = 0; i < asize; ++i) {
            t->array[i] = TValue();
            t->array_types[i] = Nil;
        }
    }
    if (hsize > 0) {
        LTableExt *ex = new (arena_alloc(a, sizeof(LTableExt))) LTableExt();
        t->ext = ex;
        ex->entries = reinterpret_cast<HashEntry *>(mem + header_sz + array_sz + types_sz);
        ex->hash_size = hsize;
        for (size_t i = 0; i < hsize; ++i) {
            ex->entries[i].key.payload.u64 = HASH_EMPTY;
            ex->entries[i].ktype = Nil;
            ex->entries[i].val = TValue();
            ex->entries[i].vtype = Nil;
        }
    }
    return LValue(Table, t);
}

//------------------ close_metamethod: the __close a value carries through its own or its type's metatable
CLX_INLINE_HOT LValue close_metamethod(LState *L, const LValue &v) {
    LTable *mt = nullptr;
    if (v.type == Table)
        mt = tbl_metatable(static_cast<LTable *>(v.as_pointer()));
    else if (v.type == UserData)
        mt = static_cast<LUserdata *>(v.as_pointer())->metatable;
    else if (v.type == String)
        mt = L->string_metatable;
    else
        mt = L->type_metatables[type_meta_index(v.type)];
    return mt ? mt->gettable(L->str_close) : LValue();
}

//------------------ Close guard (for <close> vars)
struct CloseGuard {
    LState *L;
    uint64_t val_u64;
    ValueType vtype;

    //------------------ stock rejects a non-closable value at the declaration itself; the common nil generic-for closing value stores only its type and skips the payload copy
    CLX_INLINE_HOT CloseGuard(LState *state, const LValue &v, const char *name)
        : L(state)
        , vtype(v.type) {
        if (v.type == Nil || (v.type == Boolean && !v.as_bool()))
            return;
        if (v.type == Table || v.type == UserData)
            val_u64 = v.val.payload.u64;
        if (close_metamethod(state, v).type != Nil)
            return;
        std::string msg = file_line_prefix(state);
        msg += "variable '";
        msg += name;
        msg += "' got a non-closable value";
        throw_runtime_error(msg);
    }

    //---------- noexcept(false): a __close that closes its own coroutine must let CoroutineClose escape
    ~CloseGuard() noexcept(false) {
        if (vtype != ValueType::Table && vtype != ValueType::UserData)
            return;
        close_guard_slow();
    }
    void close_guard_slow() noexcept(false);
};

//------------------ native iterator pointers: identified by the generic-for loop fast path
RawCFunction native_next_fn();
RawCFunction native_ipairs_iter_fn();
MultiValue native_lua_next_impl(LState *L, const LValue *args, size_t count);
MultiValue native_ipairs_iter_impl(LState *L, const LValue *args, size_t count);

//------------------ Reads a variable from environment table (direct LValue)
CLX_INLINE_HOT LValue get_env_var(LState *L, const LValue &env, const char *name) {
    LTable *t = static_cast<LTable *>(env.val.payload.ptr);
    LValue key = LValue(L->intern_string(name));
    return t->gettable(key);
}

//------------------ Writes a variable to environment table (direct LValue)
CLX_INLINE_HOT void set_env_var(LState *L, const LValue &env, const char *name, const LValue &val) {
    LTable *t = static_cast<LTable *>(env.val.payload.ptr);
    LValue key = LValue(L->intern_string(name));
    t->settable(key, val);
}

//------------------ get_env_var_key: env access with a codegen-pooled key and optional per-site cache
LValue table_get(LState *L, const LValue &obj, const LValue &key, LTableFieldSite *site = nullptr);

CLX_INLINE_HOT LValue get_env_var_key(LState *L, const LValue &env, const LValue &key, LTableFieldSite *site = nullptr) {
    //------------------ a local `_ENV` may hold a non-table, which reports the stock indexing error
    if (env.type != ValueType::Table) [[unlikely]]
        throw_index_error(L, env);
    LTable *t = static_cast<LTable *>(env.val.payload.ptr);
    //------------------ a metatabled _ENV resolves through the metamethod like any other table access
    if (t->metatable)
        return t->get_value(L, key);
    if (site)
        return table_get(L, env, key, site);
    return t->gettable(key);
}

CLX_INLINE_HOT void set_env_var_key(LState *L, const LValue &env, const LValue &key, const LValue &val) {
    if (env.type != ValueType::Table) [[unlikely]]
        throw_index_error(L, env);
    LTable *t = static_cast<LTable *>(env.val.payload.ptr);
    if (t->metatable) {
        t->set_value(L, key, val);
        return;
    }
    t->settable(key, val);
}

//------------------ set_env_value: writes `_ENV` through a const_cast, since the emitted lambdas capture it by copy
CLX_INLINE void set_env_value(LState *L, const LValue &env, const LValue &val) {
    const_cast<LValue &>(env) = val;
    //------------------ a table _ENV also becomes the running chunk's environment, which keeps it alive
    if (val.type == ValueType::Table && L->current_func)
        L->current_func->env = static_cast<LTable *>(val.as_pointer());
}

//------------------ Int64 fast-path arithmetic. These mirror clx::add/sub/mul/mod using Lua 5.5 semantics.
CLX_INLINE_HOT int64_t int_add(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
}

CLX_INLINE_HOT int64_t int_sub(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
}

CLX_INLINE_HOT int64_t int_mul(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b));
}

//------------------ Bitwise operators over exact int64 (stock luaV_band/bor/bxor; result is always integer)
CLX_INLINE_HOT int64_t int_band(int64_t a, int64_t b) {
    return a & b;
}

CLX_INLINE_HOT int64_t int_bor(int64_t a, int64_t b) {
    return a | b;
}

CLX_INLINE_HOT int64_t int_bxor(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
}

//------------------ int_neg: unary minus over exact int64 (wraps, like Lua: -mininteger == mininteger).
CLX_INLINE_HOT int64_t int_neg(int64_t a) {
    return static_cast<int64_t>(0 - static_cast<uint64_t>(a));
}

//------------------ Lua floor modulo (%): result takes the sign of the divisor. b == 0 errors like stock luaV_mod.
CLX_INLINE_HOT int64_t int_floor_mod(LState *L, int64_t a, int64_t b) {
    if (b == 0)
        throw_runtime_error(file_line_prefix(L) + "attempt to perform 'n%0'");
    if (b == -1)
        return 0;
    int64_t r = a % b;
    if (r && (r < 0) != (b < 0))
        r += b;
    return r;
}

//------------------ int_floor_div: integer floor division, errors on b == 0 and wraps on mininteger // -1
CLX_INLINE_HOT int64_t int_floor_div(LState *L, int64_t a, int64_t b) {
    if (b == 0)
        throw_runtime_error(file_line_prefix(L) + "attempt to divide by zero");
    if (b == -1)
        return (a == INT64_MIN) ? INT64_MIN : -a;
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        q -= 1;
    return q;
}

//------------------ shiftl_int: stock luaV_shiftl — unsigned shifts, out-of-range counts give 0
CLX_INLINE_HOT int64_t shiftl_int(int64_t x, int64_t y) {
    if (y < 0) {
        if (y <= -64)
            return 0;
        return static_cast<int64_t>(static_cast<uint64_t>(x) >> static_cast<unsigned>(-y));
    }
    if (y >= 64)
        return 0;
    return static_cast<int64_t>(static_cast<uint64_t>(x) << static_cast<unsigned>(y));
}

CLX_INLINE_HOT int64_t shr_int(int64_t x, int64_t y) {
    return shiftl_int(x, static_cast<int64_t>(0 - static_cast<uint64_t>(y)));
}

//------------------ fmod_floor: stock luai_nummod — fmod first, since a - floor(a/b)*b loses the remainder past 2^53
CLX_INLINE_HOT double fmod_floor(double a, double b) {
    if (a >= -9007199254740992.0 && a <= 9007199254740992.0 && b >= -9007199254740992.0
        && b <= 9007199254740992.0) {
        int64_t ai = static_cast<int64_t>(a);
        int64_t bi = static_cast<int64_t>(b);
        if (static_cast<double>(ai) == a && static_cast<double>(bi) == b && bi != 0) {
            int64_t r = ai % bi;
            if (r != 0 && ((r < 0) != (bi < 0)))
                r += bi;
            return static_cast<double>(r);
        }
    }
    double m = std::fmod(a, b);
    if ((m > 0) ? (b < 0) : (m < 0 && b > 0))
        m += b;
    return m;
}

//------------------ floor_div: a function so MSVC does not reject a constant division by zero (1 // 0.0 yields inf)
CLX_INLINE_HOT double floor_div(double a, double b) { return std::floor(a / b); }

//------------------ LValue-returning int arithmetic: Lua integer semantics — wrap on overflow, stay Int64
CLX_INLINE_HOT LValue int_add_lv(int64_t a, int64_t b) {
    return LValue(static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b)));
}

CLX_INLINE_HOT LValue int_sub_lv(int64_t a, int64_t b) {
    return LValue(static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b)));
}

CLX_INLINE_HOT LValue int_mul_lv(int64_t a, int64_t b) {
    return LValue(static_cast<int64_t>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b)));
}

//------------------ box_int_flag: box a native local/param for calls/returns/concat
CLX_INLINE_HOT LValue box_int_flag(double d, int64_t shadow, bool is_int) {
    return is_int ? LValue(shadow) : LValue(d);
}

//------------------ num_box: box a raw double as an LValue, restoring the Int64 subtype if possible
CLX_INLINE_HOT LValue num_box(double v, bool is_int) {
    if (!is_int)
        return LValue(v);
    return (v >= -9223372036854775808.0 && v < 9223372036854775808.0
               && v == static_cast<double>(static_cast<int64_t>(v)))
        ? LValue(static_cast<int64_t>(v))
        : LValue(v);
}

//------------------ clx_format_num: number-to-string driven by the runtime int flag
CLX_INLINE_HOT int clx_format_num(char *buf, size_t cap, double v, bool is_int) {
    if (is_int && v > -9223372036854775808.0 && v < 9223372036854775808.0
        && v == static_cast<double>(static_cast<int64_t>(v)))
        return std::snprintf(buf, cap, "%lld", static_cast<long long>(static_cast<int64_t>(v)));
    return clx_format_double(buf, cap, v);
}

//------------------ to_integer_coerced: stock l_str2int — Int64 passes, strings parse decimal/hex, doubles never coerce
CLX_INLINE bool to_integer_coerced(const LValue &v, int64_t &out) {
    if (v.type == ValueType::Int64) {
        out = v.val.payload.i64;
        return true;
    }
    if (v.type != ValueType::String)
        return false;
    const char *s = v.as_string();
    while (std::isspace(static_cast<unsigned char>(*s)))
        s++;
    bool neg = false;
    if (*s == '-') {
        neg = true;
        s++;
    } else if (*s == '+')
        s++;
    uint64_t a = 0;
    bool empty = true;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        for (; std::isxdigit(static_cast<unsigned char>(*s)); s++) {
            char c = static_cast<char>(*s | 0x20);
            int d = (c >= '0' && c <= '9') ? c - '0' : c - 'a' + 10;
            a = a * 16 + static_cast<uint64_t>(d);
            empty = false;
        }
    } else {
        const uint64_t max_by10 = static_cast<uint64_t>(INT64_MAX) / 10;
        const int max_lastd = static_cast<int>(INT64_MAX % 10);
        for (; std::isdigit(static_cast<unsigned char>(*s)); s++) {
            int d = *s - '0';
            if (a >= max_by10 && (a > max_by10 || d > max_lastd + (neg ? 1 : 0)))
                return false;
            a = a * 10 + static_cast<uint64_t>(d);
            empty = false;
        }
    }
    while (std::isspace(static_cast<unsigned char>(*s)))
        s++;
    if (empty || *s != '\0')
        return false;
    out = neg ? static_cast<int64_t>(0ull - a) : static_cast<int64_t>(a);
    return true;
}

//------------------ Addition with metamethod fallback
CLX_INLINE_HOT LValue add(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64) {
        if (b.type == ValueType::Int64) [[likely]]
            return int_add_lv(a.val.payload.i64, b.val.payload.i64);
        if (b.type == ValueType::Double)
            return LValue(static_cast<double>(a.val.payload.i64) + b.val.payload.f64);
    } else if (a.type == ValueType::Double) {
        if (b.type == ValueType::Double)
            return LValue(a.val.payload.f64 + b.val.payload.f64);
        if (b.type == ValueType::Int64)
            return LValue(a.val.payload.f64 + static_cast<double>(b.val.payload.i64));
    }
    int64_t li, ri;
    if (to_integer_coerced(a, li) && to_integer_coerced(b, ri))
        return int_add_lv(li, ri);
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(l + r);
    return call_bin_metamethod(L, a, b, L->str_add, "__add");
}

CLX_INLINE_HOT LValue sub(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64) {
        if (b.type == ValueType::Int64) [[likely]]
            return int_sub_lv(a.val.payload.i64, b.val.payload.i64);
        if (b.type == ValueType::Double)
            return LValue(static_cast<double>(a.val.payload.i64) - b.val.payload.f64);
    } else if (a.type == ValueType::Double) {
        if (b.type == ValueType::Double)
            return LValue(a.val.payload.f64 - b.val.payload.f64);
        if (b.type == ValueType::Int64)
            return LValue(a.val.payload.f64 - static_cast<double>(b.val.payload.i64));
    }
    int64_t li, ri;
    if (to_integer_coerced(a, li) && to_integer_coerced(b, ri))
        return int_sub_lv(li, ri);
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(l - r);
    return call_bin_metamethod(L, a, b, L->str_sub, "__sub");
}

CLX_INLINE_HOT LValue mul(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64) {
        if (b.type == ValueType::Int64) [[likely]]
            return int_mul_lv(a.val.payload.i64, b.val.payload.i64);
        if (b.type == ValueType::Double)
            return LValue(static_cast<double>(a.val.payload.i64) * b.val.payload.f64);
    } else if (a.type == ValueType::Double) {
        if (b.type == ValueType::Double)
            return LValue(a.val.payload.f64 * b.val.payload.f64);
        if (b.type == ValueType::Int64)
            return LValue(a.val.payload.f64 * static_cast<double>(b.val.payload.i64));
    }
    int64_t li, ri;
    if (to_integer_coerced(a, li) && to_integer_coerced(b, ri))
        return int_mul_lv(li, ri);
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(l * r);
    return call_bin_metamethod(L, a, b, L->str_mul, "__mul");
}

//------------------ add_exact/sub_exact/mul_exact: exact Lua int arithmetic
template <typename FA, typename FB>
CLX_INLINE_HOT LValue add_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, FA fa, FB fb) {
    if (lf && rf)
        return int_add_lv(sa, sb);
    LValue a = fa();
    LValue b = fb();
    return add(L, a, b);
}

template <typename FA, typename FB>
CLX_INLINE_HOT LValue sub_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, FA fa, FB fb) {
    if (lf && rf)
        return int_sub_lv(sa, sb);
    LValue a = fa();
    LValue b = fb();
    return sub(L, a, b);
}

template <typename FA, typename FB>
CLX_INLINE_HOT LValue mul_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, FA fa, FB fb) {
    if (lf && rf)
        return int_mul_lv(sa, sb);
    LValue a = fa();
    LValue b = fb();
    return mul(L, a, b);
}

CLX_INLINE_HOT LValue div(LState *L, const LValue &a, const LValue &b) {
    if ((a.type == ValueType::Double || a.type == ValueType::Int64)
        && (b.type == ValueType::Double || b.type == ValueType::Int64)) [[likely]] {
        double l = (a.type == ValueType::Int64) ? static_cast<double>(a.val.payload.i64) : a.val.payload.f64;
        double r = (b.type == ValueType::Int64) ? static_cast<double>(b.val.payload.i64) : b.val.payload.f64;
        return LValue(l / r);
    }
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(l / r);
    return call_bin_metamethod(L, a, b, L->str_div, "__div");
}

//------------------ coerce_number: checked conversion to double for native entries; never silences a type error
CLX_INLINE_HOT double coerce_number(LState *L, const LValue &v) {
    if (v.type == ValueType::Double) [[likely]]
        return v.val.payload.f64;
    if (v.type == ValueType::Int64) [[likely]]
        return static_cast<double>(v.val.payload.i64);
    double out;
    if (v.to_number(out))
        return out;
    size_t idx = (v.type == ValueType::Int64) ? static_cast<size_t>(ValueType::Double) : static_cast<size_t>(v.type);
    throw LRuntimeException(LValue(L->intern_string(
        file_line_prefix(L) + "attempt to perform arithmetic on a " + VALUE_TYPE_NAMES[idx] + " value")));
}

//------------------ Float to integer conversion (integral + in int64 range)
CLX_INLINE bool flt_to_integer(double d, int64_t &out) {
    if (std::floor(d) == d && d >= -9.223372036854775808e18 && d < 9.223372036854775808e18) {
        out = static_cast<int64_t>(d);
        return true;
    }
    return false;
}

//------------------ Equality of an int64 and a double: exact, like luaV_equalobj (no float rounding)
CLX_INLINE bool int_eq_float(int64_t i, double f) {
    if (i >= -9007199254740992LL && i <= 9007199254740992LL && f >= -9007199254740992.0 && f <= 9007199254740992.0)
        [[likely]]
        return static_cast<double>(i) == f;
    int64_t fi;
    return flt_to_integer(f, fi) && fi == i;
}

//------------------ Exact int/float ordering (stock LTintfloat/LEintfloat/... family)
CLX_INLINE bool int_fits_float(int64_t i) {
    return i >= -9007199254740992LL && i <= 9007199254740992LL;
}

CLX_INLINE bool int_lt_float(int64_t i, double f) {
    if (int_fits_float(i)) [[likely]]
        return static_cast<double>(i) < f;
    if (std::isnan(f))
        return false;
    double c = std::ceil(f);
    if (c >= -9.223372036854775808e18 && c < 9.223372036854775808e18)
        return i < static_cast<int64_t>(c);
    return f > 0;
}

CLX_INLINE bool int_le_float(int64_t i, double f) {
    if (int_fits_float(i)) [[likely]]
        return static_cast<double>(i) <= f;
    if (std::isnan(f))
        return false;
    double fl = std::floor(f);
    if (fl >= -9.223372036854775808e18 && fl < 9.223372036854775808e18)
        return i <= static_cast<int64_t>(fl);
    return f > 0;
}

CLX_INLINE bool float_lt_int(double f, int64_t i) {
    if (int_fits_float(i)) [[likely]]
        return f < static_cast<double>(i);
    if (std::isnan(f))
        return false;
    double fl = std::floor(f);
    if (fl >= -9.223372036854775808e18 && fl < 9.223372036854775808e18)
        return static_cast<int64_t>(fl) < i;
    return f < 0;
}

CLX_INLINE bool float_le_int(double f, int64_t i) {
    if (int_fits_float(i)) [[likely]]
        return f <= static_cast<double>(i);
    if (std::isnan(f))
        return false;
    double c = std::ceil(f);
    if (c >= -9.223372036854775808e18 && c < 9.223372036854775808e18)
        return static_cast<int64_t>(c) <= i;
    return f < 0;
}

//------------------ Equality with metamethod fallback
CLX_INLINE_HOT LValue eq(LState *L, const LValue &a, const LValue &b) {
    if (a.type != ValueType::Double && a.type == b.type && a.val.payload.u64 == b.val.payload.u64)
        return LValue(true);
    if (a.type == ValueType::Int64 && b.type == ValueType::Double)
        return LValue(int_eq_float(a.val.payload.i64, b.val.payload.f64));
    if (a.type == ValueType::Double && b.type == ValueType::Int64)
        return LValue(int_eq_float(b.val.payload.i64, a.val.payload.f64));
    if (a.type == b.type) {
        if (a.type == ValueType::Int64)
            return LValue(a.val.payload.i64 == b.val.payload.i64);
        if (a.type == ValueType::Double)
            return LValue(a.val.payload.f64 == b.val.payload.f64);
        if (a.type == ValueType::String) {
            uint32_t al = a.string_len(), bl = b.string_len();
            return LValue(al == bl && clx_memcmp(a.as_string(), b.as_string(), al) == 0);
        }
        if (a.type == ValueType::Boolean)
            return LValue(a.val.payload.u64 == b.val.payload.u64);
        if (a.type == ValueType::Nil)
            return LValue(true);
        if (a.type == ValueType::Table || a.type == ValueType::UserData) {
            LTable *mt = (a.type == ValueType::Table) ? tbl_metatable(static_cast<LTable *>(a.as_pointer()))
                                                      : static_cast<LUserdata *>(a.as_pointer())->metatable;
            LTable *mt_b = (b.type == ValueType::Table) ? tbl_metatable(static_cast<LTable *>(b.as_pointer()))
                                                        : static_cast<LUserdata *>(b.as_pointer())->metatable;
            //------------------ stock tries the first operand's __eq and falls back to the second's
            LValue mm;
            if (mt)
                mm = mt->gettable(L->str_eq);
            if (mm.type == ValueType::Nil && mt_b)
                mm = mt_b->gettable(L->str_eq);
            if (mm.type != ValueType::Nil)
                return LValue(call_bin_metamethod(L, a, b, L->str_eq, "__eq").as_bool());
        }
        return LValue(a.val.payload.ptr == b.val.payload.ptr);
    }
    return LValue(false);
}

//------------------ Integer equality without boxing the result
CLX_INLINE_HOT bool eq_integer(const LValue &a, int64_t b) {
    if (a.type == ValueType::Int64) [[likely]]
        return a.val.payload.i64 == b;
    return a.type == ValueType::Double && int_eq_float(b, a.val.payload.f64);
}

//------------------ Integer fast equality: compares without boxing a constant operand
CLX_INLINE_HOT LValue eq(LState *L, const LValue &a, const Integer &b) {
    if (a.type == ValueType::Int64) [[likely]]
        return LValue(a.val.payload.i64 == b.v);
    return eq(L, a, LValue(b.v));
}

CLX_INLINE_HOT LValue eq(LState *L, const Integer &a, const LValue &b) {
    if (b.type == ValueType::Int64) [[likely]]
        return LValue(a.v == b.val.payload.i64);
    return eq(L, LValue(a.v), b);
}

CLX_INLINE_HOT LValue eq(LState *L, const Integer &a, const Integer &b) {
    return LValue(a.v == b.v);
}

//------------------ Full-parse a numeric string (Lua tonumber/toint semantics: l_str2d).
CLX_INLINE bool parse_num_string(const char *s, double &out) {
    const char *pmode = std::strpbrk(s, ".xXnN");
    char mode = pmode ? static_cast<char>(std::tolower(static_cast<unsigned char>(*pmode))) : 0;
    if (mode == 'n')
        return false;
    if (mode == 'x') {
        const char *p = s;
        while (std::isspace(static_cast<unsigned char>(*p)))
            p++;
        if (*p == '+' || *p == '-')
            p++;
        if (!(p[0] == '0' && (p[1] == 'x' || p[1] == 'X')))
            return false;
    }
    auto ok_tail = [](const char *e) {
        while (std::isspace(static_cast<unsigned char>(*e)))
            e++;
        return *e == '\0';
    };
    char *end;
    errno = 0;
    double d = std::strtod(s, &end);
    if (end != s && ok_tail(end)) {
        out = d;
        return true;
    }

    //------------------ stock l_str2d retries with the locale decimal point when the numeral uses '.'
    const char *pdot = std::strchr(s, '.');
    const char *decpt = std::localeconv()->decimal_point;
    if (!pdot || !decpt || decpt[0] == '.' || decpt[0] == '\0')
        return false;
    std::string retry(s);
    retry[static_cast<size_t>(pdot - s)] = decpt[0];
    errno = 0;
    d = std::strtod(retry.c_str(), &end);
    if (end == retry.c_str() || !ok_tail(end))
        return false;
    out = d;
    return true;
}

//------------------ Safe integer conversion (no metamethods)
CLX_INLINE bool to_integer(const LValue &v, int64_t &out) {
    if (v.type == ValueType::Int64) {
        out = v.val.payload.i64;
        return true;
    }
    if (v.type == ValueType::Double)
        return flt_to_integer(v.val.payload.f64, out);
    if (v.type == ValueType::String) {
        int64_t iv;
        if (to_integer_coerced(v, iv)) {
            out = iv;
            return true;
        }
        double d;
        if (parse_num_string(v.as_string(), d))
            return flt_to_integer(d, out);
    }
    return false;
}

//------------------ forerror: stock luaG_forerror message shape
CLX_INLINE_COLD void forerror(LState *L, const LValue &v, const char *what) {
    throw_runtime_error(
        file_line_prefix(L) + "bad 'for' " + what + " (number expected, got " + stock_type_name(v) + ")");
}

//------------------ forlimit_tointeger: stock luaV_tointeger with F2Ifloor/F2Iceil for 'for' limits
CLX_INLINE bool forlimit_tointeger(const LValue &v, int step_sign, int64_t &out) {
    if (v.type == ValueType::Int64) {
        out = v.val.payload.i64;
        return true;
    }
    double d;
    if (v.type == ValueType::Double) {
        d = v.val.payload.f64;
    } else if (v.type == ValueType::String) {
        int64_t iv;
        if (to_integer_coerced(v, iv)) {
            out = iv;
            return true;
        }
        if (!parse_num_string(v.as_string(), d))
            return false;
    } else {
        return false;
    }
    double f = (step_sign < 0) ? std::ceil(d) : std::floor(d);
    if (!(f >= -9223372036854775808.0) || !(f < 9223372036854775808.0))
        return false;
    out = static_cast<int64_t>(f);
    return true;
}

//------------------ forlimit: stock forlimit — integer limit with clipping; returns true to skip loop
CLX_INLINE bool forlimit(LState *L, int64_t init, const LValue &lim, int64_t step, int64_t &p) {
    if (forlimit_tointeger(lim, step < 0 ? -1 : 1, p))
        return (step > 0 ? init > p : init < p);
    double flim;
    if (!lim.to_number(flim))
        forerror(L, lim, "limit");
    if (flim > 0) {
        if (step < 0)
            return true;
        p = INT64_MAX;
    } else {
        if (step > 0)
            return true;
        p = INT64_MIN;
    }
    return (step > 0 ? init > p : init < p);
}

//------------------ forcount: stock's iteration count in unsigned arithmetic, so a wrapped step cannot re-enter
CLX_INLINE uint64_t forcount(int64_t init, int64_t limit, int64_t step) {
    if (step > 0) {
        uint64_t count = static_cast<uint64_t>(limit) - static_cast<uint64_t>(init);
        if (step != 1)
            count /= static_cast<uint64_t>(step);
        return count;
    }
    uint64_t count = static_cast<uint64_t>(init) - static_cast<uint64_t>(limit);
    count /= static_cast<uint64_t>(-(step + 1)) + 1u;
    return count;
}

//------------------ to_integer_bitwise: stock trygetinteger — Int64 and exact doubles only; strings never coerce
CLX_INLINE bool to_integer_bitwise(const LValue &v, int64_t &out) {
    if (v.type == ValueType::Int64) {
        out = v.val.payload.i64;
        return true;
    }
    if (v.type == ValueType::Double)
        return flt_to_integer(v.val.payload.f64, out);
    return false;
}

//------------------ Bitwise AND with metamethod fallback (stock error wording via call_bin_metamethod)
CLX_INLINE LValue band(LState *L, const LValue &a, const LValue &b) {
    int64_t l, r;
    if (to_integer_bitwise(a, l) && to_integer_bitwise(b, r)) [[likely]]
        return LValue(l & r);
    return call_bin_metamethod(L, a, b, L->str_band, "__band");
}

//------------------ Bitwise OR with metamethod fallback
CLX_INLINE LValue bor(LState *L, const LValue &a, const LValue &b) {
    int64_t l, r;
    if (to_integer_bitwise(a, l) && to_integer_bitwise(b, r)) [[likely]]
        return LValue(l | r);
    return call_bin_metamethod(L, a, b, L->str_bor, "__bor");
}

//------------------ Bitwise XOR with metamethod fallback
CLX_INLINE LValue bxor(LState *L, const LValue &a, const LValue &b) {
    int64_t l, r;
    if (to_integer_bitwise(a, l) && to_integer_bitwise(b, r)) [[likely]]
        return LValue(l ^ r);
    return call_bin_metamethod(L, a, b, L->str_bxor, "__bxor");
}

//------------------ Bitwise SHL with metamethod fallback (stock luaV_shiftl semantics)
CLX_INLINE LValue shl(LState *L, const LValue &a, const LValue &b) {
    int64_t l, r;
    if (to_integer_bitwise(a, l) && to_integer_bitwise(b, r)) [[likely]]
        return LValue(shiftl_int(l, r));
    return call_bin_metamethod(L, a, b, L->str_shl, "__shl");
}

//------------------ Bitwise SHR with metamethod fallback (shiftl_int(x, -y))
CLX_INLINE LValue shr(LState *L, const LValue &a, const LValue &b) {
    int64_t l, r;
    if (to_integer_bitwise(a, l) && to_integer_bitwise(b, r)) [[likely]]
        return LValue(shr_int(l, r));
    return call_bin_metamethod(L, a, b, L->str_shr, "__shr");
}

//------------------ band_exact/bor_exact/bxor_exact/shl_exact/shr_exact: bitwise ops that take the int64 views straight when both flags are set, and box only on the uncommon path; mirrors add_exact
CLX_INLINE_HOT LValue band_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, const LValue &a, const LValue &b) {
    if (lf && rf)
        return LValue(int_band(sa, sb));
    return band(L, a, b);
}

CLX_INLINE_HOT LValue bor_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, const LValue &a, const LValue &b) {
    if (lf && rf)
        return LValue(int_bor(sa, sb));
    return bor(L, a, b);
}

CLX_INLINE_HOT LValue bxor_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, const LValue &a, const LValue &b) {
    if (lf && rf)
        return LValue(int_bxor(sa, sb));
    return bxor(L, a, b);
}

CLX_INLINE_HOT LValue shl_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, const LValue &a, const LValue &b) {
    if (lf && rf)
        return LValue(shiftl_int(sa, sb));
    return shl(L, a, b);
}

CLX_INLINE_HOT LValue shr_exact(LState *L, bool lf, int64_t sa, bool rf, int64_t sb, const LValue &a, const LValue &b) {
    if (lf && rf)
        return LValue(shr_int(sa, sb));
    return shr(L, a, b);
}

//------------------ Bitwise NOT with metamethod fallback
CLX_INLINE LValue bnot(LState *L, const LValue &a) {
    int64_t v;
    if (to_integer_bitwise(a, v)) [[likely]]
        return LValue(~v);
    return call_bin_metamethod(L, a, a, L->str_bnot, "__bnot");
}

CLX_INLINE LValue lt(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64) [[likely]] {
        if (b.type == ValueType::Int64)
            return LValue(a.val.payload.i64 < b.val.payload.i64);
        if (b.type == ValueType::Double)
            return LValue(int_lt_float(a.val.payload.i64, b.val.payload.f64));
    } else if (a.type == ValueType::Double) [[likely]] {
        if (b.type == ValueType::Double)
            return LValue(a.val.payload.f64 < b.val.payload.f64);
        if (b.type == ValueType::Int64)
            return LValue(float_lt_int(a.val.payload.f64, b.val.payload.i64));
    }
    if (a.type == ValueType::String && b.type == ValueType::String)
        return a < b;
    return LValue(call_bin_metamethod(L, a, b, L->str_lt, "__lt").as_bool());
}

CLX_INLINE LValue le(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64) [[likely]] {
        if (b.type == ValueType::Int64)
            return LValue(a.val.payload.i64 <= b.val.payload.i64);
        if (b.type == ValueType::Double)
            return LValue(int_le_float(a.val.payload.i64, b.val.payload.f64));
    } else if (a.type == ValueType::Double) [[likely]] {
        if (b.type == ValueType::Double)
            return LValue(a.val.payload.f64 <= b.val.payload.f64);
        if (b.type == ValueType::Int64)
            return LValue(float_le_int(a.val.payload.f64, b.val.payload.i64));
    }
    if (a.type == ValueType::String && b.type == ValueType::String)
        return a <= b;
    return LValue(call_bin_metamethod(L, a, b, L->str_le, "__le").as_bool());
}

//------------------ Integer fast ordering: compares without boxing a constant operand
CLX_INLINE LValue lt(LState *L, const LValue &a, const Integer &b) {
    if (a.type == ValueType::Int64) [[likely]]
        return LValue(a.val.payload.i64 < b.v);
    return lt(L, a, LValue(b.v));
}

CLX_INLINE LValue lt(LState *L, const Integer &a, const LValue &b) {
    if (b.type == ValueType::Int64) [[likely]]
        return LValue(a.v < b.val.payload.i64);
    return lt(L, LValue(a.v), b);
}

CLX_INLINE LValue lt(LState *L, const Integer &a, const Integer &b) {
    return LValue(a.v < b.v);
}

CLX_INLINE LValue le(LState *L, const LValue &a, const Integer &b) {
    if (a.type == ValueType::Int64) [[likely]]
        return LValue(a.val.payload.i64 <= b.v);
    return le(L, a, LValue(b.v));
}

CLX_INLINE LValue le(LState *L, const Integer &a, const LValue &b) {
    if (b.type == ValueType::Int64) [[likely]]
        return LValue(a.v <= b.val.payload.i64);
    return le(L, LValue(a.v), b);
}

CLX_INLINE LValue le(LState *L, const Integer &a, const Integer &b) {
    return LValue(a.v <= b.v);
}

//------------------ Length operator with metamethod fallback
CLX_INLINE_COLD LValue len_slow(LState *L, const LValue &a) {
    if (a.type == ValueType::String) {
        return LValue(static_cast<int64_t>(a.string_len()));
    }

    if (a.type != ValueType::Table)
        return call_bin_metamethod(L, a, a, L->str_len, "__len");
    LTable *t = static_cast<LTable *>(a.as_pointer());

    if (LTable *mt = tbl_metatable(t)) {
        LValue mm = mt->gettable(L->str_len);
        if (mm.type != ValueType::Nil)
            return call_bin_metamethod(L, a, a, L->str_len, "__len");
    }

    if (t->array_size > 0) {
        size_t n = table_array_prefix_len(t);
        size_t hc = (t->ext != nullptr) ? t->ext->hash_count : 0;
        if (n == t->array_size) {
            if (hc == 0)
                return LValue(static_cast<int64_t>(t->array_size));
            LValue next = t->gettable(LValue(static_cast<int64_t>(t->array_size + 1)));
            if (next.type == ValueType::Nil)
                return LValue(static_cast<int64_t>(t->array_size));
        } else if (hc == 0) {
            //------------------ hole inside a hash-free array part: the prefix scan found the border
            return LValue(static_cast<int64_t>(n));
        }
        //------------------ holes with integer keys above the array part: fall through to the probe below
    }

    int64_t lo = 0;
    int64_t hi = static_cast<int64_t>(t->array_size) + 1;
    while (true) {
        LValue p = t->gettable(LValue(static_cast<int64_t>(hi)));
        if (p.type == ValueType::Nil)
            break;
        lo = hi;
        hi = (hi < 8) ? 8 : hi * 2;
    }
    while (hi - lo > 1) {
        int64_t mid = lo + (hi - lo) / 2;
        LValue p = t->gettable(LValue(static_cast<int64_t>(mid)));
        if (p.type != ValueType::Nil)
            lo = mid;
        else
            hi = mid;
    }
    return LValue(lo);
}

CLX_INLINE_HOT LValue len(LState *L, const LValue &a) {
    if (a.type == ValueType::String)
        return LValue(static_cast<int64_t>(a.string_len()));
    if (a.type == ValueType::Table) {
        const LTable *t = static_cast<const LTable *>(a.as_pointer());
        if (!t->metatable) {
            const size_t hc = (t->ext != nullptr) ? t->ext->hash_count : 0;
            if (hc == 0) {
                if (t->array_size == 0)
                    return LValue(static_cast<int64_t>(0));
                if (t->array_lim == t->array_size)
                    return LValue(static_cast<int64_t>(t->array_size));
            }
        }
    }
    return len_slow(L, a);
}

//------------------ Modulo with metamethod fallback (stock errors for integer b == 0)
CLX_INLINE LValue mod(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64 && b.type == ValueType::Int64) [[likely]]
        return LValue(int_floor_mod(L, a.val.payload.i64, b.val.payload.i64));
    if ((a.type == ValueType::Double || a.type == ValueType::Int64)
        && (b.type == ValueType::Double || b.type == ValueType::Int64)) {
        double l = (a.type == ValueType::Int64) ? static_cast<double>(a.val.payload.i64) : a.val.payload.f64;
        double r = (b.type == ValueType::Int64) ? static_cast<double>(b.val.payload.i64) : b.val.payload.f64;
        return LValue(fmod_floor(l, r));
    }
    int64_t li, ri;
    if (to_integer_coerced(a, li) && to_integer_coerced(b, ri))
        return LValue(int_floor_mod(L, li, ri));
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(fmod_floor(l, r));
    return call_bin_metamethod(L, a, b, L->str_mod, "__mod");
}

//------------------ Floor-division with metamethod fallback (stock errors for integer b == 0)
CLX_INLINE LValue idiv(LState *L, const LValue &a, const LValue &b) {
    if (a.type == ValueType::Int64 && b.type == ValueType::Int64) [[likely]]
        return LValue(int_floor_div(L, a.val.payload.i64, b.val.payload.i64));
    if ((a.type == ValueType::Double || a.type == ValueType::Int64)
        && (b.type == ValueType::Double || b.type == ValueType::Int64)) {
        double l = (a.type == ValueType::Int64) ? static_cast<double>(a.val.payload.i64) : a.val.payload.f64;
        double r = (b.type == ValueType::Int64) ? static_cast<double>(b.val.payload.i64) : b.val.payload.f64;
        return LValue(std::floor(l / r));
    }
    int64_t li, ri;
    if (to_integer_coerced(a, li) && to_integer_coerced(b, ri))
        return LValue(int_floor_div(L, li, ri));
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(std::floor(l / r));
    return call_bin_metamethod(L, a, b, L->str_idiv, "__idiv");
}

//------------------ Power with metamethod fallback
CLX_INLINE LValue pow(LState *L, const LValue &a, const LValue &b) {
    if ((a.type == ValueType::Double || a.type == ValueType::Int64)
        && (b.type == ValueType::Double || b.type == ValueType::Int64)) {
        double l = (a.type == ValueType::Int64) ? static_cast<double>(a.val.payload.i64) : a.val.payload.f64;
        double r = (b.type == ValueType::Int64) ? static_cast<double>(b.val.payload.i64) : b.val.payload.f64;
        return LValue(std::pow(l, r));
    }
    double l, r;
    if (a.to_number(l) && b.to_number(r))
        return LValue(std::pow(l, r));
    return call_bin_metamethod(L, a, b, L->str_pow, "__pow");
}

//------------------ Unary minus with metamethod fallback
CLX_INLINE LValue unm(LState *L, const LValue &a) {
    if (a.type == ValueType::Int64) [[likely]] {
        int64_t v = a.val.payload.i64;
        if (v == INT64_MIN)
            return LValue(v);
        return LValue(-v);
    }
    if (a.type == ValueType::Double)
        return LValue(-a.val.payload.f64);
    int64_t iv;
    if (to_integer_coerced(a, iv)) {
        if (iv == INT64_MIN)
            return LValue(iv);
        return LValue(-iv);
    }
    double d;
    if (a.to_number(d))
        return LValue(-d);
    return call_bin_metamethod(L, a, a, L->str_unm, "__unm");
}

//------------------ Logical NOT
CLX_INLINE LValue logical_not(const LValue &a) {
    return LValue(!a.as_bool());
}

//------------------ make_string_pooled: forward declaration for concat_multi below
CLX_INLINE LValue make_string_pooled(LState *L, const char *s, size_t len);

//------------------ concat_plain: a value the concat operator converts itself (no metamethod)
CLX_INLINE bool concat_plain(const LValue &v) {
    return v.type == ValueType::String || v.type == ValueType::Int64 || v.type == ValueType::Double;
}

//------------------ concat_plain_text: the text stock's concat contributes for a plain value
CLX_INLINE std::string concat_plain_text(const LValue &v) {
    if (v.type == ValueType::String)
        return std::string(v.as_string(), v.string_len());
    if (v.type == ValueType::Int64)
        return std::to_string(v.val.payload.i64);
    char buf[64];
    int n = clx_format_double(buf, sizeof(buf), v.val.payload.f64);
    return std::string(buf, static_cast<size_t>(n));
}

//------------------ Multi-value concat (string builder fast path)
CLX_INLINE_COLD LValue concat_multi(LState *L, const LValue *args, size_t count) {
    //------------------ stock folds a chain containing a non-plain value right to left
    for (size_t i = 0; i < count; ++i) {
        if (concat_plain(args[i]))
            continue;
        LValue acc = args[count - 1];
        RootRange acc_root(L, &acc, 1);
        for (size_t k = count - 1; k-- > 0;) {
            if (concat_plain(args[k]) && concat_plain(acc)) {
                std::string s = concat_plain_text(args[k]) + concat_plain_text(acc);
                acc = make_string_pooled(L, s.data(), s.size());
            } else {
                acc = call_bin_metamethod(L, args[k], acc, L->str_concat, "__concat");
            }
        }
        return acc;
    }

    if (count <= 8) [[likely]] {
        const char *ptrs[8];
        size_t lens[8];
        char nbuf[8][32];
        size_t total_len = 0;
        for (size_t i = 0; i < count; ++i) {
            if (args[i].type == ValueType::String) {
                ptrs[i] = args[i].as_string();
                lens[i] = args[i].string_len();
            } else if (args[i].type == ValueType::Int64) {
                lens[i] = static_cast<size_t>(
                    std::snprintf(nbuf[i], sizeof(nbuf[i]), "%lld", static_cast<long long>(args[i].val.payload.i64)));
                ptrs[i] = nbuf[i];
            } else {
                lens[i] = static_cast<size_t>(clx_format_double(nbuf[i], sizeof(nbuf[i]), args[i].val.payload.f64));
                ptrs[i] = nbuf[i];
            }
            total_len += lens[i];
        }
        if (total_len <= 6) {
            char buf[8];
            char *bp = buf;
            for (size_t i = 0; i < count; ++i) {
                clx_copy_bytes(bp, ptrs[i], lens[i]);
                bp += lens[i];
            }
            return LValue::istr(buf, static_cast<uint32_t>(total_len));
        }
        if (total_len <= 256) {
            char tmp[256];
            char *p = tmp;
            for (size_t i = 0; i < count; ++i) {
                clx_copy_bytes(p, ptrs[i], lens[i]);
                p += lens[i];
            }
            return make_string_pooled(L, tmp, total_len);
        }
        char *mem = new char[total_len + 1];
        char *p = mem;
        for (size_t i = 0; i < count; ++i) {
            clx_copy_bytes(p, ptrs[i], lens[i]);
            p += lens[i];
        }
        LValue r = make_string_pooled(L, mem, total_len);
        delete[] mem;
        return r;
    }

    size_t total_len = 0;
    std::vector<std::string> parts;
    parts.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        parts.push_back(args[i].to_string(L));
        total_len += parts.back().length();
    }
    std::string res;
    res.reserve(total_len);
    for (const auto &p : parts)
        res += p;
    return LValue(L->intern_string(res));
}

//------------------ Creates a string LValue with inline encoding for short strings
CLX_INLINE LValue make_string(LState *L, const char *s, size_t len) {
    if (len <= 6)
        return LValue::istr(s, len);
    return LValue(L->intern_string(s, len));
}

CLX_INLINE LValue make_string(LState *L, const char *s) {
    size_t len = clx_strlen(s);
    if (len <= 6)
        return LValue::istr(s, len);
    return LValue(L->intern_string(s, len));
}

CLX_INLINE_HOT LValue make_string(LState *L, const std::string &s) {
    return make_string(L, s.data(), s.size());
}

//------------------ Creates a string LValue, interning without pacing the collector
CLX_INLINE LValue make_string_pooled(LState *L, const char *s, size_t len) {
    if (len <= 6)
        return LValue::istr(s, len);
    return LValue(L->intern_string_pooled(s, len));
}

//------------------ tostring_value: tostring() for a value expression; strings return themselves unchanged
CLX_INLINE_HOT LValue tostring_value(LState *L, const LValue &v) {
    switch (v.type) {
    case ValueType::String:
        return v;
    case ValueType::Nil:
        return L->type_names[0];
    case ValueType::Boolean:
        return v.as_bool() ? L->str_true : L->str_false;
    default:
        return LValue(L->intern_string(v.to_string(L)));
    }
}

//------------------ Table read with __index fallback

//--------- Slow Path (hash table lookup and metamethods)
LValue table_get_slow(LState *L, const LValue &obj, const LValue &key, LTableFieldSite *site = nullptr);

//------------------ tbl_index_of: a metatable's __index, from the metatable's own ext cache when it holds an answer. Only an absent __index or a table is cached; anything else is re-read.
CLX_INLINE_HOT LValue tbl_index_of(LState *L, LTable *mt) {
    LTableExt *ex = mt->ext;
    if (ex) {
        if (ex->index_kind == 1)
            return LValue();
        if (ex->index_kind == 2)
            return LValue(ValueType::Table, ex->index_table);
    }
    LValue index = mt->gettable(L->str_index);
    if (ex) {
        if (index.type == ValueType::Nil) {
            ex->index_kind = 1;
            mt->flags |= LFLAG_INDEX_CACHED;
        } else if (index.type == ValueType::Table) {
            ex->index_kind = 2;
            ex->index_table = static_cast<LTable *>(index.as_pointer());
            mt->flags |= LFLAG_INDEX_CACHED;
        }
    }
    return index;
}

//------------------ method_cache_index: which slot of the direct-mapped method cache holds this name
static CLX_INLINE_HOT uint32_t method_cache_index(const LValue &key) {
    uint64_t p = key.val.payload.u64;
    return static_cast<uint32_t>((wyhash64(p) >> 32) & (LTABLE_METHOD_CACHE - 1));
}

CLX_INLINE_HOT LTableMethodCache &table_method_cache_slot(LTableExt *ex, const LValue &key) {
    if (!ex->mcache)
        ex->mcache = new LTableMethodCache[LTABLE_METHOD_CACHE]();
    return ex->mcache[method_cache_index(key)];
}

//------------------ table_field_site_probe/set: lookup and refresh one per-source-site property cache
static constexpr uint8_t LTABLE_SITE_SLOT_MISS = 0xFF;
CLX_INLINE_HOT uint32_t table_field_site_decode(uint8_t s) {
    return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s)));
}
CLX_INLINE_HOT uint8_t table_field_site_encode(uint32_t s) {
    return s == LTABLE_PROP_MISS ? LTABLE_SITE_SLOT_MISS : static_cast<uint8_t>(s);
}
CLX_INLINE_HOT bool table_field_site_probe(
    LTableFieldSite *site, const LTableShape *shape, uint32_t &slot) {
    if (site->shape[0] == shape) {
        slot = table_field_site_decode(site->slot[0]);
        return true;
    }
    if (site->shape[1] == shape) {
        slot = table_field_site_decode(site->slot[1]);
        return true;
    }
    return false;
}

CLX_INLINE_HOT void table_field_site_set(LTableFieldSite *site, const LTableShape *shape, uint32_t slot) {
    const uint8_t enc = table_field_site_encode(slot);
    if (site->shape[0] == shape) {
        site->slot[0] = enc;
        return;
    }
    if (site->shape[1] == shape) {
        site->slot[1] = enc;
        return;
    }
    site->shape[1] = site->shape[0];
    site->slot[1] = site->slot[0];
    site->shape[0] = shape;
    site->slot[0] = enc;
}

CLX_INLINE_HOT LValue table_get(LState *L, const LValue &obj, const LValue &key, LTableFieldSite *site) {
    if (obj.type == ValueType::Table) {
        LTable *t = static_cast<LTable *>(obj.as_pointer());

        if (key.type == ValueType::String) {
            //------------------ dense shape properties: a cached (shape, slot) hit is one shape compare and one indexed load, with no hash probe and no string compare
            const LTableShape *sh = t->shape;
            if (sh) {
                uint32_t slot;
                if (!site || !table_field_site_probe(site, sh, slot)) {
                    slot = table_shape_find(sh, key);
                    if (site)
                        table_field_site_set(site, sh, slot);
                }
                if (slot != LTABLE_PROP_MISS) {
                    const LTableProps *pv = table_props_ro(t);
                    if (pv && pv->types[slot] != ValueType::Nil)
                        return LValue(TValue(pv->vals[slot].u64), pv->types[slot]);
                }
                {
                    LTable *mt = t->metatable;
                    if (mt) {
                        LTableExt *mex = mt->ext;
                        if (mex && mex->mcache) {
                            LTableMethodCache &mc = mex->mcache[method_cache_index(key)];
                            if (mc.where == 3 && mc.key_payload == key.val.payload.u64
                                && mc.epoch == clx_chain_epoch)
                                return LValue();
                        }
                    }
                }
                return t->get_value_after_miss(L, key);
            }
        } else if (key.type == ValueType::Int64) {
            int64_t idx = key.val.payload.i64;
            if ((static_cast<uint64_t>(idx) - 1) < t->array_size) {
                LValue direct(t->array[idx - 1], t->array_types[idx - 1]);
                if (direct.type != ValueType::Nil)
                    return direct;
            }
        } else if (key.type == ValueType::Double) {
            double d = key.val.payload.f64;
            int64_t idx = static_cast<int64_t>(d);
            if (d == static_cast<double>(idx) && (static_cast<uint64_t>(idx) - 1) < t->array_size) {
                LValue direct(t->array[idx - 1], t->array_types[idx - 1]);
                if (direct.type != ValueType::Nil)
                    return direct;
            }
        }

        //------------------ hash-mode tables, and non-string keys on shape tables
        LTableExt *ex = t->ext;
        if (key.type == ValueType::String && ex && ex->hash_size && site
            && site->hash_size == ex->hash_size) {
            uint32_t hslot = site->hash_slot;
            if (hslot < ex->hash_size) {
                HashEntry &_e = ex->entries[hslot];
                if (_e.ktype == ValueType::String && _e.vtype != ValueType::Nil
                    && lvalue_eq_fast(LValue(_e.key, _e.ktype), key))
                    return LValue(_e.val, _e.vtype);
            }
        }
        if (ex) {
            uint32_t ic_idx = table_ic_index(key);
            LTableInlineCache &_ic = ex->ic[ic_idx];
            if (_ic.table_ver == ex->hash_version
                && _ic.entry_idx < ex->hash_size) {
                HashEntry &_e = ex->entries[_ic.entry_idx];
                //------------------ a deleted key leaves a tombstone in its slot: the cached entry holds
                //------------------ no value, so the read must take the slow path and honour __index
                if (_e.ktype != ValueType::Nil && _e.vtype != ValueType::Nil
                    && lvalue_eq_fast(LValue(_e.key, _e.ktype), key)) {
                    if (site && key.type == ValueType::String) {
                        site->hash_size = ex->hash_size;
                        site->hash_slot = _ic.entry_idx;
                    }
                    return LValue(_e.val, _e.vtype);
                }
            }
        }
    }

    return table_get_slow(L, obj, key, site);
}

//------------------ table_method_site_fill: remember one validated method result at its call site
CLX_INLINE_HOT void table_method_site_fill(LTableMethodSite &site, LTable *mt, LTableExt *mex, const LValue &v,
    uint32_t key_hash, const void *recv_id = nullptr) {
    if (site.epoch != clx_chain_epoch) {
        site.epoch = clx_chain_epoch;
        site.next = 1;
        site.last_shape = nullptr;
        site.first.mt = nullptr;
        site.first.recv_id = nullptr;
        if (site.extra) {
            for (int i = 0; i < LTABLE_METHOD_SITE - 1; ++i) {
                site.extra->entries[i].mt = nullptr;
                site.extra->entries[i].recv_id = nullptr;
            }
        }
    }
    LTableMethodSite::Entry *slot = nullptr;
    if (site.first.mt == mt && site.first.recv_id == recv_id)
        slot = &site.first;
    if (!slot && site.extra) {
        for (int i = 0; i < LTABLE_METHOD_SITE - 1; ++i) {
            LTableMethodSite::Entry &cand = site.extra->entries[i];
            if (cand.mt == mt && cand.recv_id == recv_id) {
                slot = &cand;
                break;
            }
        }
    }
    if (!slot) {
        if (site.first.mt == nullptr) {
            slot = &site.first;
        } else {
            if (!site.extra)
                site.extra = new LTableMethodSite::Extra();
            uint32_t n = site.next;
            if (n < 1 || n > LTABLE_METHOD_SITE - 1)
                n = 1;
            slot = &site.extra->entries[n - 1];
            site.next = static_cast<uint8_t>(n == LTABLE_METHOD_SITE - 1 ? 1 : n + 1);
        }
    }
    LTableMethodSite::Entry &e = *slot;
    e.mt = mt;
    e.ext_id = static_cast<uint32_t>(tbl_method_ext_id(mex));
    e.recv_id = recv_id;
    e.value = v.val;
    e.kv = (key_hash & 0x3FFFFu) | (static_cast<uint32_t>(v.type) << 18);
}

//------------------ table_get_method: a method lookup, answered from the call site's own cache first, then from the metatable's cached chain slot. Any other case takes the full read.
CLX_INLINE_HOT LValue table_get_method(LState *L, const LValue &obj, const LValue &key, LTableMethodSite *site = nullptr) {
    if (key.type != ValueType::String)
        return table_get(L, obj, key);
    if (obj.type == ValueType::String) {
        LTable *mt = L->string_metatable;
        if (!mt)
            return LValue();
        if (site && site->epoch == clx_chain_epoch) {
            const LTableMethodSite::Entry &e0 = site->first;
            if (e0.mt == mt && e0.recv_id == nullptr) {
                LTableExt *sx = mt->ext;
                if (sx && e0.ext_id == static_cast<uint32_t>(sx->ext_id))
                    return LValue(e0.value, e0.vtype());
            }
            const LTableMethodSite::Entry *hit = nullptr;
            auto try_hit = [&](const LTableMethodSite::Entry &e) {
                if (hit || e.recv_id != nullptr || e.mt != mt)
                    return;
                LTableExt *ex = mt->ext;
                if (ex && e.ext_id == static_cast<uint32_t>(ex->ext_id))
                    hit = &e;
            };
            try_hit(site->first);
            if (!hit && site->extra) {
                for (int j = 0; j < LTABLE_METHOD_SITE - 1; ++j) {
                    try_hit(site->extra->entries[j]);
                    if (hit)
                        break;
                }
            }
            if (hit)
                return LValue(hit->value, hit->vtype());
        }
        LTableExt *mex = mt->ext ? mt->ext : tbl_ensure_ext(mt);
        mex->chain_node = 1;
        mt->flags |= LFLAG_CHAIN_NODE;
        LValue index = tbl_index_of(L, mt);
        if (index.type == ValueType::Function)
            return table_get_slow(L, obj, key);
        if (index.type != ValueType::Table)
            return LValue();
        LTable *lib = static_cast<LTable *>(index.as_pointer());
        LTableExt *libex = lib->ext ? lib->ext : tbl_ensure_ext(lib);
        if (libex) {
            libex->chain_node = 1;
            lib->flags |= LFLAG_CHAIN_NODE;
        }
        LValue v = lib->get_value(L, key);
        if (site && v.type != ValueType::Nil)
            table_method_site_fill(*site, mt, mex, v, 0);
        return v;
    }
    if (obj.type != ValueType::Table)
        return table_get(L, obj, key);
    LTable *t = static_cast<LTable *>(obj.as_pointer());
    LTable *mt = t->metatable;
    const LTableShape *rshape = t->shape;
    //------------------ hash-mode receivers share a site entry when their bloom filter proves the name was never a string field on the receiver, so fresh objects of one class skip the own-field probe
    const void *hash_tag = reinterpret_cast<const void *>(static_cast<uintptr_t>(1));
    const LTableMethodSite::Entry *ambiguous = nullptr;
    if (site && mt && site->epoch == clx_chain_epoch) {
        if (rshape && site->last_shape == rshape && site->first.mt == mt && site->first.recv_id != nullptr) {
            LTableExt *fex = mt->ext;
            if (fex && site->first.ext_id == static_cast<uint32_t>(fex->ext_id))
                return LValue(site->first.value, site->first.vtype());
        }
        const LTableMethodSite::Entry *hit = nullptr;
        auto try_entry = [&](const LTableMethodSite::Entry &e) {
            if (hit || ambiguous || e.mt != mt || e.recv_id == nullptr)
                return;
            const uint32_t ekh = e.key_hash();
            const uint64_t m1 = 1ULL << (ekh & 63);
            const uint64_t m2 = 1ULL << ((ekh >> 6) & 63);
            if (rshape) {
                if ((rshape->bloom & m1) && (rshape->bloom2 & m2)) {
                    ambiguous = &e;
                    return;
                }
            } else if (t->ext) {
                if ((t->ext->string_key_bloom & m1) && (t->ext->string_key_bloom2 & m2)) {
                    const uint64_t m3 = 1ULL << ((ekh >> 12) & 63);
                    if ((t->ext->string_key_bloom3 & m3)
                        && !((t->ext->absent_bloom & m1) && (t->ext->absent_bloom2 & m2)
                            && (t->ext->absent_bloom3 & m3))) {
                        ambiguous = &e;
                        return;
                    }
                }
            }
            LTableExt *ex = mt->ext;
            if (ex && e.ext_id == static_cast<uint32_t>(ex->ext_id))
                hit = &e;
        };
        try_entry(site->first);
        if (!hit && !ambiguous && site->extra) {
            for (int j = 0; j < LTABLE_METHOD_SITE - 1; ++j) {
                try_entry(site->extra->entries[j]);
                if (hit || ambiguous)
                    break;
            }
        }
        if (hit) {
            if (rshape && hit == &site->first)
                site->last_shape = rshape;
            return LValue(hit->value, hit->vtype());
        }
    }
    uint32_t key_hash = static_cast<uint32_t>(lvalue_hash(key));
    uint64_t key_bloom_bit = 0, key_bloom_bit2 = 0, key_bloom_bit3 = 0;
    if (rshape) {
        uint32_t slot = table_shape_find(rshape, key);
        if (slot != LTABLE_PROP_MISS) {
            const LTableProps *pv = table_props_ro(t);
            if (pv && pv->types[slot] != ValueType::Nil)
                return LValue(TValue(pv->vals[slot].u64), pv->types[slot]);
        }
    } else if (t->ext) {
        key_bloom_bit = 1ULL << (key_hash & 63);
        key_bloom_bit2 = 1ULL << ((key_hash >> 6) & 63);
        if ((t->ext->string_key_bloom & key_bloom_bit) && (t->ext->string_key_bloom2 & key_bloom_bit2)) {
            key_bloom_bit3 = 1ULL << ((key_hash >> 12) & 63);
            if (t->ext->string_key_bloom3 & key_bloom_bit3) {
                LValue own = t->gettable(key);
                if (own.type != ValueType::Nil)
                    return own;
                t->ext->absent_bloom |= key_bloom_bit;
                t->ext->absent_bloom2 |= key_bloom_bit2;
                t->ext->absent_bloom3 |= key_bloom_bit3;
            }
        }
    }
    if (ambiguous) {
        const LTableExt *ex = mt->ext;
        if (ex && ambiguous->ext_id == static_cast<uint32_t>(ex->ext_id))
            return LValue(ambiguous->value, ambiguous->vtype());
    }
    if (!mt)
        return LValue();
    //------------------ the class keeps its method slots in an ext, so a class too small to have one gets it here: one allocation per class, then every call site reads the slot
    LTableExt *mex = mt->ext ? mt->ext : tbl_ensure_ext(mt);
    if (mex->mcache) {
        LTableMethodCache &mc = mex->mcache[method_cache_index(key)];
        if (mc.where && mc.key_payload == key.val.payload.u64 && mc.epoch == clx_chain_epoch) {
            LTable *owner = mc.owner;
            if (mc.where == 1) {
                if (owner->shape && owner->shape == mc.owner_shape && owner->prop_version == mc.owner_ver
                    && mc.slot < owner->shape->slot_count) {
                    const LTableProps *pv = table_props_ro(owner);
                    if (pv && pv->types[mc.slot] != ValueType::Nil
                        && lvalue_eq_fast(table_shape_key_at(owner->shape, mc.slot), key)) {
                        LValue found = prop_value(pv, mc.slot);
                        if (site)
                            table_method_site_fill(*site, mt, mex, found, key_hash, hash_tag);
                        return found;
                    }
                }
            } else {
                LTableExt *oex = owner->ext;
                if (oex && oex->hash_version == mc.stamp && mc.slot < oex->hash_size) {
                    HashEntry &e = oex->entries[mc.slot];
                    if (e.ktype != ValueType::Nil && e.vtype != ValueType::Nil
                        && e.key.payload.u64 == key.val.payload.u64) {
                        LValue found(e.val, e.vtype);
                        if (site)
                            table_method_site_fill(*site, mt, mex, found, key_hash, hash_tag);
                        return found;
                    }
                }
            }
        }
    }
    LValue v = t->get_value_after_miss_cached(L, key, mex);
    if (site && v.type != ValueType::Nil && mex->mcache) {
        LTableMethodCache &mc = mex->mcache[method_cache_index(key)];
        if (mc.where && mc.key_payload == key.val.payload.u64 && mc.epoch == clx_chain_epoch)
            table_method_site_fill(*site, mt, mex, v, key_hash, hash_tag);
    }
    return v;
}

//------------------ table_get_field_hint: dense shape property read with a per-site cache
CLX_INLINE_HOT LValue table_get_field_hint(LState *L, const LValue &obj, const LValue &key, LTableFieldSite &site) {
    return table_get(L, obj, key, &site);
}

//------------------ Currently-running state, for write barriers in hot paths that

extern thread_local LState *clx_current_L;

//------------------ Fill array gaps with nil so recycled buffers never expose stale slots or GC references.
CLX_INLINE void table_fill_gap(LTable *t, size_t from, size_t to) {
    for (size_t j = from; j < to; ++j) {
        t->array[j] = TValue();
        t->array_types[j] = Nil;
    }
}

//------------------ Generational write barrier for stores into an LTable without an

//------------------ gc_barrier_mark — an incremental mark is running: a value stored into a marked owner must be marked now
CLX_INLINE_HOT void gc_barrier_mark(LState *L, const LValue &v) {
    if (!v.is_gc_obj())
        return;
    LHeader *h = static_cast<LHeader *>(v.as_pointer());
    if (!h || h->type != static_cast<uint8_t>(v.type) || gc_is_marked(h->marked, L->gc_epoch))
        return;
    if (v.type == ValueType::UserData && !L->is_allocated_userdata(h))
        return;
    h->marked = L->gc_epoch;
    L->gc_worklist.push(h);
}

CLX_INLINE_HOT void gc_barrier_table(LTable *owner, const LValue &newval) {
    LState *L = clx_current_L;
    if (!L)
        return;
    if (L->gc_phase == LState::GCPhase::Marking) {
        if (gc_is_marked(owner->marked, L->gc_epoch))
            gc_barrier_mark(L, newval);
        return;
    }
    if (owner->age == AGE_YOUNG || !newval.is_gc_obj())
        return;
    LHeader *nv = static_cast<LHeader *>(newval.as_pointer());
    if (!nv || nv->age == AGE_OLD)
        return;
    L->gc_remember(static_cast<LHeader *>(owner));
}

//------------------ Upvalue cell write barrier for LState-less hot paths.

CLX_INLINE_HOT void gc_barrier_cell(const LUpValue &cell, const LValue &newval) {
    LState *L = clx_current_L;
    if (!L || !newval.is_gc_obj() || !cell)
        return;
    if (L->gc_phase == LState::GCPhase::Marking) {
        gc_barrier_mark(L, newval);
        return;
    }
    if (!cell.is_old())
        return;
    LHeader *nv = static_cast<LHeader *>(newval.as_pointer());
    if (nv && nv->age != AGE_OLD)
        L->gc_remember_cell(cell);
}

//------------------ Store into an upvalue cell + generational write barrier.

CLX_INLINE_HOT void upval_store(const LUpValue &cell, const LValue &v) {
    *cell = v;
    gc_barrier_cell(cell, v);
}

CLX_INLINE_HOT bool table_has_newindex(LState *L, const LTable *t);

//------------------ Table write with __newindex fallback
CLX_INLINE void table_set(LState *L, const LValue &obj, const LValue &key, const LValue &val, LTableFieldSite *site = nullptr) {
    LTable *mt = nullptr;

    if (obj.type == ValueType::Table) {
        LTable *t = static_cast<LTable *>(obj.as_pointer());
        if (key.type == ValueType::String && t->shape) {
            //------------------ a present dense property is a raw write: __newindex never fires for an existing key
            const LTableShape *sh = t->shape;
            uint32_t slot;
            bool found = site && table_field_site_probe(site, sh, slot);
            if (!found && val.type != ValueType::Nil) {
                //------------------ a cached shape transition means the key is absent from this shape: skip the shape lookup and write the new slot directly
                const LTableShape *ns = table_shape_transition_find(sh, key);
                if (ns) {
                    if (!table_has_newindex(L, t)) {
                        LTableProps *pv = table_props_existing(t);
                        if (pv) {
                            table_note_write(t);
                            gc_barrier_table(L, t, val);
                            if (key.is_gc_obj())
                                gc_barrier_table(L, t, key);
                            t->shape = ns;
                            pv->vals[ns->slot].u64 = val.val.payload.u64;
                            pv->types[ns->slot] = val.type;
                            t->prop_version++;
                            if (site)
                                table_field_site_set(site, ns, ns->slot);
                            return;
                        }
                    } else {
                        gc_barrier_table(L, t, val);
                        if (key.is_gc_obj())
                            gc_barrier_table(L, t, key);
                        t->set_value(L, key, val, site);
                        return;
                    }
                }
            }
            if (!found) {
                slot = table_shape_find(sh, key);
                if (site)
                    table_field_site_set(site, sh, slot);
            }
            if (slot != LTABLE_PROP_MISS) {
                LTableProps *pv = table_props_existing(t);
                if (pv && pv->types[slot] != ValueType::Nil) {
                    table_note_write(t);
                    gc_barrier_table(L, t, val);
                    pv->vals[slot].u64 = val.val.payload.u64;
                    pv->types[slot] = val.type;
                    return;
                }
            }
            if (val.type != ValueType::Nil && !table_has_newindex(L, t)) {
                if (slot != LTABLE_PROP_MISS) {
                    LTableProps *pv = table_props_existing(t);
                    if (pv) {
                        table_note_write(t);
                        gc_barrier_table(L, t, val);
                        if (key.is_gc_obj())
                            gc_barrier_table(L, t, key);
                        pv->vals[slot].u64 = val.val.payload.u64;
                        pv->types[slot] = val.type;
                        t->prop_version++;
                        if (site)
                            table_field_site_set(site, sh, slot);
                        return;
                    }
                } else {
                    const LTableShape *sh2 = sh;
                    bool ok_shape = true;
                    if (sh2->slot_count >= static_cast<uint32_t>(LTABLE_PROP_SLOTS)) {
                        if (t->shape_compact())
                            sh2 = t->shape;
                        else
                            ok_shape = false;
                    }
                    if (ok_shape) {
                        const LTableShape *ns = table_shape_add_fast(sh2, key);
                        if (ns) {
                            LTableProps *pv = table_props_existing(t);
                            if (pv) {
                                table_note_write(t);
                                gc_barrier_table(L, t, val);
                                if (key.is_gc_obj())
                                    gc_barrier_table(L, t, key);
                                t->shape = ns;
                                pv->vals[ns->slot].u64 = val.val.payload.u64;
                                pv->types[ns->slot] = val.type;
                                t->prop_version++;
                                if (site)
                                    table_field_site_set(site, ns, ns->slot);
                                return;
                            }
                        }
                    }
                }
            }
        }
        if (key.type == ValueType::String && !t->shape && site && val.type != ValueType::Nil) {
            LTableExt *ex = t->ext;
            if (ex && ex->hash_size && site->hash_size == ex->hash_size && site->hash_slot < ex->hash_size) {
                HashEntry &e = ex->entries[site->hash_slot];
                if (e.ktype == ValueType::String && e.vtype != ValueType::Nil
                    && lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
                    table_note_write(t);
                    gc_barrier_table(L, t, val);
                    e.val = val.val;
                    e.vtype = val.type;
                    return;
                }
            }
        }
        if (key.type == ValueType::Int64) {
            int64_t k = key.val.payload.i64;
            //------------------ stock stores raw only for a key the table already holds; an absent slot must reach __newindex
            if ((static_cast<uint64_t>(k) - 1) < t->array_cap
                && (t->array_types[k - 1] != Nil || !table_has_newindex(L, t))) {
                gc_barrier_table(L, t, val);
                if ((static_cast<uint64_t>(k) - 1) > t->array_size)
                    table_fill_gap(t, t->array_size, static_cast<size_t>(k) - 1);
                t->array[k - 1] = val.val;
                t->array_types[k - 1] = val.type;
                if (static_cast<size_t>(k) > t->array_size)
                    t->array_size = static_cast<size_t>(k);
                table_hint_on_array_write(t, static_cast<size_t>(k) - 1, val.type);
                return;
            }
        } else if (key.type == ValueType::Double) {
            double d = key.val.payload.f64;
            int64_t idx = static_cast<int64_t>(d);
            if (d == static_cast<double>(idx) && (static_cast<uint64_t>(idx) - 1) < t->array_cap
                && (t->array_types[idx - 1] != Nil || !table_has_newindex(L, t))) {
                gc_barrier_table(L, t, val);
                if ((static_cast<uint64_t>(idx) - 1) > t->array_size)
                    table_fill_gap(t, t->array_size, static_cast<size_t>(idx) - 1);
                t->array[idx - 1] = val.val;
                t->array_types[idx - 1] = val.type;
                if (static_cast<size_t>(idx) > t->array_size)
                    t->array_size = static_cast<size_t>(idx);
                table_hint_on_array_write(t, static_cast<size_t>(idx) - 1, val.type);
                return;
            }
        }
        gc_barrier_table(L, t, val);
        if (key.is_gc_obj())
            gc_barrier_table(L, t, key);
        t->set_value(L, key, val, site);
        return;
    } else if (obj.type == ValueType::UserData) {
        LUserdata *ud = static_cast<LUserdata *>(obj.as_pointer());
        mt = ud->metatable;
        if (!mt)
            return;
        LValue newindex = mt->gettable(L->str_newindex);
        if (newindex.type == ValueType::Nil)
            return;
        if (newindex.type == ValueType::Function) {
            static constexpr CallSite newindex_site = { "__newindex", 0, false, false };
            LValue args[3] = { obj, key, val };
            call_function_rooted(L, newindex, args, 3, &newindex_site);
        } else if (newindex.type == ValueType::Table) {
            table_set(L, newindex, key, val);
        }
        return;
    } else {
        throw_index_error(L, obj);
    }
}

//------------------ Integer-key table read (fast path)
CLX_INLINE LValue table_get_int(LState *L, const LValue &obj, size_t idx) {
    LTable *mt = nullptr;
    LValue key_val = LValue(static_cast<int64_t>(idx));

    if (obj.type == ValueType::Table) {
        LTable *t = static_cast<LTable *>(obj.as_pointer());
        //------------------ a nil array slot is a miss: the value may still come from the hash part or
        //------------------ from __index (a deleted element must not answer the read by itself)
        if (idx - 1 < t->array_size) {
            LValue direct(t->array[idx - 1], t->array_types[idx - 1]);
            if (direct.type != ValueType::Nil)
                return direct;
        }
        LValue result = t->get_value(L, key_val);
        if (result.type != ValueType::Nil)
            return result;
        mt = tbl_metatable(t);
    } else if (obj.type == ValueType::UserData) {
        LUserdata *ud = static_cast<LUserdata *>(obj.as_pointer());
        mt = ud->metatable;
    } else {
        //------------------ primitive types index through their type metatable when one is set
        mt = L->type_metatables[type_meta_index(obj.type)];
        if (!mt)
            throw_index_error(L, obj);
    }

    if (!mt)
        return LValue();
    LValue index = mt->gettable(L->str_index);
    if (index.type == ValueType::Nil)
        return LValue();
    if (index.type == ValueType::Function) {
        LValue args[2] = { obj, key_val };
        static constexpr CallSite index_site = { "__index", 0, false, false };
        MultiValue mv = call_function_rooted(L, index, args, 2, &index_site);
        return mv.count > 0 ? mv[0] : LValue();
    }
    if (index.type == ValueType::Table)
        return table_get(L, index, key_val);
    return LValue();
}

//------------------ table_get_array_slot_slow: cold lookup for nil slots, out-of-range keys, hash values and __index
CLX_INLINE_COLD LValue table_get_array_slot_slow(LState *L, LTable *t, size_t idx) {
    return table_get_int(L, LValue(ValueType::Table, t), idx);
}

CLX_INLINE_COLD LValue table_get_array_slot_slow(LState *L, LTable *t, const LValue &key) {
    return table_get(L, LValue(ValueType::Table, t), key);
}

//------------------ Array-slot read for generated code: a present value is returned directly, a nil
//------------------ slot continues into the hash part and __index instead of ending the lookup
CLX_INLINE_HOT LValue table_get_array_slot(LState *L, LTable *t, size_t idx) {
    if (idx - 1 < t->array_size) [[likely]] {
        LValue direct(t->array[idx - 1], t->array_types[idx - 1]);
        if (direct.type != ValueType::Nil) [[likely]]
            return direct;
    }
    return table_get_array_slot_slow(L, t, idx);
}

//------------------ Array-slot read with the original key kept for the fallback, so a key that is not a
//------------------ positive integer (a fractional or huge number) is still looked up as itself
CLX_INLINE_HOT LValue table_get_array_slot(LState *L, LTable *t, size_t idx, const LValue &key) {
    if (idx - 1 < t->array_size) [[likely]] {
        LValue direct(t->array[idx - 1], t->array_types[idx - 1]);
        if (direct.type != ValueType::Nil) [[likely]]
            return direct;
    }
    return table_get_array_slot_slow(L, t, key);
}

//------------------ table_get_array_number: numeric array read for generated arithmetic, avoiding an LValue box
CLX_INLINE_HOT double table_get_array_number(LState *L, LTable *t, size_t idx, const LValue &key) {
    if (idx - 1 < t->array_size) [[likely]] {
        ValueType ty = t->array_types[idx - 1];
        if (ty == ValueType::Int64) [[likely]]
            return static_cast<double>(t->array[idx - 1].payload.i64);
        if (ty == ValueType::Double) [[likely]]
            return t->array[idx - 1].payload.f64;
    }
    return table_get_array_slot_slow(L, t, key).as_number();
}

CLX_INLINE_HOT double table_get_array_number(LState *L, LTable *t, size_t idx) {
    if (idx - 1 < t->array_size) [[likely]] {
        ValueType ty = t->array_types[idx - 1];
        if (ty == ValueType::Int64) [[likely]]
            return static_cast<double>(t->array[idx - 1].payload.i64);
        if (ty == ValueType::Double) [[likely]]
            return t->array[idx - 1].payload.f64;
    }
    return table_get_array_slot_slow(L, t, idx).as_number();
}

//------------------ table_has_newindex: the metatable defines __newindex, so an absent key must not take the raw store
CLX_INLINE_HOT bool table_has_newindex(LState *L, const LTable *t) {
    LTable *mt = t->metatable;
    if (!mt)
        return false;
    LTableExt *ex = mt->ext;
    if (ex && ex->newindex_absent && ex->newindex_ver == mt->prop_version)
        return false;
    LValue ni = mt->gettable(L->str_newindex);
    if (ni.type == ValueType::Nil) {
        if (ex) {
            ex->newindex_absent = 1;
            ex->newindex_ver = mt->prop_version;
        }
        return false;
    }
    if (ex)
        ex->newindex_absent = 0;
    return true;
}

//------------------ Integer-key table write (fast path)
CLX_INLINE void table_set_int(LState *L, const LValue &obj, size_t idx, const LValue &val) {
    LValue key_val = LValue(static_cast<int64_t>(idx));

    if (obj.type == ValueType::Table) {
        LTable *t = static_cast<LTable *>(obj.as_pointer());
        //------------------ stock fires __newindex for a key the table does not hold, so the raw array store is skipped
        if (t->metatable) [[unlikely]] {
            LValue newindex = t->metatable->gettable(L->str_newindex);
            if (newindex.type != ValueType::Nil) {
                t->set_value(L, key_val, val);
                return;
            }
        }
        if (idx - 1 < t->array_cap) {
            gc_barrier_table(L, t, val);
            if (idx - 1 > t->array_size)
                table_fill_gap(t, t->array_size, idx - 1);
            t->array[idx - 1] = val.val;
            t->array_types[idx - 1] = val.type;
            if (static_cast<size_t>(idx) > t->array_size)
                t->array_size = idx;
            table_hint_on_array_write(t, idx - 1, val.type);
            return;
        }
        gc_barrier_table(L, t, val);
        t->set_value(L, key_val, val);
        return;
    }

    if (obj.type == ValueType::UserData) {
        LUserdata *ud = static_cast<LUserdata *>(obj.as_pointer());
        if (!ud->metatable)
            return;
        LValue newindex = ud->metatable->gettable(L->str_newindex);
        if (newindex.type == ValueType::Nil)
            return;
        if (newindex.type == ValueType::Function) {
            static constexpr CallSite newindex_site = { "__newindex", 0, false, false };
            LValue args[3] = { obj, key_val, val };
            call_function_rooted(L, newindex, args, 3, &newindex_site);
        } else if (newindex.type == ValueType::Table) {
            table_set(L, newindex, key_val, val);
        }
    }
}

//------------------ Direct table write (skips existence check / metatable)
CLX_INLINE_HOT void table_set_direct(LState *L, const LValue &obj, const LValue &key, const LValue &val) {
    if (obj.type == ValueType::Table) {
        LTable *t = static_cast<LTable *>(obj.as_pointer());
        if (key.type == ValueType::String && t->shape) {
            uint32_t slot = table_shape_find(t->shape, key);
            if (slot != LTABLE_PROP_MISS) {
                LTableProps *pv = table_props_existing(t);
                if (pv) {
                    table_note_write(t);
                    ValueType old = pv->types[slot];
                    gc_barrier_table(L, t, val);
                    pv->vals[slot].u64 = val.val.payload.u64;
                    pv->types[slot] = val.type;
                    if (old == ValueType::Nil && val.type != ValueType::Nil)
                        t->prop_version++;
                    return;
                }
            }
        }
        LTableExt *ex = t->ext;
        if (val.type != ValueType::Nil && ex && ex->hash_size > 0) {
            uint32_t ic_idx = table_ic_index(key);
            LTableInlineCache &_ic = ex->ic[ic_idx];
            if (_ic.table_ver == ex->hash_version
                && _ic.entry_idx < ex->hash_size) {
                HashEntry &_e = ex->entries[_ic.entry_idx];
                if (_e.ktype != ValueType::Nil && _e.vtype != ValueType::Nil
                    && lvalue_eq_fast(LValue(_e.key, _e.ktype), key)) {
                    table_note_write(t, key.type == ValueType::String);
                    gc_barrier_table(L, t, val);
                    _e.val = val.val;
                    _e.vtype = val.type;
                    return;
                }
            }
        }
        gc_barrier_table(L, t, val);
        t->settable(key, val);
        return;
    }
    table_set(L, obj, key, val);
}

//------------------ table_op_amount: fused-op constant as LValue with int fidelity for integral doubles.
CLX_INLINE_HOT LValue table_op_amount(double amount) {
    if (amount >= -9007199254740992.0 && amount <= 9007199254740992.0
        && static_cast<double>(static_cast<int64_t>(amount)) == amount)
        return LValue(static_cast<int64_t>(amount));
    return LValue(amount);
}

//------------------ table_op_apply: fused-op arithmetic identical to clx add/sub/mul/div
CLX_INLINE_HOT LValue table_op_apply(LState *L, const LValue &a, const LValue &b, int op_kind) {
    if (op_kind == 0)
        return add(L, a, b);
    if (op_kind == 1)
        return sub(L, a, b);
    if (op_kind == 2)
        return mul(L, a, b);
    return div(L, a, b);
}

//------------------ Direct table arithmetic: t[k] = t[k] op amount
CLX_INLINE_HOT void table_op(LState *L, const LValue &obj, const LValue &key, double amount, int op_kind, bool nil_ok) {
    if (obj.type == ValueType::Table) {
        static_cast<LTable *>(obj.val.payload.ptr)->op_direct(L, obj, key, amount, op_kind, nil_ok);
        return;
    }
    LValue amt = table_op_amount(amount);
    table_set(L, obj, key, table_op_apply(L, table_get(L, obj, key), amt, op_kind));
}

CLX_INLINE_HOT void table_increment(
    LState *L, const LValue &obj, const LValue &key, double amount, bool nil_ok = false) {
    table_op(L, obj, key, amount, 0, nil_ok);
}

CLX_INLINE_HOT void table_decrement(
    LState *L, const LValue &obj, const LValue &key, double amount, bool nil_ok = false) {
    table_op(L, obj, key, amount, 1, nil_ok);
}

CLX_INLINE_HOT void table_multiply(
    LState *L, const LValue &obj, const LValue &key, double amount, bool nil_ok = false) {
    table_op(L, obj, key, amount, 2, nil_ok);
}

CLX_INLINE_HOT void table_divide(LState *L, const LValue &obj, const LValue &key, double amount, bool nil_ok = false) {
    table_op(L, obj, key, amount, 3, nil_ok);
}

MultiValue str_len(LState *, const LValue *, size_t);
MultiValue str_sub(LState *, const LValue *, size_t);
MultiValue str_reverse(LState *, const LValue *, size_t);
MultiValue str_lower(LState *, const LValue *, size_t);
MultiValue str_upper(LState *, const LValue *, size_t);
MultiValue str_rep(LState *, const LValue *, size_t);
MultiValue str_byte(LState *, const LValue *, size_t);
MultiValue str_char(LState *, const LValue *, size_t);
MultiValue str_dump(LState *, const LValue *, size_t);
MultiValue str_format(LState *, const LValue *, size_t);
MultiValue str_find(LState *, const LValue *, size_t);
MultiValue str_match(LState *, const LValue *, size_t);
MultiValue str_gmatch(LState *, const LValue *, size_t);
MultiValue str_gsub(LState *, const LValue *, size_t);
MultiValue str_pack(LState *, const LValue *, size_t);
MultiValue str_packsize(LState *, const LValue *, size_t);
MultiValue str_unpack(LState *, const LValue *, size_t);

//------------------ str_sub_fast: extract a positive in-range three-argument slice inline, else fall back to str_sub
CLX_INLINE_HOT MultiValue str_sub_fast(LState *L, const LValue *args, size_t count, const CallSite *cs) {
    if (count == 3 && args[0].type == ValueType::String
        && (args[1].type == ValueType::Int64 || args[1].type == ValueType::Double)
        && (args[2].type == ValueType::Int64 || args[2].type == ValueType::Double)) {
        int64_t start_i = 0;
        int64_t end_i = 0;
        if (to_integer(args[1], start_i) && to_integer(args[2], end_i)
            && start_i >= 1 && end_i >= start_i && static_cast<size_t>(end_i) <= args[0].string_len()) {
            RootRange rr(L, const_cast<LValue *>(args), count);
            return MultiValue(make_string_pooled(L, args[0].as_string() + static_cast<size_t>(start_i) - 1,
                static_cast<size_t>(end_i - start_i + 1)));
        }
    }
    return call_cfunc_rooted(L, str_sub, args, count, cs);
}

//------------------ array_key: the array slot a numeric key addresses, or 0 when it is not a positive integer
CLX_INLINE_HOT size_t array_key(double n) {
    if (!(n >= 1.0) || n >= 9007199254740992.0)
        return 0;
    size_t k = static_cast<size_t>(n);
    return (static_cast<double>(k) == n) ? k : 0;
}

//------------------ key_of: the table key a numeric value stands for — an integral value becomes the integer key
CLX_INLINE_HOT LValue key_of(double n) {
    int64_t i = 0;
    if (flt_to_integer(n, i))
        return LValue(i);
    return LValue(n);
}

//------------------ key_of_native: the same, but an Int64 flag keeps the exact int64 past 2^53
CLX_INLINE_HOT LValue key_of_native(double n, bool is_int, int64_t i) {
    if (is_int)
        return LValue(i);
    return key_of(n);
}

//------------------ sync_int_view: the double view of an int-flagged local must stay exact past 2^53
CLX_INLINE_HOT double sync_int_view(double d, int64_t exact, bool flag) {
    return flag ? static_cast<double>(exact) : d;
}

//------------------ presize_hint: element count from a loop bound; a descending limit presizes to zero and an
//------------------ absurd bound is capped, since a hint may not pay for storage the loop never fills
CLX_INLINE size_t presize_hint(double n) {
    constexpr double kMaxPresize = 16777216.0;
    if (!(n > 0.0))
        return 0;
    return (n > kMaxPresize) ? static_cast<size_t>(kMaxPresize) : static_cast<size_t>(n);
}

//------------------ package module (package.cpp); package_searchpath resolves module names against path templates
std::string package_searchpath(LState *L, const char *name, size_t name_len, const char *path, size_t path_len,
    const char *sep, size_t sep_len, const char *rep, size_t rep_len, std::string *tried);

MultiValue table_concat(LState *, const LValue *, size_t);
MultiValue table_insert(LState *, const LValue *, size_t);
MultiValue table_remove(LState *, const LValue *, size_t);
MultiValue table_sort(LState *, const LValue *, size_t);
MultiValue table_pack(LState *, const LValue *, size_t);
MultiValue table_unpack(LState *, const LValue *, size_t);
//------------------ vararg_expand: `...` of a named vararg table ("function f(...t)")
MultiValue vararg_expand(LState *, const LValue &);
MultiValue table_move(LState *, const LValue *, size_t);
MultiValue table_create(LState *, const LValue *, size_t);

//------------------ math module (math.cpp); extern for direct-call lowering via the builtin registry
MultiValue math_abs(LState *, const LValue *, size_t);
MultiValue math_acos(LState *, const LValue *, size_t);
MultiValue math_asin(LState *, const LValue *, size_t);
MultiValue math_atan(LState *, const LValue *, size_t);
MultiValue math_ceil(LState *, const LValue *, size_t);
MultiValue math_cos(LState *, const LValue *, size_t);
MultiValue math_deg(LState *, const LValue *, size_t);
MultiValue math_exp(LState *, const LValue *, size_t);
MultiValue math_floor(LState *, const LValue *, size_t);
MultiValue math_fmod(LState *, const LValue *, size_t);
MultiValue math_frexp(LState *, const LValue *, size_t);
MultiValue math_ldexp(LState *, const LValue *, size_t);
MultiValue math_log(LState *, const LValue *, size_t);
MultiValue math_max(LState *, const LValue *, size_t);
MultiValue math_min(LState *, const LValue *, size_t);
MultiValue math_modf(LState *, const LValue *, size_t);
MultiValue math_rad(LState *, const LValue *, size_t);
MultiValue math_random(LState *, const LValue *, size_t);
MultiValue math_randomseed(LState *, const LValue *, size_t);
MultiValue math_sin(LState *, const LValue *, size_t);
MultiValue math_sqrt(LState *, const LValue *, size_t);
MultiValue math_tan(LState *, const LValue *, size_t);
MultiValue math_tointeger(LState *, const LValue *, size_t);
MultiValue math_type(LState *, const LValue *, size_t);
MultiValue math_ult(LState *, const LValue *, size_t);

//------------------ os module (os.cpp); extern for direct-call lowering via the builtin registry
MultiValue os_clock(LState *, const LValue *, size_t);
MultiValue os_date(LState *, const LValue *, size_t);
MultiValue os_difftime(LState *, const LValue *, size_t);
MultiValue os_execute(LState *, const LValue *, size_t);
MultiValue os_exit(LState *, const LValue *, size_t);
MultiValue os_getenv(LState *, const LValue *, size_t);
MultiValue os_remove(LState *, const LValue *, size_t);
MultiValue os_rename(LState *, const LValue *, size_t);
MultiValue os_setlocale(LState *, const LValue *, size_t);
MultiValue os_time(LState *, const LValue *, size_t);
MultiValue os_tmpname(LState *, const LValue *, size_t);

void luastd_base(LState *L);
//------------------ luastd_base_*: per-function base registrars, so the linker strips unused base functions
void luastd_base_print(LState *L);
void luastd_base_require(LState *L);
void luastd_base_error(LState *L);
void luastd_base_assert(LState *L);
void luastd_base_tostring(LState *L);
void luastd_base_tonumber(LState *L);
void luastd_base_rawequal(LState *L);
void luastd_base_rawget(LState *L);
void luastd_base_rawset(LState *L);
void luastd_base_rawlen(LState *L);
void luastd_base_setmetatable(LState *L);
void luastd_base_getmetatable(LState *L);
void luastd_base_collectgarbage(LState *L);
void luastd_base_type(LState *L);
void luastd_base_pcall(LState *L);
void luastd_base_xpcall(LState *L);
void luastd_base_warn(LState *L);
void luastd_base_next(LState *L);
void luastd_base_pairs(LState *L);
void luastd_base_ipairs(LState *L);
void luastd_base_select(LState *L);
void luastd_package(LState *L);
void luastd_math(LState *L);
void luastd_coroutine(LState *L);
void luastd_string(LState *L);
void luastd_table(LState *L);
void luastd_os(LState *L);
void luastd_utf8(LState *L);
void luastd_io(LState *L);
void luastd_debug(LState *L);

//------------------ exec_result: stock luaL_execresult — wait status decoded into (ok, "exit"|"signal", code)
MultiValue exec_result(LState *L, int status);

//------------------ Gets a global variable
LValue get_global(LState *L, const char *name);
//------------------ Sets a global variable
void set_global(LState *L, const char *name, const LValue &val);

//------------------ Creates a new coroutine thread
LValue create_thread(LState *L, const LValue &func, double stack_size = 262144.0);
//------------------ Allocates a new userdata
LValue newuserdata(LState *L, size_t size);
//------------------ Resumes a coroutine
MultiValue resume(LState *L, const LValue &thread, const LValue *args, size_t count);
//------------------ Yields from a coroutine
MultiValue yield(LState *L, const LValue *args, size_t count);
//------------------ Closes a coroutine
MultiValue close_thread(LState *L, const LValue &thread);

//------------------ Opens CLX state
LState *open(int argc = 0, char *argv[] = nullptr);
//------------------ open_bare: opens a CLX state without registering any std library
LState *open_bare(int argc = 0, char *argv[] = nullptr);
//------------------ Opens all standard libraries
void openlibs(LState *L);
//------------------ Opens only the string library (--minimal)
void openlibs_minimal(LState *L);
//------------------ Closes CLX state
void close(LState *L);

//------------------ Sets lazy-initialized functions on a table
void set_lazy_funcs(LState *L, const LValue &table, const LazyReg *regs, size_t count);

}
