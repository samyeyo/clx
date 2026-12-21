// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  package.cpp · Package/Module System        │
// └─────────────────────────────────────────────┘

#include "clx.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace clx {

//------------------ Default package.path / package.cpath templates (Lua 5.5-compatible; './' works on Windows too)
#if defined(_WIN32)
#define CLX_LPATH_DEFAULT ".\\?.lua;.\\?\\init.lua"
#define CLX_CPATH_DEFAULT ".\\?.dll"
#define CLX_DIRSEP '\\'
#define CLX_DIRSEP_STR "\\"
#else
#define CLX_LPATH_DEFAULT "./?.lua;./?/init.lua"
#define CLX_CPATH_DEFAULT "./?.so"
#define CLX_DIRSEP '/'
#define CLX_DIRSEP_STR "/"
#endif

//------------------ get_package_field: reads a field of the package table the searchers were created against
static LValue get_package_field(LState *L, const char *key, size_t keylen) {
    if (!L->package_table)
        return LValue();
    return L->package_table->gettable(LValue(L->intern_string(key, keylen)));
}

//------------------ Checks whether a file is readable (fopen probe, closed immediately)
static bool file_readable(const std::string &filename) {
#if defined(_WIN32)
    FILE *f = std::fopen(filename.c_str(), "r");
#else
    FILE *f = std::fopen(filename.c_str(), "re");
#endif
    if (!f)
        return false;
    std::fclose(f);
    return true;
}

//------------------ Splits a ';'-separated path template list into individual templates
static void split_path(const char *path, size_t len, std::vector<std::string> &out) {
    size_t start = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i == len || path[i] == ';') {
            if (i > start)
                out.emplace_back(path + start, i - start);
            start = i + 1;
        }
    }
}

//------------------ replace_all: whole-substring replacement, the luaL_gsub pass stock's searchpath uses
static std::string replace_all(const std::string &s, const std::string &from, const std::string &to) {
    if (from.empty())
        return s;
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        size_t hit = s.find(from, i);
        if (hit == std::string::npos) {
            out.append(s, i, std::string::npos);
            break;
        }
        out.append(s, i, hit - i);
        out += to;
        i = hit + from.size();
    }
    return out;
}

//------------------ package_searchpath: resolve module name through path templates, returning the first readable file or ""
std::string package_searchpath(LState *L, const char *name, size_t name_len, const char *path, size_t path_len,
    const char *sep, size_t sep_len, const char *rep, size_t rep_len, std::string *tried) {
    (void)L;
    std::string filename = replace_all(std::string(name, name_len), std::string(sep, sep_len), std::string(rep, rep_len));
    std::vector<std::string> templates;
    split_path(path, path_len, templates);
    for (const std::string &tpl : templates) {
        std::string candidate;
        for (size_t i = 0; i < tpl.size(); ++i) {
            if (tpl[i] == '?')
                candidate += filename;
            else
                candidate += tpl[i];
        }
        if (file_readable(candidate))
            return candidate;
        if (tried) {
            *tried += "\n\tno file '";
            *tried += candidate;
            *tried += "'";
        }
    }
    return std::string();
}

//------------------ pkg_searchpath - package.searchpath(name, path [, sep [, rep]])
static MultiValue pkg_searchpath(LState *L, const LValue *args, size_t count) {
    if (count < 1 || args[0].type != String)
        throw_runtime_error("bad argument #1 to 'searchpath' (string expected)");
    if (count < 2 || args[1].type != String)
        throw_runtime_error("bad argument #2 to 'searchpath' (string expected)");
    const char *sep = ".";
    size_t sep_len = 1;
    if (count >= 3 && args[2].type == String) {
        sep = args[2].as_string();
        sep_len = args[2].string_len();
    }
    const char *rep = CLX_DIRSEP_STR;
    size_t rep_len = 1;
    if (count >= 4 && args[3].type == String) {
        rep = args[3].as_string();
        rep_len = args[3].string_len();
    }

    std::string tried;
    std::string found = package_searchpath(L, args[0].as_string(), args[0].string_len(), args[1].as_string(),
        args[1].string_len(), sep, sep_len, rep, rep_len, &tried);
    if (!found.empty())
        return MultiValue(LValue(L->intern_string(found.data(), found.size())));
    return MultiValue(LValue(), LValue(L->intern_string(tried.data(), tried.size())));
}

//------------------ pkg_searcher_preload - package.searchers[1]: loader lookup in package.preload
static MultiValue pkg_searcher_preload(LState *L, const LValue *args, size_t count) {
    if (count < 1 || args[0].type != String)
        return MultiValue(LValue(), LValue(L->intern_string("\n\tno value passed to preload searcher")));
    LValue name = args[0];
    LValue preload = get_package_field(L, "preload", 7);
    if (preload.type == Table) {
        LValue loader = static_cast<LTable *>(preload.as_pointer())->gettable(name);
        //------------------ stock hands preload loaders the searcher tag as their extra argument
        if (loader.type == Function)
            return MultiValue(loader, LValue(L->intern_string(":preload:", 9)));
    }
    std::string msg = "\n\tno field package.preload['";
    msg.append(args[0].as_string(), args[0].string_len());
    msg += "'";
    return MultiValue(LValue(), LValue(L->intern_string(msg.data(), msg.size())));
}

//------------------ pkg_searcher_luafile_aot - package.searchers[2] placeholder for AOT builds: never returns a loader
static MultiValue pkg_searcher_luafile_aot(LState *L, const LValue *args, size_t count) {
    if (count < 1 || args[0].type != String)
        return MultiValue(LValue(), LValue());
    LValue path = get_package_field(L, "path", 4);
    if (path.type != String)
        return MultiValue(LValue(), LValue(L->intern_string("\n\tpackage.path is not a string")));
    std::string tried;
    std::string found = package_searchpath(L, args[0].as_string(), args[0].string_len(), path.as_string(),
        path.string_len(), ".", 1, CLX_DIRSEP_STR, 1, &tried);
    if (found.empty())
        return MultiValue(LValue(), LValue(L->intern_string(tried.data(), tried.size())));
    std::string msg = "\n\tfound '" + found + "' but loading Lua files requires compiling with --dynamic";
    return MultiValue(LValue(), LValue(L->intern_string(msg.data(), msg.size())));
}

//------------------ clx_dl_open / clx_dl_sym / clx_dl_error: load a compiled module library on each platform
static void *clx_dl_open(const std::string &path) {
#ifdef _WIN32
    return reinterpret_cast<void *>(LoadLibraryA(path.c_str()));
#else
    return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}

static void *clx_dl_sym(void *lib, const char *name) {
#ifdef _WIN32
    return reinterpret_cast<void *>(GetProcAddress(reinterpret_cast<HMODULE>(lib), name));
#else
    return dlsym(lib, name);
#endif
}

static void clx_dl_close(void *lib) {
#ifdef _WIN32
    FreeLibrary(reinterpret_cast<HMODULE>(lib));
#else
    dlclose(lib);
#endif
}

static std::string clx_dl_error(const std::string &path) {
#ifdef _WIN32
    DWORD code = GetLastError();
    char buf[256] = { 0 };
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, buf,
        sizeof(buf) - 1, nullptr);
    std::string msg(buf);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' '))
        msg.pop_back();
    if (msg.empty())
        msg = "Windows error " + std::to_string(code);
    return path + ": " + msg;
#else
    const char *err = dlerror();
    return err ? std::string(err) : (path + ": unknown dlopen error");
#endif
}

//------------------ CLX_MODULE_ABI: the value a --shared module returns from clx_module_abi
static constexpr int CLX_MODULE_ABI = 1;

//------------------ ClxOpenFn: the entry point a compiled module exports (extern "C" LValue luaopen_x(LState *))
typedef LValue (*ClxOpenFn)(LState *);

//------------------ make_dl_loader: closure that runs a loaded module's entry point; the library stays loaded for the process
static LValue make_dl_loader(LState *L, void *fn) {
    ClxOpenFn openf = reinterpret_cast<ClxOpenFn>(fn);
    return L->create_closure([openf](LState *S, const LValue *, size_t) -> MultiValue { return MultiValue(openf(S)); });
}

//------------------ clx_module_abi_error: returns why a library is not a clx module, or an empty string
static std::string clx_module_abi_error(void *lib, const std::string &path) {
    typedef int (*ClxModuleAbiFn)(void);
    void *abi_fn = clx_dl_sym(lib, "clx_module_abi");
    if (!abi_fn)
        return path + " is not a valid clx shared library";
    int abi = reinterpret_cast<ClxModuleAbiFn>(abi_fn)();
    if (abi != CLX_MODULE_ABI)
        return path + ": unsupported clx module ABI " + std::to_string(abi)
            + " (expected " + std::to_string(CLX_MODULE_ABI) + ")";
    return std::string();
}

//------------------ pkg_error: returns nil plus an error, with an optional package.loadlib stage
static MultiValue pkg_error(LState *L, const std::string &msg, const char *stage = nullptr) {
    LValue err = LValue(L->intern_string(msg.data(), msg.size()));
    if (!stage)
        return MultiValue(LValue(), err);
    return MultiValue(LValue(), err, LValue(L->intern_string(stage, std::strlen(stage))));
}

//------------------ pkg_searcher_c: searchers[3] loads a compiled module (.so / .dll / .dylib) from package.cpath
static MultiValue pkg_searcher_c(LState *L, const LValue *args, size_t count) {
    if (count < 1 || args[0].type != String)
        return MultiValue(LValue(), LValue());
    LValue cpath = get_package_field(L, "cpath", 5);
    if (cpath.type != String)
        return MultiValue(LValue(), LValue(L->intern_string("\n\tpackage.cpath is not a string")));
    std::string tried;
    std::string found = package_searchpath(L, args[0].as_string(), args[0].string_len(), cpath.as_string(),
        cpath.string_len(), ".", 1, CLX_DIRSEP_STR, 1, &tried);
    if (found.empty())
        return MultiValue(LValue(), LValue(L->intern_string(tried.data(), tried.size())));

    //------------------ luaopen_a_b_c for require "a.b.c", like stock Lua
    std::string sym = "luaopen_";
    for (size_t i = 0; i < args[0].string_len(); ++i) {
        char c = args[0].as_string()[i];
        sym += (c == '.') ? '_' : c;
    }

    void *lib = clx_dl_open(found);
    if (!lib)
        return pkg_error(L, "\n\t" + clx_dl_error(found));
    //------------------ only a clx --shared module exports clx_module_abi; reject a stock Lua C module before calling it
    std::string abi_error = clx_module_abi_error(lib, found);
    if (!abi_error.empty()) {
        clx_dl_close(lib);
        return pkg_error(L, "\n\t" + abi_error);
    }
    void *fn = clx_dl_sym(lib, sym.c_str());
    if (!fn) {
        clx_dl_close(lib);
        return pkg_error(L, "\n\t" + found + ": no symbol " + sym);
    }
    return MultiValue(make_dl_loader(L, fn), LValue(L->intern_string(found.data(), found.size())));
}

//------------------ pkg_loadlib: package.loadlib(path, symbol) opens one library and returns its loader
static MultiValue pkg_loadlib(LState *L, const LValue *args, size_t count) {
    if (count < 1 || args[0].type != String)
        throw_runtime_error("bad argument #1 to 'loadlib' (string expected)");
    if (count < 2 || args[1].type != String)
        throw_runtime_error("bad argument #2 to 'loadlib' (string expected)");
    std::string path(args[0].as_string(), args[0].string_len());
    std::string sym(args[1].as_string(), args[1].string_len());
    void *lib = clx_dl_open(path);
    if (!lib)
        return pkg_error(L, clx_dl_error(path), "open");
    std::string abi_error = clx_module_abi_error(lib, path);
    if (!abi_error.empty()) {
        clx_dl_close(lib);
        return pkg_error(L, abi_error, "init");
    }
    void *fn = clx_dl_sym(lib, sym.c_str());
    if (!fn) {
        clx_dl_close(lib);
        return pkg_error(L, path + ": no symbol " + sym, "init");
    }
    return MultiValue(make_dl_loader(L, fn));
}

//------------------ pack_require: implements Lua's require() by iterating package.searchers
static MultiValue pack_require(LState *L, const LValue *args, size_t count) {
    if (count == 0)
        throw_runtime_error("bad argument #1 to 'require' (string expected, got no value)");

    const char *modname = check_string(L, args[0]);
    LValue env = (count > 1 && args[1].type != Nil) ? args[1] : LValue();
    LValue loaded_key = LValue(L->intern_string("loaded"));

    LTable *pack = L->package_table;
    if (!pack)
        throw_runtime_error("'package' library is not open");

    LValue loaded_ptr = pack->gettable(loaded_key);
    if (loaded_ptr.type != Table)
        throw_runtime_error("'package.loaded' is not a table");
    //------------------ keep both tables and the module key rooted: searchers and loaders may replace package fields and collect garbage while require still uses them
    LValue pkg_roots[3];
    pkg_roots[0] = loaded_ptr;
    RootRange pkg_root(L, pkg_roots, 3);
    LTable *loaded = static_cast<LTable *>(pkg_roots[0].as_pointer());

    LValue mod_key = LValue(L->intern_string(modname));
    pkg_roots[2] = mod_key;
    LValue already_loaded = loaded->gettable(mod_key);
    //------------------ stock treats a false entry as "not loaded" and runs the module again
    if (already_loaded.type != Nil && already_loaded.as_bool()) {
        return MultiValue(already_loaded);
    }

    LValue searchers = pack->gettable(LValue(L->intern_string("searchers")));
    if (searchers.type != Table)
        throw LRuntimeException(LValue(L->intern_string("'package.searchers' must be a table")));
    pkg_roots[1] = searchers;
    LTable *searchers_tbl = static_cast<LTable *>(pkg_roots[1].as_pointer());

    std::string msgs;
    for (int64_t i = 1;; ++i) {
        LValue loader = searchers_tbl->gettable(LValue(i));
        if (loader.type == Nil || loader.type != Function)
            break;

        //------------------ Searchers run with the real global table (they need package/preload access)
        LValue loader_args[1] = { mod_key };
        static constexpr CallSite loader_site = { __FILE__, __LINE__, false, false };
        MultiValue res = call_function_rooted(L, loader, loader_args, 1, &loader_site);

        LValue loader_fn = (res.count > 0) ? res[0] : LValue();
        if (loader_fn.type != Function && res.count > 1 && res[1].type == String)
            msgs.append(res[1].as_string(), res[1].string_len());

        if (loader_fn.type == Function) {
            //------------------ stock passes the searcher's extra value to the loader as a second argument and returns it to the caller
            LValue extra = (res.count > 1) ? res[1] : LValue();
            LValue call_args[2] = { mod_key, extra };
            //------------------ The loader runs with the env passed to require (nil = real _G)
            LTable *saved_G = L->_G;
            LValue saved_G_val(ValueType::Table, saved_G);
            LValue *loader_ind[1] = { &saved_G_val };
            RootRange loader_rr(L, call_args, 2, loader_ind, 1);
            if (env.type == Table)
                L->_G = static_cast<LTable *>(env.as_pointer());
            MultiValue mod;
            try {
                static constexpr CallSite loader_fn_site = { __FILE__, __LINE__, false, false };
                mod = call_function_rooted(L, loader_fn, call_args, 2, &loader_fn_site);
            } catch (...) {
                L->_G = saved_G;
                throw;
            }
            L->_G = saved_G;

            //------------------ stock stores a non-nil chunk result in package.loaded; only a still-nil entry becomes true
            LValue result = (mod.count > 0) ? mod[0] : LValue();
            if (result.type != Nil)
                loaded->settable(mod_key, result);
            LValue final_val = loaded->gettable(mod_key);
            if (final_val.type == Nil) {
                final_val = LValue(true);
                loaded->settable(mod_key, final_val);
            }
            //------------------ the loader data reports the module path with '/' separators; the chunk still receives the real path
            LValue reported = extra;
            if (extra.type == String && CLX_DIRSEP != '/') {
                std::string name(extra.as_string(), extra.string_len());
                bool changed = false;
                for (char &c : name)
                    if (c == CLX_DIRSEP) {
                        c = '/';
                        changed = true;
                    }
                if (changed)
                    reported = LValue(L->intern_string(name.data(), name.size()));
            }
            return MultiValue(final_val, reported);
        }
    }

    std::string err = "module '";
    err.append(modname);
    err += "' not found:" + msgs;
    throw LRuntimeException(LValue(L->intern_string(err.data(), err.size())));
}

//------------------ luastd_package: registers the package library (package table + require + searchers)
void luastd_package(LState *L) {
    LValue pack_tbl = L->create_table();
    LTable *pack = static_cast<LTable *>(pack_tbl.as_pointer());

    LValue loaded_tbl = L->create_table();
    LValue preload_tbl = L->create_table();

    pack->settable(LValue(L->intern_string("loaded")), loaded_tbl);
    pack->settable(LValue(L->intern_string("preload")), preload_tbl);
    pack->settable(LValue(L->intern_string("path")), LValue(L->intern_string(CLX_LPATH_DEFAULT)));
    pack->settable(LValue(L->intern_string("cpath")), LValue(L->intern_string(CLX_CPATH_DEFAULT)));
    pack->settable(LValue(L->intern_string("config")),
        LValue(L->intern_string(CLX_DIRSEP_STR "\n;\n?\n!\n-\n")));

    LValue searchers_tbl = L->create_table();
    LTable *searchers = static_cast<LTable *>(searchers_tbl.as_pointer());
    searchers->settable(LValue(static_cast<int64_t>(1)), L->create_closure(pkg_searcher_preload));
    searchers->settable(LValue(static_cast<int64_t>(2)), L->create_closure(pkg_searcher_luafile_aot));
    searchers->settable(LValue(static_cast<int64_t>(3)), L->create_closure(pkg_searcher_c));
    pack->settable(LValue(L->intern_string("searchers")), searchers_tbl);

    pack->settable(LValue(L->intern_string("searchpath")), L->create_closure(pkg_searchpath));
    pack->settable(LValue(L->intern_string("loadlib")), L->create_closure(pkg_loadlib));

    L->package_table = pack;
    set_global(L, "package", pack_tbl);

    LValue require_func = L->create_closure(pack_require);
    set_global(L, "require", require_func);

    static_cast<LTable *>(loaded_tbl.as_pointer())->settable(LValue(L->intern_string("package")), pack_tbl);
}

//------------------ register_static_preload: registers a static preload loader for a module
void register_static_preload(LState *L, const char *name, LValue (*open_func)(LState *)) {
    LValue pack_val = get_global(L, "package");
    if (pack_val.type != Table)
        return;

    LTable *pack = static_cast<LTable *>(pack_val.as_pointer());
    LValue preload_ptr = pack->gettable(LValue(L->intern_string("preload")));
    if (preload_ptr.type != Table)
        return;

    LTable *preload = static_cast<LTable *>(preload_ptr.as_pointer());

    LValue func_obj = LValue(L->create_closure(
        [open_func](LState *L, const LValue *args, size_t count) -> MultiValue { return MultiValue(open_func(L)); }));

    preload->settable(LValue(L->intern_string(name)), func_obj);
}

}
