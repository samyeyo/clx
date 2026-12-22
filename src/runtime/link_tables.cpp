// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  link_tables.cpp · Link-selected environment table │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include "clx_runtime.h"
#include <cmath>
#include <cstring>

namespace clx {

//------------------ Link-time table component for scripts that only need the global environment: string keys, no array part, no shapes, no metatables, no weak/finalizer support.

const LTableShape clx_shape_root{};
thread_local ShapeTransitionCacheEntry shape_transition_cache[2048];

static uint64_t link_table_hash(const LValue &key) {
    const char *s = key.as_string();
    const size_t n = key.string_len();
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool link_table_key_eq(const LValue &key, const HashEntry &e) {
    if (e.ktype != ValueType::String)
        return false;
    LValue entry_key(e.key, e.ktype);
    const size_t n = key.string_len();
    return entry_key.string_len() == n && std::memcmp(entry_key.as_string(), key.as_string(), n) == 0;
}

static LTableExt *link_table_ext(LTable *t) {
    LTableExt *ex = t->ext;
    if (!ex) {
        ex = new LTableExt();
        std::memset(ex->inl_entries, 0, sizeof(ex->inl_entries));
        ex->entries = ex->inl_entries;
        ex->hash_size = static_cast<uint32_t>(LTABLE_INLINE_HASH);
        ex->hash_inline = 1;
        t->ext = ex;
    }
    return ex;
}

static void link_table_rehash(LTableExt *ex, size_t new_size) {
    HashEntry *entries = nullptr;
    uint64_t *bitmap = nullptr;
    table_alloc_hash(entries, bitmap, new_size);
    const size_t mask = new_size - 1;
    uint32_t count = 0;
    for (size_t i = 0; i < ex->hash_size; ++i) {
        const HashEntry &old = ex->entries[i];
        if (old.ktype != ValueType::String || old.vtype == ValueType::Nil)
            continue;
        LValue key(old.key, old.ktype);
        size_t idx = static_cast<size_t>(link_table_hash(key)) & mask;
        while (entries[idx].ktype != ValueType::Nil)
            idx = (idx + 1) & mask;
        entries[idx].key = old.key;
        entries[idx].val = old.val;
        entries[idx].ktype = old.ktype;
        entries[idx].vtype = old.vtype;
        ++count;
    }
    if (!ex->hash_inline)
        table_free_hash(ex->entries, ex->hash_bitmap);
    ex->entries = entries;
    ex->hash_bitmap = bitmap;
    ex->hash_size = static_cast<uint32_t>(new_size);
    ex->hash_count = count;
    ex->hash_inline = 0;
}

LTable::LTable()
    : array(nullptr)
    , array_types(nullptr)
    , array_size(0)
    , array_cap(0)
    , array_lim(0)
    , ext(nullptr)
    , shape(nullptr)
    , prop_version(0) {
    type = static_cast<uint8_t>(Table);
    marked = 0;
    next = nullptr;
}

LTable::~LTable() {
    if (ext) {
        if (!ext->hash_inline)
            table_free_hash(ext->entries, ext->hash_bitmap);
        delete ext;
        ext = nullptr;
    }
}

LValue LTable::gettable(const LValue &key) {
    if (key.type != ValueType::String || !ext || ext->hash_size == 0)
        return LValue();
    const size_t mask = ext->hash_size - 1;
    size_t idx = static_cast<size_t>(link_table_hash(key)) & mask;
    for (;;) {
        HashEntry &e = ext->entries[idx];
        if (e.ktype == ValueType::Nil)
            return LValue();
        if (link_table_key_eq(key, e))
            return e.vtype != ValueType::Nil ? LValue(e.val, e.vtype) : LValue();
        idx = (idx + 1) & mask;
    }
}

void LTable::settable(const LValue &key, const LValue &val) {
    if (key.type == ValueType::Double && std::isnan(key.val.payload.f64))
        throw_runtime_error("table index is NaN");
    if (key.type == ValueType::Nil)
        throw_runtime_error("table index is nil");
    if (key.type != ValueType::String) {
        if (val.type == ValueType::Nil)
            return;
        throw_runtime_error("linked table component only supports string keys");
    }
    LTableExt *ex = link_table_ext(this);
    if (static_cast<uint64_t>(ex->hash_count) * 2 >= ex->hash_size)
        link_table_rehash(ex, static_cast<size_t>(ex->hash_size) * 2);
    const size_t mask = ex->hash_size - 1;
    size_t idx = static_cast<size_t>(link_table_hash(key)) & mask;
    for (;;) {
        HashEntry &e = ex->entries[idx];
        if (e.ktype == ValueType::Nil) {
            if (val.type == ValueType::Nil)
                return;
            e.key = key.val;
            e.ktype = key.type;
            e.val = val.val;
            e.vtype = val.type;
            ex->hash_count++;
            return;
        }
        if (link_table_key_eq(key, e)) {
            e.val = val.val;
            e.vtype = val.type;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

LValue LTable::gettable_after_ic_miss(const LValue &key, uint32_t *out_hash_slot) {
    if (out_hash_slot)
        *out_hash_slot = 0;
    return gettable(key);
}

LValue LTable::get_value(LState *L, const LValue &key) {
    (void)L;
    return gettable(key);
}

void LTable::set_value(LState *L, const LValue &key, const LValue &val, LTableFieldSite *site) {
    (void)L;
    (void)site;
    settable(key, val);
}

LValue LTable::get_value_after_miss(LState *L, const LValue &key) {
    (void)L;
    return gettable(key);
}

LValue LTable::get_value_after_miss_cached(LState *L, const LValue &key, LTableExt *mex) {
    (void)L;
    (void)mex;
    return gettable(key);
}

void LTable::op_direct(LState *L, const LValue &obj, const LValue &key, double amount, int op_kind, bool nil_ok) {
    (void)L;
    (void)obj;
    (void)key;
    (void)amount;
    (void)op_kind;
    (void)nil_ok;
    throw_runtime_error("linked table component does not support table arithmetic");
}

bool LTable::shape_compact() {
    return false;
}

void LTable::materialize_props() {}

void LTable::presize_hash(size_t expected) {
    (void)expected;
}

void LTable::bind(const char *name, const LValue &val) {
    settable(LValue(name), val);
}

void LTable::bind(LState *L, const char *name, CFunctionType func) {
    LValue fn = L->create_closure(std::move(func));
    settable(LValue(L->intern_string(name)), fn);
}

void LTable::bind_all(LState *L, std::initializer_list<LReg> funcs) {
    for (const LReg &reg : funcs)
        bind(L, reg.name, reg.func);
}

const LTableShape *table_shape_add(const LTableShape *parent, const LValue &key) {
    (void)parent;
    (void)key;
    return nullptr;
}

bool table_shape_key_eq(const LTableShape *shape, const LValue &key) {
    (void)shape;
    (void)key;
    return false;
}

LTableExt *tbl_alloc_ext_slow(size_t) {
    return new LTableExt();
}

void table_ext_reset_reuse(LTableExt *ex, bool reset_meta) {
    (void)ex;
    (void)reset_meta;
}

LValue table_get_slow(LState *L, const LValue &obj, const LValue &key, LTableFieldSite *site) {
    (void)site;
    if (obj.type != ValueType::Table)
        throw_index_error(L, obj);
    return static_cast<LTable *>(obj.as_pointer())->gettable(key);
}

}
