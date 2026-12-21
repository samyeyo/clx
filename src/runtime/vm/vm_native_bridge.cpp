// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  vm_native_bridge.cpp · Bridge Dispatcher   │
// └─────────────────────────────────────────────┘

#include "vm_native_bridge.h"
#include "vm_convert.h"
#include <clx.h>

namespace clx {

namespace {

struct BridgeTableTrack {
    int reg_ref;
    LValue clx_table;
    size_t orig_len;
    LTable *saved_metatable;
};

struct BridgeTableRefs {
    lua_State *L;
    std::vector<BridgeTableTrack> tracks;

    ~BridgeTableRefs() {
        for (auto &trk : tracks) {
            if (trk.reg_ref != LUA_NOREF) {
                luaL_unref(L, LUA_REGISTRYINDEX, trk.reg_ref);
                trk.reg_ref = LUA_NOREF;
            }
        }
    }
};

}

//------------------ create_bridge - leaves the callable closure on the Lua stack
NativeBridge *create_bridge(LState *clx_L, lua_State *L, const LValue &callable) {
    DynamicVM *vm = DynamicVM::acquire(clx_L);
    const int cache = vm->bridge_cache_registry_ref();
    const void *key = callable.as_pointer();

    //------------------ a clx callable already bridged keeps a single VM closure, so identity holds
    if (cache != LUA_NOREF && key) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, cache);
        lua_pushlightuserdata(L, const_cast<void *>(key));
        lua_rawget(L, -2);
        if (lua_isfunction(L, -1)) {
            lua_remove(L, -2);
            return nullptr;
        }
        lua_pop(L, 2);
    }

    NativeBridge *nb = new NativeBridge();
    nb->vm = vm;
    nb->clx_callable = callable;
    nb->node.bridge = nb;
    nb->node.prev = nullptr;
    nb->node.next = nullptr;
    vm->link_bridge(&nb->node);
    void *ud = lua_newuserdata(L, sizeof(NativeBridge *));
    *static_cast<NativeBridge **>(ud) = nb;
    if (luaL_newmetatable(L, "clx_callable")) {
        lua_pushlightuserdata(L, static_cast<void *>(clx_L));
        lua_pushcclosure(L, clx_vm_native_bridge_gc, 1);
        lua_setfield(L, -2, "__gc");
    }
    lua_setmetatable(L, -2);
    lua_pushcclosure(L, clx_vm_native_bridge_call, 1);

    //------------------ publish the closure in the weak cache; it vanishes with the closure
    if (cache != LUA_NOREF && key) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, cache);
        lua_pushlightuserdata(L, const_cast<void *>(key));
        lua_pushvalue(L, -3);
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }
    return nb;
}

//------------------ clx_vm_native_bridge_gc - drop the bridge when Lua collects the closure
extern "C" int clx_vm_native_bridge_gc(lua_State *L) {
    try {
        clx::NativeBridge *nb = *static_cast<clx::NativeBridge **>(lua_touserdata(L, 1));
        if (!nb)
            return 0;
        clx::LState *clx_L = static_cast<clx::LState *>(lua_touserdata(L, lua_upvalueindex(1)));
        clx::DynamicVM *vm = clx_L ? clx::DynamicVM::find(clx_L) : nullptr;
        if (vm)
            vm->unlink_bridge(&nb->node);
        delete nb;
    } catch (...) {
    }
    return 0;
}

//------------------ write_back_table - sync clx LTable back to Lua VM table
static void write_back_table(
    LState *clx_L, lua_State *L, LTable *tbl, int reg_ref, size_t orig_len, bool sync_metatable = true) {

    lua_rawgeti(L, LUA_REGISTRYINDEX, reg_ref);
    int tbl_idx = lua_gettop(L);

    for (size_t i = 0; i < tbl->array_size; ++i) {
        LValue val(tbl->array[i], tbl->array_types[i]);
        lua_pushinteger(L, static_cast<lua_Integer>(i + 1));
        clx_to_vm_value_(clx_L, L, val);
        lua_rawset(L, tbl_idx);
    }

    for (size_t i = tbl->array_size + 1; i <= orig_len; ++i) {
        lua_pushinteger(L, static_cast<lua_Integer>(i));
        lua_pushnil(L);
        lua_rawset(L, tbl_idx);
    }

    {
        const LTableShape *sh = tbl->shape;
        const LTableProps *pv = table_props_ro(tbl);
        if (sh && pv) {
            for (uint32_t ii = 0; ii < sh->slot_count; ++ii) {
                if (pv->types[ii] == Nil)
                    continue;
                clx_to_vm_value_(clx_L, L, table_shape_key_at(sh, ii));
                clx_to_vm_value_(clx_L, L, prop_value(pv, ii));
                lua_rawset(L, tbl_idx);
            }
        }
    }
    if (tbl->ext && tbl->ext->hash_bitmap) {
        size_t bm_words = (tbl->ext->hash_size + 63) / 64;
        for (size_t word = 0; word < bm_words; ++word) {
            uint64_t bits = tbl->ext->hash_bitmap[word];
            while (bits) {
                size_t idx = word * 64 + clx_ctzll(bits);
                if (idx >= tbl->ext->hash_size)
                    break;
                LValue key(tbl->ext->entries[idx].key, tbl->ext->entries[idx].ktype);
                LValue val(tbl->ext->entries[idx].val, tbl->ext->entries[idx].vtype);
                clx_to_vm_value_(clx_L, L, key);
                clx_to_vm_value_(clx_L, L, val);
                lua_rawset(L, tbl_idx);
                bits &= bits - 1;
            }
        }
    }

    LTable *mt = tbl_metatable(tbl);
    if (mt && sync_metatable) {
        lua_newtable(L);
        int mt_idx = lua_gettop(L);

        for (size_t i = 0; i < mt->array_size; ++i) {
            if (mt->array_types[i] != Nil) {
                LValue val(mt->array[i], mt->array_types[i]);
                lua_pushinteger(L, static_cast<lua_Integer>(i + 1));
                clx_to_vm_value_(clx_L, L, val);
                lua_rawset(L, mt_idx);
            }
        }

        {
            const LTableShape *sh = mt->shape;
            const LTableProps *pv = table_props_ro(mt);
            if (sh && pv) {
                for (uint32_t ii = 0; ii < sh->slot_count; ++ii) {
                    if (pv->types[ii] == Nil)
                        continue;
                    clx_to_vm_value_(clx_L, L, table_shape_key_at(sh, ii));
                    clx_to_vm_value_(clx_L, L, prop_value(pv, ii));
                    lua_rawset(L, mt_idx);
                }
            }
        }
        if (mt->ext && mt->ext->hash_bitmap) {
            size_t bm_words = (mt->ext->hash_size + 63) / 64;
            for (size_t word = 0; word < bm_words; ++word) {
                uint64_t bits = mt->ext->hash_bitmap[word];
                while (bits) {
                    size_t idx = word * 64 + clx_ctzll(bits);
                    if (idx >= mt->ext->hash_size)
                        break;
                    LValue key(mt->ext->entries[idx].key, mt->ext->entries[idx].ktype);
                    LValue val(mt->ext->entries[idx].val, mt->ext->entries[idx].vtype);
                    clx_to_vm_value_(clx_L, L, key);
                    clx_to_vm_value_(clx_L, L, val);
                    lua_rawset(L, mt_idx);
                    bits &= bits - 1;
                }
            }
        }

        lua_setmetatable(L, tbl_idx);

        mt->settable(clx_L->str_gc, clx::LValue());
    }

    lua_pop(L, 1);
}

//------------------ clx_vm_native_bridge_call_impl - Lua-visible entrypoint body
static int clx_vm_native_bridge_call_impl(lua_State *L) {
    NativeBridge *nb = *static_cast<NativeBridge **>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!nb) {
        lua_pushnil(L);
        return 1;
    }
    LState *clx_L = nb->vm->clx_L();

    int nargs = lua_gettop(L);
    std::vector<LValue> cv_args(static_cast<size_t>(nargs));
    RootRange cv_rr(clx_L, cv_args.data(), cv_args.size());

    //------------------ Phase 1 - save registry refs for table arguments
    BridgeTableRefs table_refs{ L };
    table_refs.tracks.reserve(static_cast<size_t>(nargs));

    for (int i = nargs - 1; i >= 0; --i) {
        if (lua_type(L, i + 1) == LUA_TTABLE) {
            lua_pushvalue(L, i + 1);
            int reg_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            size_t orig_len = static_cast<size_t>(lua_rawlen(L, i + 1));
            table_refs.tracks.push_back({ reg_ref, LValue(), orig_len, nullptr });
            BridgeTableTrack &trk = table_refs.tracks.back();
            cv_args[static_cast<size_t>(i)] = vm_to_clx_value_(clx_L, L, i + 1);
            LTable *initial_mt = nullptr;
            if (cv_args[static_cast<size_t>(i)].type == Table && cv_args[static_cast<size_t>(i)].as_pointer()) {
                LTable *ct = static_cast<LTable *>(cv_args[static_cast<size_t>(i)].as_pointer());
                initial_mt = tbl_metatable(ct);
            }
            trk.clx_table = cv_args[static_cast<size_t>(i)];
            trk.saved_metatable = initial_mt;
        } else {
            cv_args[static_cast<size_t>(i)] = vm_to_clx_value_(clx_L, L, i + 1);
        }
    }

    //------------------ report the calling chunk's position and call shape, so a dynamic chunk error reads like stock's
    //------------------ keep ar alive through the call: bridge_site.file points at ar.short_src
    CallSite bridge_site = { "", 0, false, false };
    lua_Debug ar{};
    {
        //------------------ level 0 is this C function (method vs plain), level 1 supplies the chunk name and line
        lua_Debug ar0{};
        if (lua_getstack(L, 0, &ar0) && lua_getinfo(L, "n", &ar0)) {
            bridge_site.is_method = ar0.namewhat != nullptr && std::strcmp(ar0.namewhat, "method") == 0;
            bridge_site.name_short = ar0.name != nullptr;
        }
        if (lua_getstack(L, 1, &ar) && lua_getinfo(L, "Sl", &ar)) {
            bridge_site.file = ar.short_src;
            bridge_site.line = ar.currentline;
        }
    }

    MultiValue mv = call_function_rooted(clx_L, nb->clx_callable, cv_args.data(), cv_args.size(), &bridge_site);

    //------------------ root the return values before table write-back can allocate and collect
    std::vector<LValue> rets(mv.count);
    for (size_t i = 0; i < rets.size(); ++i)
        rets[i] = mv[i];
    RootRange rets_rr(clx_L, rets.data(), rets.size());

    for (size_t t = 0; t < table_refs.tracks.size(); ++t) {
        auto &trk = table_refs.tracks[t];
        if (trk.clx_table.type == Table && trk.clx_table.as_pointer()) {
            LTable *tbl = static_cast<LTable *>(trk.clx_table.as_pointer());
            bool mt_was_modified = (tbl_metatable(tbl) != trk.saved_metatable);
            write_back_table(clx_L, L, tbl, trk.reg_ref, trk.orig_len, mt_was_modified);
        }
        luaL_unref(L, LUA_REGISTRYINDEX, trk.reg_ref);
        trk.reg_ref = LUA_NOREF;
    }

    for (size_t i = 0; i < rets.size(); ++i)
        clx_to_vm_value_(clx_L, L, rets[i]);
    return static_cast<int>(rets.size());
}

//------------------ clx_vm_native_bridge_call - Lua-visible entrypoint
extern "C" int clx_vm_native_bridge_call(lua_State *L) {
    return clx::vm_protect(L, [&]() -> int { return clx_vm_native_bridge_call_impl(L); });
}

}
