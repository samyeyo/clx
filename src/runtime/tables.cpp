// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  tables.cpp · LTable core implementation    │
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
#include <unordered_map>
#include <vector>

namespace clx {

//------------------ Shape registry: immutable shapes shared across tables, kept for the process life so a per-site cache can hold a raw shape pointer. A cap bounds memory for programs that create unlimited distinct field names; those tables fall back to the hash.
namespace {
static constexpr size_t kMaxTableShapes = 65536;

struct ShapeMapKey {
    const LTableShape *parent;
    std::string text;
    bool operator==(const ShapeMapKey &o) const { return parent == o.parent && text == o.text; }
};

struct ShapeMapKeyHash {
    size_t operator()(const ShapeMapKey &k) const {
        uint64_t h = k.text.size() <= 8 ? swar_hash_8(k.text.data(), k.text.size())
                                        : wyhash_str(k.text.data(), k.text.size());
        h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k.parent)) * 0x9E3779B97F4A7C15ULL;
        return static_cast<size_t>(wyhash64(h));
    }
};

struct ShapeRegistry {
    std::mutex mu;
    std::unordered_map<ShapeMapKey, LTableShape *, ShapeMapKeyHash> map;
    std::vector<LTableShape *> owned;
};

//------------------ shape_registry: heap-owned singleton, so process exit never destroys shapes tables use
static ShapeRegistry &shape_registry() {
    static ShapeRegistry *r = new ShapeRegistry();
    return *r;
}

//------------------ shape_make_key: the canonical key LValue of a shape, with a static string header for long keys
static LValue shape_make_key(const char *text, size_t len) {
    if (len <= 6)
        return LValue::istr(text, static_cast<uint32_t>(len));
    //------------------ pad the key storage so short-string compare can read whole words safely
    char *mem = static_cast<char *>(std::malloc(16 + len + 16));
    if (!mem)
        throw std::bad_alloc();
    uint64_t h = len <= 8 ? swar_hash_8(text, len) : wyhash_str(text, len);
    uint32_t hash32 = static_cast<uint32_t>(h);
    uint32_t len32 = static_cast<uint32_t>(len);
    uint32_t mark = CLX_STRING_MARK_STATIC;
    uint32_t flags = 0;
    std::memcpy(mem, &hash32, 4);
    std::memcpy(mem + 4, &mark, 4);
    std::memcpy(mem + 8, &len32, 4);
    std::memcpy(mem + 12, &flags, 4);
    std::memcpy(mem + 16, text, len);
    mem[16 + len] = '\0';
    return LValue(static_cast<const char *>(mem + 16));
}
}

//------------------ clx_shape_root: the empty shape all fresh tables start with
const LTableShape clx_shape_root{};

static CLX_INLINE_HOT void table_bloom_add(LTableExt *ex, uint64_t h) {
    ex->string_key_bloom |= 1ULL << (h & 63);
    ex->string_key_bloom2 |= 1ULL << ((h >> 6) & 63);
    ex->string_key_bloom3 |= 1ULL << ((h >> 12) & 63);
}

static CLX_INLINE_HOT void table_bloom_clear_absent(LTableExt *ex, uint64_t h) {
    ex->absent_bloom &= ~(1ULL << (h & 63));
    ex->absent_bloom2 &= ~(1ULL << ((h >> 6) & 63));
    ex->absent_bloom3 &= ~(1ULL << ((h >> 12) & 63));
}

//------------------ shape_transition_cache: thread-local open-addressed shortcut for the shape registry
thread_local ShapeTransitionCacheEntry shape_transition_cache[2048];

//------------------ table_ext_clear_lookup_state: clear the caches a new table life must not inherit
static void table_ext_clear_lookup_state(LTableExt *ex, bool reset_meta) {
    ex->newindex_absent = 0;
    ex->newindex_ver = 0;
    ex->string_key_bloom = 0;
    ex->string_key_bloom2 = 0;
    ex->string_key_bloom3 = 0;
    ex->absent_bloom = 0;
    ex->absent_bloom2 = 0;
    ex->absent_bloom3 = 0;
    if (reset_meta) {
        ex->ext_id = 0;
        ex->index_kind = 0;
        ex->index_table = nullptr;
        ex->chain_node = 0;
        if (ex->mcache) {
            for (int i = 0; i < LTABLE_METHOD_CACHE; ++i)
                ex->mcache[i].where = 0;
        }
    }
}

//------------------ table_ext_reset_reuse: clear one table life's hash and lookup caches before a recycled owner reuses it
void table_ext_reset_reuse(LTableExt *ex, bool reset_meta) {
    HashEntry *entries = ex->entries;
    const uint32_t old_tombs = ex->hash_tombs;
    const uint32_t old_hsize = ex->hash_size;
    if (!entries) {
        ex->hash_size = 0;
        ex->hash_stale_cap = 0;
    }
    ex->hash_count = 0;
    ex->hash_tombs = 0;
    ex->hash_version++;
    table_ext_clear_lookup_state(ex, reset_meta);
    if (entries) {
        if (old_tombs == 0 && ex->hash_bitmap) {
            if (old_hsize)
                ex->hash_stale_cap = static_cast<uint32_t>(ex->hash_inline ? LTABLE_INLINE_HASH : old_hsize);
            ex->hash_size = 0;
        } else {
            const size_t clear_n = ex->hash_inline ? LTABLE_INLINE_HASH : ex->hash_size;
            for (size_t i = 0; i < clear_n; ++i) {
                entries[i].key.payload.u64 = HASH_EMPTY;
                entries[i].ktype = ValueType::Nil;
                entries[i].vtype = ValueType::Nil;
            }
            if (ex->hash_bitmap)
                std::memset(ex->hash_bitmap, 0, ((clear_n + 63) / 64) * sizeof(uint64_t));
            ex->hash_stale_cap = 0;
        }
    }
}

//------------------ tbl_alloc_ext_slow: take a detached ext from the state free list (or allocate one) and reset every per-table-life field; a recycled hash block stays allocated and is cleared lazily
LTableExt *tbl_alloc_ext_slow(size_t hash_capacity) {
    LState *L = clx_current_L;
    LTableExt *ex = nullptr;
    if (L && L->free_exts) {
        ex = L->free_exts;
        L->free_exts = ex->free_next;
        if (L->free_exts)
            __builtin_prefetch(L->free_exts, 1, 3);
    } else {
        ex = new LTableExt();
    }
    if (ex->entries && !ex->hash_inline && hash_capacity <= LTABLE_INLINE_HASH) {
        table_free_hash(ex->entries, ex->hash_bitmap);
        ex->hash_size = 0;
        ex->hash_stale_cap = 0;
    }
    HashEntry *entries = ex->entries;
    if (entries) {
        const uint32_t cap = static_cast<uint32_t>(ex->hash_inline ? LTABLE_INLINE_HASH
                                                                 : (ex->hash_size ? ex->hash_size : ex->hash_stale_cap));
        if (cap && (ex->hash_tombs != 0 || !ex->hash_bitmap)) {
            for (uint32_t i = 0; i < cap; ++i) {
                entries[i].key.payload.u64 = HASH_EMPTY;
                entries[i].ktype = ValueType::Nil;
                entries[i].vtype = ValueType::Nil;
            }
            if (ex->hash_bitmap)
                std::memset(ex->hash_bitmap, 0, ((cap + 63) / 64) * sizeof(uint64_t));
        }
        ex->hash_size = 0;
        ex->hash_stale_cap = cap;
    }
    ex->hash_count = 0;
    ex->hash_tombs = 0;
    ex->hash_version++;
    table_ext_clear_lookup_state(ex, true);
    ex->weak_mode = 0;
    ex->weak_stamp = 0;
    ex->weak_meta = nullptr;
    ex->vm_origin = -1;
    ex->vm_dirty = 0;
    ex->meta_next = nullptr;
    ex->meta_prev = nullptr;
    ex->free_next = nullptr;
    ex->props = LTableProps{};
    if (L) {
        size_t bytes = sizeof(LTableExt);
        if (entries && !ex->hash_inline && ex->hash_stale_cap) {
            const size_t cap = ex->hash_stale_cap;
            bytes += cap * sizeof(HashEntry) + ((cap + 63) / 64) * sizeof(uint64_t);
        }
        L->account_delta(0, bytes);
    }
    return ex;
}

//------------------ table_shape_add: intern child shape (parent + one new key), or null at the cap
const LTableShape *table_shape_add(const LTableShape *parent, const LValue &key) {
    if (!parent || parent->slot_count >= static_cast<uint32_t>(LTABLE_PROP_SLOTS))
        return nullptr;
    if (const LTableShape *cached = table_shape_transition_find(parent, key))
        return cached;
    const uint64_t kp = key.val.payload.u64;
    const uint32_t kh = static_cast<uint32_t>(lvalue_hash(key));
    const char *text = key.as_string();
    size_t len = key.type == ValueType::String ? key.string_len() : 0;
    ShapeRegistry &reg = shape_registry();
    ShapeMapKey lookup{parent, std::string(text ? text : "", len)};
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.map.find(lookup);
    if (it != reg.map.end()) {
        table_shape_transition_insert(parent, kp, it->second);
        return it->second;
    }
    if (reg.owned.size() >= kMaxTableShapes)
        return nullptr;
    LTableShape *s = new LTableShape();
    s->parent = parent;
    s->key = shape_make_key(lookup.text.data(), lookup.text.size());
    const uint32_t pcount = parent->slot_count;
    for (uint32_t pi = 0; pi < pcount; ++pi)
        s->slot_keys[pi] = parent->slot_keys[pi];
    s->slot_keys[pcount] = s->key;
    s->slot = pcount;
    s->slot_count = pcount + 1;
    s->hash = kh;
    s->bloom = parent->bloom | (1ULL << (kh & 63));
    s->bloom2 = parent->bloom2 | (1ULL << ((kh >> 6) & 63));
    reg.owned.push_back(s);
    reg.map.emplace(std::move(lookup), s);
    table_shape_transition_insert(parent, kp, s);
    return s;
}

//------------------ table_shape_key_eq: compare a shape node's string key with a lookup key whose hash matched
bool table_shape_key_eq(const LTableShape *shape, const LValue &key) {
    if (key.type != ValueType::String)
        return lvalue_eq_fast(shape->key, key);
    uint32_t klen = key.string_len();
    const LValue &sk = shape->key;
    if (sk.string_len() != klen)
        return false;
    if (klen == 0)
        return true;
    const char *sc = sk.as_string();
    const char *kc = key.as_string();
    if (klen <= 8) {
        uint64_t x, y;
        std::memcpy(&x, sc, 8);
        std::memcpy(&y, kc, 8);
        uint64_t m = (klen == 8) ? ~0ULL : ((1ULL << (klen * 8)) - 1);
        return ((x ^ y) & m) == 0;
    }
    if (klen <= 16) {
        uint64_t x0, y0, x1, y1;
        std::memcpy(&x0, sc, 8);
        std::memcpy(&y0, kc, 8);
        std::memcpy(&x1, sc + klen - 8, 8);
        std::memcpy(&y1, kc + klen - 8, 8);
        return ((x0 ^ y0) | (x1 ^ y1)) == 0;
    }
    if (klen <= 32) {
        uint64_t x0, y0, x1, y1;
        std::memcpy(&x0, sc, 8);
        std::memcpy(&y0, kc, 8);
        std::memcpy(&x1, sc + 8, 8);
        std::memcpy(&y1, kc + 8, 8);
        if ((x0 ^ y0) | (x1 ^ y1))
            return false;
        std::memcpy(&x0, sc + klen - 16, 8);
        std::memcpy(&y0, kc + klen - 16, 8);
        std::memcpy(&x1, sc + klen - 8, 8);
        std::memcpy(&y1, kc + klen - 8, 8);
        return ((x0 ^ y0) | (x1 ^ y1)) == 0;
    }
    return std::memcmp(sc, kc, klen) == 0;
}

//------------------ next_pow2: rounds n up to the next power of two (hash sizing)
static CLX_INLINE_COLD size_t next_pow2(size_t n) {
    if (n < LTABLE_INLINE_HASH)
        return LTABLE_INLINE_HASH;
    n--;
    n |= n >> 1;
    n |= n >> 2;
    n |= n >> 4;
    n |= n >> 8;
    n |= n >> 16;
    n |= n >> 32;
    return n + 1;
}

//--------- Slow Path (hash table lookup and metamethods)
LValue table_get_slow(LState *L, const LValue &obj, const LValue &key, LTableFieldSite *site) {
    LTable *mt = nullptr;
    LValue direct;

    if (obj.type == ValueType::Table) {
        LTable *t = static_cast<LTable *>(obj.as_pointer());
        if (key.type == ValueType::Int64) {
            int64_t idx = key.val.payload.i64;
            if ((static_cast<uint64_t>(idx) - 1) < t->array_size) {
                direct = LValue(t->array[idx - 1], t->array_types[idx - 1]);
            }
        } else if (key.type == ValueType::Double) {
            double d = key.val.payload.f64;
            int64_t idx = static_cast<int64_t>(d);
            if (d == static_cast<double>(idx) && (static_cast<uint64_t>(idx) - 1) < t->array_size) {
                direct = LValue(t->array[idx - 1], t->array_types[idx - 1]);
            }
        }
        if (direct.type == ValueType::Nil) {
            if (t->shape && key.type == ValueType::String)
                return t->get_value_after_miss(L, key);
            uint32_t hslot = 0;
            LValue own = t->gettable_after_ic_miss(key, site ? &hslot : nullptr);
            if (own.type != ValueType::Nil) {
                if (site && key.type == ValueType::String && !t->shape && t->ext && t->ext->hash_size) {
                    site->hash_size = t->ext->hash_size;
                    site->hash_slot = hslot;
                }
                return own;
            }
            return t->get_value_after_miss(L, key);
        }
        return direct;
    } else if (obj.type == ValueType::UserData) {
        LUserdata *ud = static_cast<LUserdata *>(obj.as_pointer());
        mt = ud->metatable;
    } else if (obj.type == ValueType::String) {
        mt = L->string_metatable;
    } else {
        //------------------ numbers, booleans and nil can carry a type metatable (debug.setmetatable)
        mt = L->type_metatables[type_meta_index(obj.type)];
        if (!mt)
            throw_index_error(L, obj);
    }

    //------------------ stock follows a chain of __index tables at most MAXTAGLOOP times and reports a loop
    LValue cur = obj;
    for (int loop = 0; loop < 2000; ++loop) {
        if (!mt)
            return LValue();
        LValue index = tbl_index_of(L, mt);
        if (index.type == ValueType::Nil)
            return LValue();
        if (index.type == ValueType::Function) {
            LValue args[2] = { cur, key };
            static constexpr CallSite index_site = { "__index", 0, false, false };
            MultiValue mv = call_function_rooted(L, index, args, 2, &index_site);
            return mv.count > 0 ? mv[0] : LValue();
        }
        if (index.type != ValueType::Table)
            return LValue();
        LTable *next = static_cast<LTable *>(index.as_pointer());
        LValue direct2 = next->get_value(L, key);
        if (direct2.type != ValueType::Nil)
            return direct2;
        cur = index;
        mt = tbl_metatable(next);
    }
    throw_runtime_error(file_line_prefix(L) + "'__index' chain too long; possible loop");
}

//------------------ LTable::LTable — table constructor
LTable::LTable()
    : array(nullptr)
    , array_types(nullptr)
    , array_size(0)
    , array_cap(0)
    , array_lim(0)
    , ext(nullptr)
    , shape(table_shape_root())
    , prop_version(0) {
    type = static_cast<uint8_t>(Table);
    marked = 0;
    next = nullptr;
}

//------------------ LTable::~LTable — table destructor
LTable::~LTable() {
    if (ext) {
        if (!(flags & LFLAG_ARENA) && !ext->hash_inline)
            table_free_hash(ext->entries, ext->hash_bitmap);
        delete ext;
        ext = nullptr;
    }
    if (!(flags & LFLAG_ARENA))
        table_free_array(array, array_types, small_array);}

//------------------ table_hash_restore: clear a recycled ext's stale entries and hand back its old capacity
static void table_hash_restore(LTableExt *ex) {
    const size_t cap = ex->hash_stale_cap;
    ex->hash_stale_cap = 0;
    HashEntry *entries = ex->entries;
    if (cap <= LTABLE_INLINE_HASH) {
        for (size_t i = 0; i < cap; ++i) {
            entries[i].key.payload.u64 = HASH_EMPTY;
            entries[i].ktype = ValueType::Nil;
            entries[i].vtype = ValueType::Nil;
        }
        if (ex->hash_bitmap)
            std::memset(ex->hash_bitmap, 0, sizeof(uint64_t));
    } else if (ex->hash_bitmap) {
        const size_t words = (cap + 63) / 64;
        for (size_t w = 0; w < words; ++w) {
            uint64_t bits = ex->hash_bitmap[w];
            while (bits) {
                const size_t idx = w * 64 + static_cast<size_t>(clx_ctzll(bits));
                bits &= bits - 1;
                if (idx < cap) {
                    entries[idx].key.payload.u64 = HASH_EMPTY;
                    entries[idx].ktype = ValueType::Nil;
                    entries[idx].vtype = ValueType::Nil;
                }
            }
            ex->hash_bitmap[w] = 0;
        }
    } else {
        for (size_t i = 0; i < cap; ++i) {
            entries[i].key.payload.u64 = HASH_EMPTY;
            entries[i].ktype = ValueType::Nil;
            entries[i].vtype = ValueType::Nil;
        }
    }
    ex->hash_size = static_cast<uint32_t>(cap);
    ex->hash_count = 0;
    ex->hash_tombs = 0;
}

//------------------ LTable::resize_hash — allocate/rehash to new_size (power of 2)
void LTable::resize_hash(size_t new_size) {
    new_size = next_pow2(new_size);

    LTableExt *ex = tbl_ensure_ext(this, new_size);
    if (ex->hash_stale_cap) {
        const size_t hb_before = table_heap_bytes(this);
        table_hash_restore(ex);
        if (new_size <= ex->hash_size) {
            if (clx_current_L)
                clx_current_L->account_delta(hb_before, table_heap_bytes(this));
            return;
        }
    }
    const size_t hb_before = table_heap_bytes(this);

    HashEntry *old_entries = ex->entries;
    const uint64_t *old_bm = ex->hash_bitmap;
    const size_t old_size = ex->hash_size;
    const bool old_inline = ex->hash_inline != 0;
    const bool old_arena = (flags & LFLAG_ARENA) != 0;
    const bool want_inline = (new_size <= LTABLE_INLINE_HASH);
    HashEntry inl_snapshot[LTABLE_INLINE_HASH];
    if (old_inline && want_inline && old_size > 0) {
        std::memcpy(inl_snapshot, ex->inl_entries, old_size * sizeof(HashEntry));
        old_entries = inl_snapshot;
    }

    HashEntry *new_entries = nullptr;
    uint64_t *new_bitmap = nullptr;
    if (want_inline) {
        std::memset(ex->inl_entries, 0, sizeof(ex->inl_entries));
        ex->inl_bitmap = 0;
        new_entries = ex->inl_entries;
        new_bitmap = &ex->inl_bitmap;
        ex->hash_inline = 1;
    } else {
        table_alloc_hash(new_entries, new_bitmap, new_size);
        ex->hash_inline = 0;
    }

    uint32_t mask = static_cast<uint32_t>(new_size - 1);
    if (old_entries) {
        const uint64_t *bm = old_inline ? nullptr : old_bm;
        for (size_t i = 0; i < old_size; ++i) {
            if (bm && !(bm[i >> 6] & (1ULL << (i & 63))))
                continue;
            if (old_entries[i].ktype == Nil || old_entries[i].vtype == Nil)
                continue;
            const uint64_t hh = lvalue_hash(LValue(old_entries[i].key, old_entries[i].ktype));
            uint64_t h = hh & mask;
            while (new_bitmap[h >> 6] & (1ULL << (h & 63)))
                h = (h + 1) & mask;
            new_entries[h].key = old_entries[i].key;
            new_entries[h].ktype = old_entries[i].ktype;
            new_entries[h].val = old_entries[i].val;
            new_entries[h].vtype = old_entries[i].vtype;
            new_bitmap[h / 64] |= (1ULL << (h % 64));
            if (old_entries[i].ktype == ValueType::String)
                table_bloom_add(ex, hh);
        }
    }
    if (old_entries && old_entries != inl_snapshot && !old_inline && !old_arena)
        std::free(old_entries);

    flags &= ~LFLAG_ARENA;
    ex->entries = new_entries;
    ex->hash_size = new_size;
    ex->hash_tombs = 0;
    ex->hash_bitmap = new_bitmap;
    //------------------ sole structural invalidator of the inline cache: rehashing relocates entries
    ex->hash_version++;
    if (clx_current_L)
        clx_current_L->account_delta(hb_before, table_heap_bytes(this));
}

//------------------ LTable::presize_hash - pre-allocate hash storage at 1/2 load for `expected` entries.
void LTable::presize_hash(size_t expected) {
    if (expected == 0)
        return;
    if (expected <= static_cast<size_t>(LTABLE_PROP_SLOTS))
        return;
    size_t need = next_pow2(expected * 2);
    if (!ext || !ext->entries || ext->hash_size < need)
        resize_hash(need);
}

//------------------ LTable::shape_compact - rebuild dense slots without deleted holes, or report false if full
bool LTable::shape_compact() {
    const LTableShape *sh = shape;
    if (!sh || sh->slot_count == 0)
        return false;
    LTableProps *pv = table_props_existing(this);
    if (!pv)
        return false;
    LValue keys[LTABLE_PROP_SLOTS];
    LValue vals[LTABLE_PROP_SLOTS];
    uint32_t live = 0;
    for (uint32_t s = 0; s < sh->slot_count && s < static_cast<uint32_t>(LTABLE_PROP_SLOTS); ++s) {
        if (pv->types[s] != Nil) {
            keys[live] = table_shape_key_at(sh, s);
            vals[live] = prop_value(pv, s);
            ++live;
        }
    }
    if (live == sh->slot_count)
        return false;
    const LTableShape *ns = table_shape_root();
    for (uint32_t i = 0; i < live; ++i) {
        ns = table_shape_add_fast(ns, keys[i]);
        if (!ns)
            return false;
    }
    std::memset(pv->types, 0, LTABLE_PROP_SLOTS * sizeof(ValueType));
    for (uint32_t i = 0; i < live; ++i) {
        pv->vals[i] = vals[i].val.payload;
        pv->types[i] = vals[i].type;
    }
    shape = ns;
    table_note_write(this);
    return true;
}

//------------------ LTable::materialize_props - move dense fields into the hash before weak tracking or fallback
void LTable::materialize_props() {
    const LTableShape *sh = shape;
    LTableProps *pv = table_props_existing(this);
    uint32_t n = (sh && pv) ? sh->slot_count : 0;
    LValue keys[LTABLE_PROP_SLOTS];
    LValue vals[LTABLE_PROP_SLOTS];
    for (uint32_t s = 0; s < n; ++s) {
        if (pv->types[s] != Nil) {
            keys[s] = table_shape_key_at(sh, s);
            vals[s] = prop_value(pv, s);
        }
    }
    for (uint32_t s = 0; s < n; ++s) {
        pv->vals[s].u64 = 0;
        pv->types[s] = Nil;
    }
    shape = nullptr;
    if (n == 0)
        return;
    for (uint32_t s = 0; s < n; ++s) {
        if (vals[s].type != Nil)
            settable(keys[s], vals[s]);
    }
}

//------------------ LTable::gettable — get value by key
LValue LTable::gettable(const LValue &key) {
    if (key.type == Int64) {
        int64_t idx = key.as_integer();
        if ((static_cast<uint64_t>(idx) - 1) < array_size)
            return LValue(array[idx - 1], array_types[idx - 1]);
    } else if (key.type == Double) {
        double d = key.as_number();
        int64_t idx = static_cast<int64_t>(d);
        if (d == static_cast<double>(idx) && (static_cast<uint64_t>(idx) - 1) < array_size)
            return LValue(array[idx - 1], array_types[idx - 1]);
    }
    if (key.type == ValueType::String) {
        const LTableShape *sh = shape;
        if (sh) {
            uint32_t slot = table_shape_find(sh, key);
            if (slot != LTABLE_PROP_MISS) {
                const LTableProps *pv = table_props_ro(this);
                if (pv && pv->types[slot] != Nil)
                    return prop_value(pv, slot);
            }
            return LValue();
        }
    }
    LTableExt *ex = ext;
    if (!ex || ex->hash_size == 0)
        return LValue();
    uint32_t ic_idx = table_ic_index(key);
    auto &_ic = ex->ic[ic_idx];
    if (_ic.table_ver == ex->hash_version && _ic.entry_idx < ex->hash_size) {
        HashEntry &_e = ex->entries[_ic.entry_idx];
        //------------------ a tombstone (deleted key) holds no value: report the miss so the caller keeps
        //------------------ probing and, for a metatabled table, still reaches __index
        if (_e.ktype != Nil && _e.vtype != Nil && lvalue_eq_fast(LValue(_e.key, _e.ktype), key))
            return LValue(_e.val, _e.vtype);
    }
    uint32_t mask = static_cast<uint32_t>(ex->hash_size - 1);
    uint64_t h = lvalue_hash(key) & mask;
    for (;;) {
        HashEntry &e = ex->entries[h];
        if (e.ktype == Nil) {
            if (e.key.payload.u64 == HASH_EMPTY)
                return LValue();
        } else if (lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
            //------------------ only a live entry is worth caching: a deleted key's slot would make every
            //------------------ later read take the cached-hit branch only to reject it again
            if (e.vtype != Nil) {
                _ic.entry_idx = static_cast<uint32_t>(h);
                _ic.table_ver = ex->hash_version;
            }
            return LValue(e.val, e.vtype);
        }
        h = (h + 1) & mask;
    }
}

//------------------ LTable::gettable_after_ic_miss — the caller's inline-cache probe missed, so start at the hash (the caller already checked the array part and the dense shape)
LValue LTable::gettable_after_ic_miss(const LValue &key, uint32_t *out_hash_slot) {
    LTableExt *ex = ext;
    if (!ex || ex->hash_size == 0)
        return LValue();
    uint32_t mask = static_cast<uint32_t>(ex->hash_size - 1);
    uint64_t h = lvalue_hash(key) & mask;
    for (;;) {
        HashEntry &e = ex->entries[h];
        if (e.ktype == Nil) {
            if (e.key.payload.u64 == HASH_EMPTY)
                return LValue();
        } else if (lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
            if (e.vtype != Nil) {
                uint32_t ic_idx = table_ic_index(key);
                LTableInlineCache &_ic = ex->ic[ic_idx];
                _ic.entry_idx = static_cast<uint32_t>(h);
                _ic.table_ver = ex->hash_version;
            }
            if (out_hash_slot)
                *out_hash_slot = static_cast<uint32_t>(h);
            return LValue(e.val, e.vtype);
        }
        h = (h + 1) & mask;
    }
}

//------------------ store_error_prefix: the caller's file:line prefix for a rejected table key, empty when none
static std::string store_error_prefix() {
    return clx_current_L ? file_line_prefix(clx_current_L) : std::string();
}

//------------------ table_start_small_array: first array write on an empty table uses the inline two-slot buffer
static bool table_start_small_array(LTable *t, const LValue &val) {
    if (t->array_cap != 0)
        return false;
    if (t->ext && t->ext->hash_count != 0)
        return false;
    t->array = t->small_array;
    t->array_types = t->small_array_types;
    t->array_cap = 2;
    t->small_array[0] = val.val;
    t->small_array_types[0] = val.type;
    t->small_array[1] = TValue();
    t->small_array_types[1] = Nil;
    t->array_size = 1;
    t->flags |= LFLAG_SMALL_DYNAMIC;
    table_hint_on_array_write(t, 0, val.type);
    return true;
}

//------------------ table_grow_small_dynamic: a sparse write up to index 8 moves the two-slot buffer to the old eight-slot capacity, keeping the same array/hash split
static void table_grow_small_dynamic(LTable *t) {
    const size_t hb_grow = table_heap_bytes(t);
    TValue *new_arr = nullptr;
    ValueType *new_types = nullptr;
    table_alloc_array(new_arr, new_types, 8);
    std::memcpy(new_arr, t->array, 2 * sizeof(TValue));
    std::memcpy(new_types, t->array_types, 2 * sizeof(ValueType));
    t->array = new_arr;
    t->array_types = new_types;
    t->array_cap = 8;
    t->flags &= ~(LFLAG_SMALL_DYNAMIC | LFLAG_ARENA);
    if (clx_current_L)
        clx_current_L->account_delta(hb_grow, table_heap_bytes(t));
}

//------------------ table_write_sparse_small_dynamic: a sparse write up to index 8 on a table whose array still sits in the inline buffer moves it to the old eight-slot array before the write
static void table_write_sparse_small_dynamic(LTable *t, int64_t idx, const LValue &val) {
    table_grow_small_dynamic(t);
    const size_t i0 = static_cast<size_t>(idx) - 1;
    if (i0 > t->array_size)
        table_fill_gap(t, t->array_size, i0);
    t->array[i0] = val.val;
    t->array_types[i0] = val.type;
    if (i0 + 1 > t->array_size)
        t->array_size = i0 + 1;
    table_hint_on_array_write(t, i0, val.type);
}

//------------------ table_append_contiguous: write the element at index array_size + 1, growing the array and pulling matching integer keys out of the hash into their new array slots
static void table_append_contiguous(LTable *t, int64_t idx, const LValue &val) {
    if (table_start_small_array(t, val))
        return;
    size_t new_cap = (t->array_cap == 0 || (t->flags & LFLAG_SMALL_DYNAMIC)) ? 8 : t->array_cap * 2;
    const size_t hb_grow = table_heap_bytes(t);
    TValue *new_arr = nullptr;
    ValueType *new_types = nullptr;
    table_alloc_array(new_arr, new_types, new_cap);
    if (t->array_cap) {
        std::memcpy(new_arr, t->array, t->array_cap * sizeof(TValue));
        std::memcpy(new_types, t->array_types, t->array_cap * sizeof(ValueType));
    }
    if (!(t->flags & LFLAG_ARENA))
        table_free_array(t->array, t->array_types, t->small_array);
    t->flags &= ~(LFLAG_ARENA | LFLAG_SMALL_DYNAMIC);
    t->array = new_arr;
    t->array_types = new_types;
    t->array[t->array_size] = val.val;
    t->array_types[t->array_size] = val.type;
    t->array_size++;
    table_hint_on_array_write(t, t->array_size - 1, val.type);
    t->array_cap = new_cap;
    if (clx_current_L)
        clx_current_L->account_delta(hb_grow, table_heap_bytes(t));
    LTableExt *ex = t->ext;
    if (!ex || ex->hash_size == 0)
        return;
    bool stale_ic = false;
    for (size_t i = 0; i < ex->hash_size; ++i) {
        if (ex->entries[i].ktype == Nil || ex->entries[i].vtype == Nil)
            continue;
        LValue kv(ex->entries[i].key, ex->entries[i].ktype);
        int64_t hidx = -1;
        if (kv.type == Int64)
            hidx = kv.as_integer();
        else if (kv.type == Double) {
            double d = kv.as_number();
            int64_t ni = static_cast<int64_t>(d);
            if (d == static_cast<double>(ni))
                hidx = ni;
        }
        if (hidx <= 0 || static_cast<uint64_t>(hidx - 1) >= new_cap)
            continue;
        if (hidx > idx) {
            for (size_t j = t->array_size; j + 1 < static_cast<size_t>(hidx); ++j) {
                t->array[j] = TValue();
                t->array_types[j] = Nil;
            }
            t->array[hidx - 1] = ex->entries[i].val;
            t->array_types[hidx - 1] = ex->entries[i].vtype;
            if (static_cast<size_t>(hidx) > t->array_size)
                t->array_size = static_cast<size_t>(hidx);
        }
        ex->entries[i].key.payload.u64 = tombstone_payload(LValue(ex->entries[i].key, ex->entries[i].ktype));
        ex->entries[i].ktype = Nil;
        ex->entries[i].val = TValue();
        ex->entries[i].vtype = Nil;
        ex->hash_count--;
        ex->hash_tombs++;
        if (ex->hash_bitmap)
            ex->hash_bitmap[i / 64] &= ~(1ULL << (i % 64));
        stale_ic = true;
    }
    if (stale_ic)
        ex->hash_version++;
}

//------------------ LTable::settable — set value by key
void LTable::settable(const LValue &key, const LValue &val) {
    table_note_write(this, key.type == ValueType::String);
    //------------------ stock luaV_finishset rejects a NaN key; otherwise it would create an unreachable entry
    if (key.type == Double && std::isnan(key.val.payload.f64))
        throw_runtime_error(store_error_prefix() + "table index is NaN");
    //------------------ a nil key is refused the same way stock refuses it
    if (key.type == Nil)
        throw_runtime_error(store_error_prefix() + "table index is nil");
    if (clx_current_L) {
        gc_barrier_table(clx_current_L, this, val);
        if (key.is_gc_obj())
            gc_barrier_table(clx_current_L, this, key);
    }

    if (key.type == ValueType::String && shape && !(flags & LFLAG_WEAK)) {
        uint32_t slot = table_shape_find(shape, key);
        if (slot != LTABLE_PROP_MISS) {
            LTableProps *pv = table_props_mut(this);
            ValueType old = pv->types[slot];
            pv->vals[slot].u64 = val.type == Nil ? 0 : val.val.payload.u64;
            pv->types[slot] = val.type;
            if (old == Nil && val.type != Nil)
                prop_version++;
            return;
        }
        if (val.type != Nil) {
            if (shape->slot_count >= static_cast<uint32_t>(LTABLE_PROP_SLOTS))
                shape_compact();
            const LTableShape *ns = table_shape_add_fast(shape, key);
            if (ns) {
                LTableProps *pv = table_props_mut(this);
                shape = ns;
                pv->vals[ns->slot].u64 = val.val.payload.u64;
                pv->types[ns->slot] = val.type;
                prop_version++;
                return;
            }
            materialize_props();
        } else {
            return;
        }
    }

    if (key.type == Int64) {
        int64_t idx = key.as_integer();
        if ((static_cast<uint64_t>(idx) - 1) < array_cap) {
            if ((static_cast<uint64_t>(idx) - 1) > array_size)
                table_fill_gap(this, array_size, static_cast<size_t>(idx) - 1);
            array[idx - 1] = val.val;
            array_types[idx - 1] = val.type;
            if (static_cast<size_t>(idx) > array_size)
                array_size = static_cast<size_t>(idx);
            table_hint_on_array_write(this, static_cast<size_t>(idx) - 1, val.type);
            return;
        }
        if ((flags & LFLAG_SMALL_DYNAMIC) && array_cap == 2 && array == small_array
            && idx >= 1 && idx <= 8) {
            table_write_sparse_small_dynamic(this, idx, val);
            return;
        }
        if (idx == static_cast<int64_t>(array_size + 1)) {
            table_append_contiguous(this, idx, val);
            return;
        }
    } else if (key.type == Double) {
        double d = key.as_number();
        int64_t idx = static_cast<int64_t>(d);
        if (d == static_cast<double>(idx)) {
        if ((static_cast<uint64_t>(idx) - 1) < array_cap) {
            if ((static_cast<uint64_t>(idx) - 1) > array_size)
                table_fill_gap(this, array_size, static_cast<size_t>(idx) - 1);
            array[idx - 1] = val.val;
            array_types[idx - 1] = val.type;
            if (static_cast<size_t>(idx) > array_size)
                array_size = static_cast<size_t>(idx);
            table_hint_on_array_write(this, static_cast<size_t>(idx) - 1, val.type);
            return;
        }
        if ((flags & LFLAG_SMALL_DYNAMIC) && array_cap == 2 && array == small_array
            && idx >= 1 && idx <= 8) {
            table_write_sparse_small_dynamic(this, idx, val);
            return;
        }
        if (idx == static_cast<int64_t>(array_size + 1)) {
            table_append_contiguous(this, idx, val);
            return;
        }
        }
    }

    if (val.type == Nil) {
        LTableExt *ex = ext;
        if (!ex || ex->hash_size == 0)
            return;
        uint32_t mask = static_cast<uint32_t>(ex->hash_size - 1);
        uint64_t h = lvalue_hash(key) & mask;
        for (;;) {
            HashEntry &e = ex->entries[h];
            if (e.ktype == Nil) {
                if (e.key.payload.u64 == HASH_EMPTY)
                    return;
            } else if (lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
                if (e.vtype == Nil)
                    return;
                if (key.type == ValueType::String) {
                    e.key.payload.u64 = tombstone_payload(LValue(e.key, e.ktype));
                    e.ktype = Nil;
                    if (ex->hash_bitmap)
                        ex->hash_bitmap[h / 64] &= ~(1ULL << (h % 64));
                }
                e.val = TValue();
                e.vtype = Nil;
                ex->hash_count--;
                ex->hash_tombs++;
                return;
            }
            h = (h + 1) & mask;
        }
    }

    LTableExt *ex = ext;
    if (!ex || ex->hash_size == 0) {
        resize_hash(LTABLE_INLINE_HASH);
        ex = ext;
    } else if ((ex->hash_count + ex->hash_tombs + 1) * 4 > ex->hash_size * 3) {
        resize_hash(ex->hash_count >= ex->hash_size / 2 ? ex->hash_size * 2 : ex->hash_size);
        ex = ext;
    }
    if (key.type == ValueType::String)
        table_bloom_add(ex, lvalue_hash(key));
    {
        uint32_t ic_idx = table_ic_index(key);
        LTableInlineCache &_ic = ex->ic[ic_idx];
        if (_ic.table_ver == ex->hash_version
            && _ic.entry_idx < ex->hash_size) {
            HashEntry &_e = ex->entries[_ic.entry_idx];
            if (_e.ktype != Nil && _e.vtype != Nil && lvalue_eq_fast(LValue(_e.key, _e.ktype), key)) {
                _e.val = val.val;
                _e.vtype = val.type;
                return;
            }
        }
    }

    uint32_t mask = static_cast<uint32_t>(ex->hash_size - 1);
    uint64_t h = lvalue_hash(key) & mask;
    int32_t tomb = -1;
    for (;;) {
        HashEntry &e = ex->entries[h];
        if (e.ktype == Nil) {
            if (e.key.payload.u64 != HASH_EMPTY) {
                if (tomb == -1)
                    tomb = static_cast<int32_t>(h);
                h = (h + 1) & mask;
                continue;
            }
            HashEntry &slot = (tomb != -1) ? ex->entries[tomb] : e;
            slot.key = key.val;
            slot.ktype = key.type;
            slot.val = val.val;
            slot.vtype = val.type;
            if (tomb != -1)
                ex->hash_tombs--;
            ex->hash_count++;
            if (key.type == ValueType::String) {
                prop_version++;
                table_bloom_clear_absent(ex, lvalue_hash(key));
            }
            if (ex->hash_bitmap) {
                size_t bit_idx = (tomb != -1) ? static_cast<size_t>(tomb) : h;
                ex->hash_bitmap[bit_idx / 64] |= (1ULL << (bit_idx % 64));
            }
            return;
        }
        if (lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
            if (e.vtype == Nil) {
                ex->hash_count++;
                ex->hash_tombs--;
                if (key.type == ValueType::String) {
                    prop_version++;
                    table_bloom_clear_absent(ex, lvalue_hash(key));
                }
                if (ex->hash_bitmap)
                    ex->hash_bitmap[h / 64] |= (1ULL << (h % 64));
            }
            e.val = val.val;
            e.vtype = val.type;
            return;
        }
        h = (h + 1) & mask;
    }
}




//------------------ LTable::op_direct - fused single-walk t[k]=t[k]<op>amount with int fidelity; misses run the full generic path.
void LTable::op_direct(LState *L, const LValue &obj, const LValue &key, double amount, int op_kind, bool nil_ok) {
    auto nil_case = [amount, op_kind]() -> double {
        switch (op_kind) {
        case 0:
            return amount;
        case 1:
            return -amount;
        case 2:
            return 0.0;
        default:
            return 0.0 / amount;
        }
    };
    LValue amt = table_op_amount(amount);
    auto generic = [&]() { table_set(L, obj, key, table_op_apply(L, table_get(L, obj, key), amt, op_kind)); };

    table_note_write(this, key.type == ValueType::String);

    if (key.is_gc_obj())
        gc_barrier_table(L, this, key);

    if (key.type == ValueType::String && shape) {
        uint32_t slot = table_shape_find(shape, key);
        if (slot == LTABLE_PROP_MISS) {
            generic();
            return;
        }
        LTableProps *pv = table_props_existing(this);
        if (!pv) {
            generic();
            return;
        }
        LValue cur = prop_value(pv, slot);
        LValue nv;
        if (cur.type == ValueType::Nil) {
            if (!nil_ok) {
                generic();
                return;
            }
            nv = LValue(nil_case());
        } else if (cur.type == ValueType::Double || cur.type == ValueType::Int64) {
            nv = table_op_apply(L, cur, amt, op_kind);
        } else {
            generic();
            return;
        }
        gc_barrier_table(L, this, nv);
        pv->vals[slot].u64 = nv.val.payload.u64;
        pv->types[slot] = nv.type;
        if (cur.type == ValueType::Nil && nv.type != ValueType::Nil)
            prop_version++;
        return;
    }

    int64_t idx = -1;
    if (key.type == ValueType::Int64) {
        idx = key.as_integer();
    } else if (key.type == ValueType::Double) {
        double d = key.as_number();
        int64_t t64 = static_cast<int64_t>(d);
        if (d == static_cast<double>(t64))
            idx = t64;
    }

    if (idx >= 1 && (static_cast<uint64_t>(idx) - 1) < array_size) {
        LValue cur(array[idx - 1], array_types[idx - 1]);
        LValue nv;
        if (cur.type == ValueType::Nil) {
            if (!nil_ok) {
                generic();
                return;
            }
            nv = LValue(nil_case());
        } else if (cur.type == ValueType::Double || cur.type == ValueType::Int64) {
            nv = table_op_apply(L, cur, amt, op_kind);
        } else {
            generic();
            return;
        }
        gc_barrier_table(L, this, nv);
        array[idx - 1] = nv.val;
        array_types[idx - 1] = nv.type;
        table_hint_on_array_write(this, static_cast<size_t>(idx) - 1, nv.type);
        return;
    }

    LTableExt *ex = ext;
    if (!ex || ex->hash_size == 0) {
        if (idx >= 1) {
            if (!nil_ok) {
                generic();
                return;
            }
            settable(key, LValue(nil_case()));
            return;
        }
        resize_hash(LTABLE_INLINE_HASH);
        ex = ext;
    } else if ((ex->hash_count + ex->hash_tombs + 1) * 4 >= ex->hash_size * 3) {
        resize_hash(ex->hash_count >= ex->hash_size / 2 ? ex->hash_size * 2 : ex->hash_size);
        ex = ext;
    }
    if (key.type == ValueType::String)
        table_bloom_add(ex, lvalue_hash(key));

    uint32_t mask = static_cast<uint32_t>(ex->hash_size - 1);
    uint64_t h = lvalue_hash(key) & mask;
    int32_t tomb = -1;
    for (;;) {
        HashEntry &e = ex->entries[h];
        if (e.ktype == ValueType::Nil) {
            if (e.key.payload.u64 == HASH_EMPTY) {
                if (idx >= 1) {
                    if (!nil_ok) {
                        generic();
                        return;
                    }
                    settable(key, LValue(nil_case()));
                    return;
                }
                if (!nil_ok) {
                    generic();
                    return;
                }
                HashEntry &slot = (tomb != -1) ? ex->entries[tomb] : e;
                slot.key = key.val;
                slot.ktype = key.type;
                slot.val = LValue(nil_case()).val;
                slot.vtype = ValueType::Double;
                if (tomb != -1)
                    ex->hash_tombs--;
                ex->hash_count++;
                if (key.type == ValueType::String) {
                    prop_version++;
                    table_bloom_clear_absent(ex, lvalue_hash(key));
                }
                if (ex->hash_bitmap) {
                    size_t bit_idx = (tomb != -1) ? static_cast<size_t>(tomb) : h;
                    ex->hash_bitmap[bit_idx / 64] |= (1ULL << (bit_idx % 64));
                }
                return;
            }
            if (tomb == -1)
                tomb = static_cast<int32_t>(h);
            h = (h + 1) & mask;
            continue;
        }
        if (lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
            LValue cur(e.val, e.vtype);
            if (cur.type == ValueType::Nil) {
                if (idx >= 1) {
                    if (!nil_ok) {
                        generic();
                        return;
                    }
                    settable(key, LValue(nil_case()));
                    return;
                }
                if (!nil_ok) {
                    generic();
                    return;
                }
                ex->hash_count++;
                ex->hash_tombs--;
                if (key.type == ValueType::String) {
                    prop_version++;
                    table_bloom_clear_absent(ex, lvalue_hash(key));
                }
                if (ex->hash_bitmap)
                    ex->hash_bitmap[h / 64] |= (1ULL << (h % 64));
                LValue nv(nil_case());
                gc_barrier_table(L, this, nv);
                e.val = nv.val;
                e.vtype = nv.type;
                return;
            }
            if (cur.type != ValueType::Double && cur.type != ValueType::Int64) {
                generic();
                return;
            }
            LValue nv = table_op_apply(L, cur, amt, op_kind);
            gc_barrier_table(L, this, nv);
            e.val = nv.val;
            e.vtype = nv.type;
            return;
        }
        h = (h + 1) & mask;
    }
}

//------------------ LTable::get_value — get with metamethod fallback
LValue LTable::get_value(LState *L, const LValue &key) {
    //------------------ the __index chain is walked iteratively, bounded by MAXTAGLOOP (a.__index = a reports a loop)
    LTable *cur = this;
    for (int loop = 0;; ++loop) {
        if (loop >= 2000)
            throw_runtime_error(file_line_prefix(L) + "'__index' chain too long; possible loop");
        LValue ptr = cur->gettable(key);
        if (ptr.type != Nil)
            return ptr;
        LTable *mt = tbl_metatable(cur);
        if (!mt)
            return LValue();
        LValue index_ptr = mt->gettable(L->str_index);
        if (index_ptr.type == Table) {
            cur = static_cast<LTable *>(index_ptr.as_pointer());
            continue;
        }
        if (index_ptr.type == Function) {
            LValue args[2];
            args[0] = LValue(cur);
            args[1] = key;

            static constexpr CallSite index_ptr_site = { __FILE__, __LINE__, false, false };
            MultiValue ret = call_function_rooted(L, index_ptr, args, 2, &index_ptr_site);
            return ret.count > 0 ? ret[0] : LValue();
        }
        return LValue();
    }
}

//------------------ tbl_method_cache_fill: record where a chain found a name, from the owner's dense shape slots or else from the hash slot the owner's inline cache just resolved
static void tbl_method_cache_fill(LTableExt *mex, const LValue &key, LTable *owner) {
    uint32_t slot = 0;
    uint32_t stamp = 0;
    uint8_t where = 0;
    const LTableShape *owner_shape = nullptr;
    uint32_t owner_ver = 0;
    if (owner->shape) {
        uint32_t s = table_shape_find(owner->shape, key);
        if (s != LTABLE_PROP_MISS) {
            const LTableProps *pv = table_props_ro(owner);
            if (pv && pv->types[s] != ValueType::Nil) {
                where = 1;
                slot = s;
                owner_shape = owner->shape;
                owner_ver = owner->prop_version;
            }
        }
    } else {
        LTableExt *oex = owner->ext;
        if (!oex || oex->hash_size == 0 || !oex->entries)
            return;
        //------------------ the same slot gettable() just filled: its probe index, not the method-cache one
        uint32_t ic_h = table_ic_index(key);
        LTableInlineCache &ic = oex->ic[ic_h];
        if (ic.table_ver != oex->hash_version || ic.entry_idx >= oex->hash_size)
            return;
        HashEntry &e = oex->entries[ic.entry_idx];
        if (e.ktype == ValueType::Nil || e.vtype == ValueType::Nil
            || !lvalue_eq_fast(LValue(e.key, e.ktype), key))
            return;
        where = 2;
        slot = ic.entry_idx;
        stamp = oex->hash_version;
    }
    LTableMethodCache &mc = table_method_cache_slot(mex, key);
    mc.key_payload = key.val.payload.u64;
    mc.owner = owner;
    mc.owner_shape = owner_shape;
    mc.owner_ver = owner_ver;
    mc.slot = slot;
    mc.stamp = stamp;
    mc.epoch = clx_chain_epoch;
    mc.where = where;
}

//------------------ LTable::get_value_after_miss_cached — follow __index only, filling mex when every step of the walk owns an ext, so every step can be marked as a chain node
LValue LTable::get_value_after_miss_cached(LState *L, const LValue &key, LTableExt *mex) {
    if (mex && mex->mcache && key.type == ValueType::String) {
        LTableMethodCache &mc = mex->mcache[method_cache_index(key)];
        if (mc.where && mc.key_payload == key.val.payload.u64 && mc.epoch == clx_chain_epoch) {
            if (mc.where == 3)
                return LValue();
            LTable *owner = mc.owner;
            if (mc.where == 1) {
                if (owner->shape && owner->shape == mc.owner_shape && owner->prop_version == mc.owner_ver
                    && mc.slot < owner->shape->slot_count) {
                    const LTableProps *pv = table_props_ro(owner);
                    if (pv && pv->types[mc.slot] != ValueType::Nil
                        && lvalue_eq_fast(table_shape_key_at(owner->shape, mc.slot), key))
                        return prop_value(pv, mc.slot);
                }
            } else {
                LTableExt *oex = owner->ext;
                if (oex && oex->hash_version == mc.stamp && mc.slot < oex->hash_size) {
                    HashEntry &e = oex->entries[mc.slot];
                    if (e.ktype != ValueType::Nil && e.vtype != ValueType::Nil
                        && e.key.payload.u64 == key.val.payload.u64)
                        return LValue(e.val, e.vtype);
                }
            }
        }
    }
    LValue cur(Table, this);
    LTable *mt = tbl_metatable(this);
    bool cache_ok = mex != nullptr && key.type == ValueType::String;
    auto cache_absent = [&]() {
        if (!cache_ok || !mex)
            return;
        LTableMethodCache &mc = table_method_cache_slot(mex, key);
        mc.key_payload = key.val.payload.u64;
        mc.owner = nullptr;
        mc.owner_shape = nullptr;
        mc.slot = 0;
        mc.stamp = 0;
        mc.epoch = clx_chain_epoch;
        mc.where = 3;
    };
    for (int loop = 0; loop < 2000; ++loop) {
        if (!mt) {
            cache_absent();
            return LValue();
        }
        LTableExt *nex = mt->ext;
        if (nex)
            nex->chain_node = 1;
        else if (cache_ok)
            nex = tbl_ensure_ext(mt);
        else
            cache_ok = false;
        if (nex)
            mt->flags |= LFLAG_CHAIN_NODE;
        LValue index = tbl_index_of(L, mt);
        if (index.type == ValueType::Nil) {
            cache_absent();
            return LValue();
        }
        if (index.type == ValueType::Function) {
            LValue args[2] = { cur, key };
            static constexpr CallSite index_site = { "__index", 0, false, false };
            MultiValue mv = call_function_rooted(L, index, args, 2, &index_site);
            return mv.count > 0 ? mv[0] : LValue();
        }
        if (index.type != ValueType::Table) {
            cache_absent();
            return LValue();
        }
        LTable *next = static_cast<LTable *>(index.as_pointer());
        LTableExt *nx = next->ext;
        if (nx)
            nx->chain_node = 1;
        else if (cache_ok)
            nx = tbl_ensure_ext(next);
        else
            cache_ok = false;
        if (nx)
            next->flags |= LFLAG_CHAIN_NODE;
        LValue direct = next->gettable(key);
        if (direct.type != ValueType::Nil) {
            if (cache_ok)
                tbl_method_cache_fill(mex, key, next);
            return direct;
        }
        cur = LValue(Table, next);
        mt = tbl_metatable(next);
    }
    throw_runtime_error(file_line_prefix(L) + "'__index' chain too long; possible loop");
}

//------------------ LTable::get_value_after_miss — the object's own key is absent, so follow __index only
LValue LTable::get_value_after_miss(LState *L, const LValue &key) {
    LTable *mt = tbl_metatable(this);
    if (!mt)
        return LValue();
    LTableExt *mex = mt->ext;
    if (!mex && tbl_index_of(L, mt).type == ValueType::Nil)
        return LValue();
    if (!mex && key.type == ValueType::String)
        mex = tbl_ensure_ext(mt);
    return get_value_after_miss_cached(L, key, mex);
}

//------------------ LTable::set_value — set with metamethod fallback
void LTable::set_value(LState *L, const LValue &key, const LValue &val, LTableFieldSite *site) {
    //------------------ a chain of __newindex tables is followed at most MAXTAGLOOP times
    LTable *cur = this;
    for (int loop = 0;; ++loop) {
        if (loop >= 2000)
            throw_runtime_error(file_line_prefix(L) + "'__newindex' chain too long; possible loop");
        if (key.type == ValueType::String && val.type != ValueType::Nil && !cur->shape) {
            LTableExt *fex = cur->ext;
            if (fex && fex->hash_size) {
                const uint32_t fmask = static_cast<uint32_t>(fex->hash_size - 1);
                uint64_t fh = lvalue_hash(key) & fmask;
                for (;;) {
                    HashEntry &fe = fex->entries[fh];
                    if (fe.ktype == ValueType::Nil) {
                        if (fe.key.payload.u64 == HASH_EMPTY)
                            break;
                    } else if (fe.vtype != ValueType::Nil && lvalue_eq_fast(LValue(fe.key, fe.ktype), key)) {
                        table_note_write(cur);
                        gc_barrier_table(L, cur, val);
                        if (key.is_gc_obj())
                            gc_barrier_table(L, cur, key);
                        fe.val = val.val;
                        fe.vtype = val.type;
                        return;
                    }
                    fh = (fh + 1) & fmask;
                }
            }
        }
        LValue ptr = cur->gettable(key);
        if (ptr.type != Nil) {
            if (key.type == ValueType::String && !cur->shape && cur->ext && cur->ext->hash_size) {
                LTableExt *ex = cur->ext;
                LTableInlineCache &ic = ex->ic[table_ic_index(key)];
                if (ic.entry_idx < ex->hash_size) {
                    HashEntry &e = ex->entries[ic.entry_idx];
                    if (e.ktype == ValueType::String && e.vtype != ValueType::Nil
                        && lvalue_eq_fast(LValue(e.key, e.ktype), key)) {
                        if (site && cur == this) {
                            site->hash_size = ex->hash_size;
                            site->hash_slot = ic.entry_idx;
                        }
                        if (val.type != ValueType::Nil) {
                            table_note_write(cur);
                            gc_barrier_table(L, cur, val);
                            if (key.is_gc_obj())
                                gc_barrier_table(L, cur, key);
                            e.val = val.val;
                            e.vtype = val.type;
                            return;
                        }
                    }
                }
            }
            cur->settable(key, val);
            return;
        }

        LTable *mt = tbl_metatable(cur);
        if (!mt)
            break;
        LValue newindex_ptr = mt->gettable(L->str_newindex);
        if (newindex_ptr.type == Table) {
            cur = static_cast<LTable *>(newindex_ptr.as_pointer());
            continue;
        }
        if (newindex_ptr.type == Function) {
            LValue args[3];
            args[0] = LValue(cur);
            args[1] = key;
            args[2] = val;

            static constexpr CallSite newindex_ptr_site = { __FILE__, __LINE__, false, false };
            call_function_rooted(L, newindex_ptr, args, 3, &newindex_ptr_site);
            return;
        }
        break;
    }
    cur->settable(key, val);
}

//------------------ LTable::bind — bind constant value
void LTable::bind(const char *name, const LValue &val) {
    settable(LValue(name), val);
}

//------------------ LTable::bind — bind C function
void LTable::bind(LState *L, const char *name, CFunctionType func) {
    LCFunction *f = new LCFunction(func);
    auto *fnptr = f->func.target<RawCFunction>();
    f->direct = fnptr ? *fnptr : nullptr;
    f->invoke_one = f->func.invoke_one;
    f->next = L->allocated_objects;
    L->allocated_objects = f;
    L->gc_recent.push(f);
    LValue key = LValue(L->intern_string(name));
    LValue cfn = LValue(Function, f);
    gc_barrier_table(L, this, cfn);
    if (key.is_gc_obj())
        gc_barrier_table(L, this, key);
    settable(key, cfn);
}

//------------------ LTable::bind_all — bind multiple C functions
void LTable::bind_all(LState *L, std::initializer_list<LReg> funcs) {
    for (const auto &reg : funcs)
        bind(L, reg.name, reg.func);
}

}
