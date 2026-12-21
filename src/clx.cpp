// ┌─────────────────────────────────────────────┐
// │  clx — Lua to C++ Native Compiler           │
// │  Copyright (c) 2026 Tine Samir. MIT License.│
// ├─────────────────────────────────────────────┤
// │  clx.cpp · CLX Compiler Driver              │
// └─────────────────────────────────────────────┘

#ifdef _WIN32
#include <windows.h>
#endif

#include <array>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include "builtins.h"
#include "codegen/codegen.h"
#include "optimizer/optimizer.h"
#include "optimizer/passes.h"
#include "syntax/parser.h"

namespace fs = std::filesystem;

#ifndef CLX_VERSION
#error "CLX_VERSION not defined — rebuild with CMake"
#endif

std::vector<std::string> precompiled_modules;

//------------------ kStdModules: std modules shipped as per-module archives; base and package are always linked
static const char *kStdModules[] = { "base", "package", "string", "table", "math", "io", "os", "utf8", "coroutine", "debug" };
std::vector<std::string> std_modules;

static bool is_std_module(const std::string &m) {
    for (const char *s : kStdModules)
        if (m == s)
            return true;
    return false;
}

static std::string std_module_archive(const std::string &m, bool size_mode, bool msvc_dialect) {
    std::string stem = msvc_dialect ? ("clx_" + m) : ("libclx_" + m);
    if (size_mode)
        stem += msvc_dialect ? "_size.lib" : "_size.a";
    else
        stem += msvc_dialect ? ".lib" : ".a";
    return stem;
}

static bool dynamic_loading_enabled = false;

//------------------ ENUM: BuildMode - output mode (executable binary, object file, static library, or loadable module)
enum class BuildMode { Executable,
    Object,
    Static,
    Shared };

//------------------ STRUCT: Compiler - holds C++ compiler name and command
struct Compiler {
    std::string name;
    std::string cmd;
};

//------------------ clx install paths (embedded from CMake/GNUInstallDirs)

static fs::path clx_install_prefix()
{
#ifdef CLX_INSTALL_PREFIX
    if (CLX_INSTALL_PREFIX[0] == '\0')
        return {};
    return fs::absolute(fs::path(CLX_INSTALL_PREFIX));
#else
    return {};
#endif
}

static fs::path clx_install_libdir()
{
#ifdef CLX_INSTALL_LIBDIR
    if (CLX_INSTALL_LIBDIR[0] == '\0')
        return {};
    return fs::path(CLX_INSTALL_LIBDIR);
#else
    return {};
#endif
}

static fs::path clx_install_includedir()
{
#ifdef CLX_INSTALL_INCLUDEDIR
    if (CLX_INSTALL_INCLUDEDIR[0] == '\0')
        return {};
    return fs::path(CLX_INSTALL_INCLUDEDIR);
#else
    return {};
#endif
}

//------------------ clx lib roots - candidate root dirs that contain clx's own libraries and native modules

static std::vector<fs::path> clx_lib_roots(const fs::path& exe_dir, const fs::path& build_root)
{
    std::vector<fs::path> roots;

    roots.push_back(build_root / "build");
    roots.push_back(build_root / "lib");
    roots.push_back(build_root / "lib64");

    auto pref = clx_install_prefix();
    auto libdir = clx_install_libdir();
    if (!pref.empty()) {
        if (libdir.is_absolute())
            roots.push_back(libdir);
        else
            roots.push_back(libdir.empty() ? pref / "lib" : pref / libdir);
    }

    return roots;
}

//------------------ ModuleLinkKind: how a precompiled module archive must be declared and invoked
enum class ModuleLinkKind { Cpp,
    C,
    CPrefixed };

//------------------ clx_slurp_file: raw bytes of a file, empty when unreadable
static std::string clx_slurp_file(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in.is_open())
        return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

//------------------ clx_archive_has_c_symbol: NUL-delimited C symbol present in an archive string table
static bool clx_archive_has_c_symbol(const std::string& data, const std::string& sym)
{
    if (data.size() < sym.size() + 1)
        return false;
    size_t pos = 0;
    while ((pos = data.find(sym, pos)) != std::string::npos) {
        char prev = (pos == 0) ? '\0' : data[pos - 1];
        bool leading = (pos == 0) || (prev == '\0') || (prev == '_');
        if (leading && data[pos + sym.size()] == '\0')
            return true;
        ++pos;
    }
    return false;
}

//------------------ clx_mod_symbol: C identifier for a require-name, dots become underscores like stock luaopen_a_b_c
static std::string clx_mod_symbol(const std::string& mod)
{
    std::string s = mod;
    for (auto& c : s)
        if (c == '.')
            c = '_';
    return s;
}

//------------------ clx_scan_module_kind: classify an archive as C++, C, or a clx-renamed C opener
static ModuleLinkKind clx_scan_module_kind(const fs::path& lib, const std::string& mod)
{
    std::string data = clx_slurp_file(lib);
    if (data.empty())
        return ModuleLinkKind::Cpp;

    std::string sym = clx_mod_symbol(mod);
    std::string raw = "luaopen_" + sym;
    if (data.find("_Z" + std::to_string(raw.size()) + raw) != std::string::npos)
        return ModuleLinkKind::Cpp;
    if (data.find("?luaopen_" + sym + "@@") != std::string::npos)
        return ModuleLinkKind::Cpp;
    if (clx_archive_has_c_symbol(data, "clx_luaopen_" + sym))
        return ModuleLinkKind::CPrefixed;
    if (clx_archive_has_c_symbol(data, raw))
        return ModuleLinkKind::C;
    return ModuleLinkKind::Cpp;
}

//------------------ clx_scan_globals: collect global writes and dynamic global-access hazards in one parsed TU
static void clx_scan_globals(const clx::ASTContext &ctx, uint32_t root, std::set<std::string> &writes, bool &dynamic)
{
    auto cb = [&](uint32_t idx) {
        const auto &n = ctx.nodes[idx];
        if (n.type == clx::NodeType::Assignment) {
            for (uint32_t i = 0; i < n.as.assign.target_count; ++i) {
                uint32_t t = ctx.block_statements[n.as.assign.first_target + i];
                if (t < ctx.nodes.size() && ctx.nodes[t].type == clx::NodeType::Identifier
                    && ctx.nodes[t].as.ident.is_global)
                    writes.insert(std::string(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length));
            }
        } else if (n.type == clx::NodeType::GlobalDeclStatement) {
            if (n.as.global_decl.is_wildcard)
                dynamic = true;
            for (uint32_t i = 0; i < n.as.global_decl.ident_count; ++i) {
                uint32_t t = ctx.block_statements[n.as.global_decl.first_ident + i];
                if (t < ctx.nodes.size() && ctx.nodes[t].type == clx::NodeType::Identifier)
                    writes.insert(std::string(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length));
            }
        } else if (n.type == clx::NodeType::Identifier && n.as.ident.is_global) {
            std::string_view nm(n.as.ident.name, n.as.ident.length);
            if (nm == "_G" || nm == "_ENV")
                dynamic = true;
        } else if (n.type == clx::NodeType::CallExpression) {
            uint32_t t = n.as.call_expr.target;
            while (t < ctx.nodes.size() && ctx.nodes[t].type == clx::NodeType::ParenExpression)
                t = ctx.nodes[t].as.paren_expr.expr;
            if (t < ctx.nodes.size() && ctx.nodes[t].type == clx::NodeType::Identifier
                && ctx.nodes[t].as.ident.is_global) {
                std::string_view nm(ctx.nodes[t].as.ident.name, ctx.nodes[t].as.ident.length);
                if (nm == "rawset" || nm == "setfenv" || nm == "load" || nm == "loadstring"
                    || nm == "loadfile" || nm == "dofile" || nm == "require")
                    dynamic = true;
            }
        }
    };
    clx::traverse_node(ctx, root, cb);
}

//------------------ CLX: execute - runs a shell command, captures stdout, stderr and exit code
std::string execute(const std::string& cmd, int& out_code)
{
    std::string result;
#ifdef _WIN32
    auto run_one = [&](const std::string& one_cmd) -> int {
        SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
        HANDLE h_read, h_write;
        if (!CreatePipe(&h_read, &h_write, &sa, 0))
            return -1;
        SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOA si = { sizeof(STARTUPINFOA) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = h_write;
        si.hStdError = h_write;
        si.hStdInput = NULL;

        std::vector<char> cmd_buf(one_cmd.begin(), one_cmd.end());
        cmd_buf.push_back(0);

        PROCESS_INFORMATION pi = {};
        BOOL ok = CreateProcessA(NULL, cmd_buf.data(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
        CloseHandle(h_write);

        if (!ok) {
            CloseHandle(h_read);
            return -1;
        }

        std::array<char, 4096> buffer;
        DWORD n;
        while (ReadFile(h_read, buffer.data(), buffer.size() - 1, &n, NULL) && n > 0) {
            buffer[n] = 0;
            result += buffer.data();
        }
        CloseHandle(h_read);

        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return static_cast<int>(code);
    };

    size_t pos;
    out_code = 0;
    std::string remaining = cmd;
    while ((pos = remaining.find(" && ")) != std::string::npos) {
        out_code = run_one(remaining.substr(0, pos));
        if (out_code != 0)
            return result;
        remaining = remaining.substr(pos + 4);
    }
    out_code = run_one(remaining);
#else
    auto pipe = popen(("{ " + cmd + "; } 2>&1").c_str(), "r");
    if (!pipe)
        return "";
    std::array<char, 128> buffer;
    while (fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
        result += buffer.data();
    }
    int status = pclose(pipe);
    out_code = WIFEXITED(status) ? WEXITSTATUS(status) : status;
#endif
    return result;
}

//------------------ cache_root: directory that keeps built programs between runs
static fs::path cache_root()
{
    if (const char *d = std::getenv("CLX_CACHE_DIR"); d && *d)
        return fs::path(d);
#ifdef _WIN32
    if (const char *d = std::getenv("LOCALAPPDATA"); d && *d)
        return fs::path(d) / "clx" / "cache";
#else
    if (const char *d = std::getenv("XDG_CACHE_HOME"); d && *d)
        return fs::path(d) / "clx";
    if (const char *h = std::getenv("HOME"); h && *h)
        return fs::path(h) / ".cache" / "clx";
#endif
    return fs::temp_directory_path() / "clx-cache";
}

//------------------ cache_enabled: CLX_NO_CACHE turns the build cache off
static bool cache_enabled()
{
    const char *off = std::getenv("CLX_NO_CACHE");
    return !(off && *off && std::string(off) != "0");
}

//------------------ fnv1a: 64-bit content hash used for cache keys
static uint64_t fnv1a(const std::string &s, uint64_t seed)
{
    uint64_t h = seed;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

//------------------ cache_key_of: 128-bit hex key for one material string
static std::string cache_key_of(const std::string &material)
{
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
        static_cast<unsigned long long>(fnv1a(material, 1469598103934665603ULL)),
        static_cast<unsigned long long>(fnv1a(material, 1099511628211ULL)));
    return buf;
}

static void append_file_stamp(std::string &out, const fs::path &p);

//------------------ append_vm_stamp: the --dynamic bridge archive, so a rebuilt VM archive reruns the build
static void append_vm_stamp(std::string &out, const fs::path &build_root, const std::vector<fs::path> &mod_search_dirs,
    const std::vector<fs::path> &lib_roots)
{
    const char *names[2] = { "libclx_lua.a", "clx_lua.lib" };
    std::vector<fs::path> dirs;
    dirs.push_back(build_root / "build" / "clx_lua");
    dirs.push_back(build_root / "lib");
    for (const auto &d : mod_search_dirs)
        dirs.push_back(d);
    for (const auto &r : lib_roots) {
        dirs.push_back(r);
        dirs.push_back(r / "clx");
    }
    std::error_code ec;
    for (const auto &d : dirs) {
        for (const char *n : names) {
            fs::path p = d / n;
            if (fs::exists(p, ec)) {
                append_file_stamp(out, p);
                return;
            }
        }
    }
}

//------------------ append_file_stamp: size and mtime of one file, so a changed toolchain misses the cache
static void append_file_stamp(std::string &out, const fs::path &p)
{
    std::error_code ec;
    auto size = fs::file_size(p, ec);
    if (ec)
        return;
    auto stamp = fs::last_write_time(p, ec);
    if (ec)
        return;
    out += p.string();
    out += ":";
    out += std::to_string(static_cast<unsigned long long>(size));
    out += ":";
    out += std::to_string(static_cast<long long>(stamp.time_since_epoch().count()));
    out += "\n";
}

//------------------ read_text_file: whole file as text, empty when it cannot be read
static std::string read_text_file(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

//------------------ cache_fetch: copy the cached artifact when its stamp is unchanged
static bool cache_fetch(const std::string &key, const fs::path &target, const std::string &stamp)
{
    std::error_code ec;
    fs::path dir = cache_root() / key;
    if (read_text_file(dir / "stamp") != stamp)
        return false;
    fs::path artifact = dir / "artifact";
    if (!fs::exists(artifact, ec))
        return false;
    fs::copy_file(artifact, target, fs::copy_options::overwrite_existing, ec);
    return !ec;
}

//------------------ cache_store: keep a successful artifact for the next run
static void cache_store(const std::string &key, const fs::path &artifact, const std::string &stamp)
{
    std::error_code ec;
    fs::path dir = cache_root() / key;
    fs::create_directories(dir, ec);
    if (ec)
        return;
    fs::copy_file(artifact, dir / "artifact", fs::copy_options::overwrite_existing, ec);
    if (ec)
        return;
    std::ofstream meta(dir / "stamp", std::ios::binary | std::ios::trunc);
    meta << stamp;
}

#ifdef _WIN32
//------------------ CLX: find_on_path - true if exe_name exists in one of the PATH directories
static bool find_on_path(const char* exe_name)
{
    const char* path = std::getenv("PATH");
    if (!path || !*path)
        return false;
    std::string entries(path);
    size_t start = 0;
    while (start <= entries.size()) {
        size_t end = entries.find(';', start);
        if (end == std::string::npos)
            end = entries.size();
        std::string dir = entries.substr(start, end - start);
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"')
            dir = dir.substr(1, dir.size() - 2);
        if (dir.empty()) {
            start = end + 1;
            continue;
        }
        if (dir.back() != '\\' && dir.back() != '/')
            dir += '\\';
        std::error_code ec;
        if (fs::exists(dir + exe_name, ec))
            return true;
        start = end + 1;
    }
    return false;
}
#endif

//------------------ CLX: cxx_dialect - flag dialect of a compiler executable: "MSVC", "ClangCL" or the fallback
static std::string cxx_dialect(const std::string& exe, const std::string& fallback)
{
    std::string base = fs::path(exe).filename().stem().string();
    for (auto& c : base)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (base == "cl")
        return "MSVC";
    if (base == "clang-cl")
        return "ClangCL";
    return fallback;
}

//------------------ CLX: get_compiler - resolve the C++ compiler: CLX_CXX environment
Compiler get_compiler()
{
#ifndef CLX_DEFAULT_CXX
#error "CLX_DEFAULT_CXX not defined — rebuild with CMake"
#endif
#ifndef CLX_DEFAULT_CXX_NAME
#error "CLX_DEFAULT_CXX_NAME not defined — rebuild with CMake"
#endif
    if (const char* env = std::getenv("CLX_CXX"); env && *env)
        return { cxx_dialect(env, "Clang"), std::string(env) };
    fs::path embedded(CLX_DEFAULT_CXX);
#ifdef _WIN32
    std::string embedded_name = embedded.filename().string();
    for (auto& c : embedded_name)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (embedded_name == "cl" || embedded_name == "cl.exe") {
        const char* include_env = std::getenv("INCLUDE");
        if (find_on_path("cl.exe") || !include_env || !*include_env)
            return { "MSVC", "cl" };
    }
#endif
    if (embedded.is_absolute() && !fs::exists(embedded)) {
#ifdef _WIN32
        bool embedded_clang_cl = embedded_name.rfind("clang-cl", 0) == 0;
        const char* candidates[2];
        if (embedded_clang_cl) {
            candidates[0] = "clang-cl";
            candidates[1] = "cl";
        } else {
            candidates[0] = "cl";
            candidates[1] = "clang-cl";
        }
        for (const char* candidate : candidates) {
            std::string probe = std::string(candidate) + ".exe";
            if (find_on_path(probe.c_str()))
                return { cxx_dialect(candidate, "MSVC"), candidate };
        }
        return { cxx_dialect(candidates[0], "MSVC"), candidates[0] };
#else
        return { CLX_DEFAULT_CXX_NAME, "c++" };
#endif
    }
    return { cxx_dialect(CLX_DEFAULT_CXX, CLX_DEFAULT_CXX_NAME), CLX_DEFAULT_CXX };
}

//------------------ CLX: print_help - displays usage information
void print_help()
{
    std::cout << "Usage: clx [options] <file.lua> [<compiler-options>]\n\n"
              << "clx Compiler Options:\n"
              << "  -o, --output <name>   Specify output file name\n"
              << "  --executable          Build executable (default)\n"
              << "  --object              Compile to object file (.o/.obj)\n"
              << "  --static              Compile to static library (.a/.lib)\n"
              << "  --shared              Compile one .lua file to a loadable module (.so/.dll)\n"
              << "  --debug               Enable debug symbols\n"
              << "  --size                Optimize for size (default)\n"
              << "  --fast                Optimize for speed\n"
              << "  --cpp                 Generate C++ source file and exit\n"
              << "  --minimal             Link base + package only; add std modules with --modules string,io,...\n"
              << "  --modules <a,b>       Link std modules (string,table,math,io,os,utf8,coroutine)\n"
              << "                        or precompiled user archives\n"
              << "  --dynamic             Link the embedded Lua 5.5 VM (load/loadfile/dofile)\n"
              << "  --version             Print version and exit\n"
              << "  --cxx                 Print the C++ compiler dialect and path clx drives\n"
              << "  --help                Display this help message\n\n"
              << "Compiler Options:\n"
              << "  Any options starting with '-' not recognized by clx are passed to the C++ compiler.\n"
              << "  Default optimization flags are always applied first; your options are appended\n"
              << "  after them, so the last flag wins. Example: clx file.lua -O3 -march=native\n";
}

//------------------ CLX: main - entry point, parses CLI arguments, compiles Lua to C++, links output
int main(int argc, char* argv[])
{
    if (argc < 2) {
        print_help();
        return 1;
    }

    std::vector<std::string> input_files;
    std::vector<std::string> cc_options;
    BuildMode mode = BuildMode::Executable;
    std::string custom_output_name = "";
    bool debug_mode = false;
    bool size_mode = true;
    bool emit_cpp = false;
    bool minimal_active = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "--help") {
            print_help();
            return 0;
        } else if (arg == "--version") {
            std::cout << "clx " CLX_VERSION "\nMIT License - Copyright (c) 2026 Tine Samir\n";
            return 0;
        } else if (arg == "--cxx") {
            Compiler cxx = get_compiler();
            std::cout << cxx.name;
            if (!cxx.cmd.empty())
                std::cout << " (" << cxx.cmd << ")";
            std::cout << "\n";
            return 0;
        } else if (arg == "--output" || arg == "-o") {
            if (i + 1 < argc)
                custom_output_name = argv[++i];
        } else if (arg == "--minimal") {
            minimal_active = true;
        } else if (arg == "--dynamic") {
            dynamic_loading_enabled = true;
        } else if (arg == "--modules") {
            if (i + 1 < argc) {
                std::string mods = argv[++i];
                size_t pos = 0;
                while ((pos = mods.find(',')) != std::string::npos) {
                    precompiled_modules.push_back(mods.substr(0, pos));
                    mods.erase(0, pos + 1);
                }
                if (!mods.empty()) {
                    precompiled_modules.push_back(mods);
                }
                {
                    std::vector<std::string> seen;
                    for (auto& m : precompiled_modules) {
                        if (std::find(seen.begin(), seen.end(), m) == seen.end())
                            seen.push_back(m);
                    }
                    precompiled_modules.swap(seen);
                    for (auto& m : precompiled_modules) {
                        if (is_std_module(m) && std::find(std_modules.begin(), std_modules.end(), m) == std_modules.end())
                            std_modules.push_back(m);
                    }
                    std::vector<std::string> user_only;
                    for (auto& m : precompiled_modules) {
                        if (!is_std_module(m))
                            user_only.push_back(m);
                    }
                    precompiled_modules.swap(user_only);
                }
            }
        } else if (arg == "--object") {
            mode = BuildMode::Object;
        } else if (arg == "--static") {
            mode = BuildMode::Static;
        } else if (arg == "--shared") {
            mode = BuildMode::Shared;
        } else if (arg == "--executable") {
            mode = BuildMode::Executable;
        } else if (arg == "--debug") {
            debug_mode = true;
        } else if (arg == "--fast") {
            size_mode = false;
        } else if (arg == "--size") {
            size_mode = true;
        } else if (arg == "--cpp") {
            emit_cpp = true;
        } else if (arg.rfind("-", 0) == 0
#ifdef _WIN32
            || arg.rfind("/", 0) == 0
#endif
        ) {
            cc_options.push_back(arg);
        } else {
            input_files.push_back(arg);
        }
    }

    if (debug_mode)
        size_mode = false;

    bool dce_mode = (mode == BuildMode::Executable && !debug_mode);

    if (input_files.empty()) {
        std::cerr << "Error: No input file specified.\n";
        return 1;
    }

    if (mode == BuildMode::Shared) {
        if (input_files.size() != 1) {
            std::cerr << "Error: --shared builds one module; pass exactly one .lua file.\n";
            return 1;
        }
        if (fs::path(input_files[0]).extension() != ".lua") {
            std::cerr << "Error: --shared builds a Lua module; the input must be a .lua file.\n";
            return 1;
        }
        if (!precompiled_modules.empty()) {
            std::cerr << "Error: --modules cannot go into a shared module; link them into the program instead.\n";
            return 1;
        }
    }

    Compiler cc = get_compiler();
    if (cc.cmd.empty()) {
        std::cerr << "Error: No C++ compiler found.\n";
        return 2;
    }

    std::string cc_compile_str = "";
    std::string cc_link_str = "";
    bool link_seen = false;
    for (const auto& opt : cc_options) {
        if (opt == "/link") {
            link_seen = true;
            continue;
        }
        if (link_seen)
            cc_link_str += " " + opt;
        else
            cc_compile_str += " " + opt;
    }
    if (!link_seen) {
        cc_link_str = cc_compile_str;
        cc_compile_str = "";
    }
    std::string cc_options_str = cc_compile_str + cc_link_str;

    const bool is_clang_cl = cc.name == "ClangCL";
    const bool msvc_dialect = is_clang_cl || cc.name == "MSVC";
    if (link_seen && !msvc_dialect) {
        std::cerr << "Error: /link options need an MSVC-style compiler (cl/clang-cl), but this clx drives " << cc.name
                  << ". Pass link flags directly instead (e.g. -mwindows, -lws2_32).\n";
        return 1;
    }

    std::string opt_flags;
    std::string msvc_opt_flags;
    std::string gcc_dce_cl = dce_mode ? " -ffunction-sections -fdata-sections" : "";
    std::string gcc_dce_link = dce_mode
#ifdef __APPLE__
        ? " -Wl,-dead_strip"
#else
        ? " -Wl,--gc-sections"
#endif
        : "";
    std::string gcc_strip_link =
#ifndef __APPLE__
        debug_mode ? "" : " -s"
#else

        debug_mode ? "" : " -Wl,-x"
#endif
        ;
    std::string msvc_dce_cl = dce_mode ? " /Gy" : "";
    std::string msvc_dce_link;
    if (dce_mode)
        msvc_dce_link = is_clang_cl ? " /link /OPT:REF /OPT:ICF" : " /link /LTCG /OPT:REF /OPT:ICF";

    std::string msvc_stack;
    std::string gcc_stack;
    if (mode == BuildMode::Executable) {
        std::string lower_opts = cc_options_str;
        for (auto& c : lower_opts)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool user_stack = lower_opts.find("/stack") != std::string::npos
            || lower_opts.find("--stack") != std::string::npos;
        if (!user_stack) {
            msvc_stack = (dce_mode || link_seen) ? " /STACK:0x800000" : " /link /STACK:0x800000";
            gcc_stack = " -Wl,--stack,8388608";
        }
    }

    std::string msvc_wpo = is_clang_cl ? "" : " /GL";
    if (debug_mode) {
        opt_flags = "-O0 -g";
        msvc_opt_flags = "/Od /Zi /MDd /EHsc /utf-8";
    } else if (size_mode) {
        opt_flags = (cc.name == "GNU")
            ? "-O1 -foptimize-sibling-calls -fno-inline-functions -fvisibility=hidden"
            : "-Os -fno-inline-functions -fvisibility=hidden";
        opt_flags += " -DCLX_INLINE_HOT=inline";
#ifndef _WIN32
        opt_flags += " -flto=auto";
#endif
        msvc_opt_flags = "/O1 /Ob0" + msvc_wpo + " /GR- /MD /EHsc /GS- /fp:precise /Gw /Gy /utf-8 /DCLX_INLINE_HOT=inline";
    } else {
#ifdef _WIN32
        opt_flags = "-O3 -fvisibility=hidden";
#else
        opt_flags = "-O3 -flto=auto -fvisibility=hidden";
#endif
        msvc_opt_flags = "/O2 /Ot" + msvc_wpo + " /GR- /MD /EHsc /GS- /fp:precise /Gw /Gy /utf-8";
    }

#ifndef CLX_ARCH_GCC_FLAG
#define CLX_ARCH_GCC_FLAG ""
#endif
#ifndef CLX_ARCH_MSVC_FLAG
#define CLX_ARCH_MSVC_FLAG ""
#endif
    {
        std::string clx_arch_gcc = CLX_ARCH_GCC_FLAG;
        std::string clx_arch_msvc = CLX_ARCH_MSVC_FLAG;
        bool user_overrode_arch = cc_options_str.find("-mavx") != std::string::npos
            || cc_options_str.find("-msse") != std::string::npos || cc_options_str.find("-march=") != std::string::npos
            || cc_options_str.find("-mcpu=") != std::string::npos || cc_options_str.find("/arch:") != std::string::npos
            || cc_options_str.find("-arch") != std::string::npos;
        if (!user_overrode_arch) {
            if (!clx_arch_gcc.empty()) {
                opt_flags += " " + clx_arch_gcc;
            }
            if (!clx_arch_msvc.empty()) {
                msvc_opt_flags += " " + clx_arch_msvc;
            }
        }
    }

    std::string output_name
        = custom_output_name.empty() ? fs::path(input_files[0]).stem().string() : custom_output_name;

    if (fs::path(output_name).extension() == ".exe") {
        output_name = fs::path(output_name).replace_extension().string();
    }

    std::vector<std::string> cpp_files;

    //------------------ Install roots — computed before codegen so module archives can be classified
    fs::path exe_dir;
#ifdef _WIN32
    char path_buffer[MAX_PATH];
    GetModuleFileNameA(NULL, path_buffer, MAX_PATH);
    exe_dir = fs::path(path_buffer).parent_path();
#else
    {
        char buf[4096];
        ssize_t len = -1;
#ifdef __APPLE__
        uint32_t bufsize = sizeof(buf);
        if (_NSGetExecutablePath(buf, &bufsize) == 0) {
            char real[4096];
            if (realpath(buf, real)) {
                len = static_cast<ssize_t>(strlen(real));
                memcpy(buf, real, static_cast<size_t>(len) + 1);
            } else {
                len = static_cast<ssize_t>(bufsize > sizeof(buf) ? sizeof(buf) : bufsize);
            }
        }
#else
        len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
#endif
        if (len != -1) {
            buf[len] = '\0';
            exe_dir = fs::path(buf).parent_path();
        } else {
            exe_dir = fs::absolute(fs::path(argv[0])).parent_path();
        }
    }
#endif
    fs::path build_root = exe_dir.parent_path();
    auto lib_roots = clx_lib_roots(exe_dir, build_root);

    std::vector<fs::path> mod_search_dirs;
    mod_search_dirs.push_back(fs::current_path());
    for (const auto& root : lib_roots) {
        fs::path p = root / "clx";
        if (fs::exists(p))
            mod_search_dirs.push_back(p);
    }
    {
        fs::path p = build_root / "lib" / "clx";
        if (fs::exists(p))
            mod_search_dirs.push_back(p);
    }
    for (const auto& opt : cc_options) {
        if (opt.size() > 2 && opt[0] == '-' && opt[1] == 'L') {
            std::string dir = opt.substr(2);
            if (!dir.empty() && fs::is_directory(dir))
                mod_search_dirs.push_back(fs::path(dir));
        }
    }

    //------------------ Module archives: locate once, then classify C++ vs C entry points
    std::map<std::string, fs::path> module_archives;
    std::map<std::string, ModuleLinkKind> module_kinds;
    for (const auto& mod : precompiled_modules) {
        if (module_archives.count(mod))
            continue;
        std::string exts[2] = { msvc_dialect ? ".lib" : ".a", msvc_dialect ? ".a" : ".lib" };
        fs::path resolved;
        for (const auto& dir : mod_search_dirs) {
            for (const auto& ext : exts) {
                if (fs::exists(dir / (mod + ext))) {
                    resolved = dir / (mod + ext);
                    break;
                }
            }
            if (!resolved.empty())
                break;
        }
        module_archives[mod] = resolved;
        module_kinds[mod] = clx_scan_module_kind(
            resolved.empty() ? fs::path(mod + exts[0]) : resolved, mod);
    }

    //------------------ all_referenced_globals: unioned across input modules, driving the filtered std open sequence
    std::set<std::string> all_referenced_globals;
    bool any_dynamic_env = false;
    //------------------ string_field_access: a field read or write can reach the string metatable
    bool string_field_access = false;
    //------------------ link_ast_simple: true while every AST node is supported by the lite table component
    bool link_ast_simple = true;

    //------------------ input cache: identical sources and options reuse the last successful build
    std::string input_stamp;
    std::string input_key;
    fs::path cached_output = output_name;
#ifdef _WIN32
    if (cached_output.extension() != ".exe")
        cached_output += ".exe";
#endif
    if (mode == BuildMode::Executable && !emit_cpp && cache_enabled()) {
        input_stamp = std::string("clx ") + CLX_VERSION + "\n" + cc.name + "\n" + cc.cmd + "\n";
        for (const auto& opt : cc_options)
            input_stamp += "opt " + opt + "\n";
        input_stamp += std::string("minimal ") + (minimal_active ? "1" : "0") + "\n";
        input_stamp += std::string("dynamic ") + (dynamic_loading_enabled ? "1" : "0") + "\n";
        input_stamp += std::string("size ") + (size_mode ? "1" : "0") + "\n";
        input_stamp += std::string("debug ") + (debug_mode ? "1" : "0") + "\n";
        for (const auto& m : precompiled_modules)
            input_stamp += "mod " + m + "\n";
        for (const auto& m : std_modules)
            input_stamp += "std " + m + "\n";
        for (const auto& f : input_files) {
            input_stamp += "file " + f + "\n";
            input_stamp += read_text_file(f);
            input_stamp += "\n";
        }
        std::error_code ec;
        for (const auto& root : lib_roots) {
            if (!fs::is_directory(root, ec))
                continue;
            for (const auto& e : fs::directory_iterator(root, ec)) {
                std::string n = e.path().filename().string();
                if (e.is_regular_file() && n.rfind("libclx", 0) == 0)
                    append_file_stamp(input_stamp, e.path());
            }
        }
        for (const auto& kv : module_archives)
            if (!kv.second.empty())
                append_file_stamp(input_stamp, kv.second);
        if (dynamic_loading_enabled)
            append_vm_stamp(input_stamp, build_root, mod_search_dirs, lib_roots);
        append_file_stamp(input_stamp, exe_dir / "clx");
        fs::path inc_dir = build_root / "include";
        if (fs::is_directory(inc_dir, ec)) {
            for (const auto& e : fs::directory_iterator(inc_dir, ec)) {
                if (e.is_regular_file() && e.path().extension() == ".h")
                    append_file_stamp(input_stamp, e.path());
            }
        }
        input_key = cache_key_of(input_stamp);
        if (cache_fetch(input_key, cached_output, input_stamp))
            return 0;
    }

    std::vector<std::set<std::string>> per_file_global_writes(input_files.size());
    bool globals_dynamic = !precompiled_modules.empty() || dynamic_loading_enabled;
    if (input_files.size() > 1) {
        for (size_t fi = 0; fi < input_files.size(); ++fi) {
            std::ifstream t(input_files[fi]);
            if (!t.is_open())
                continue;
            std::string source((std::istreambuf_iterator<char>(t)), std::istreambuf_iterator<char>());
            if (source.size() >= 3 && (unsigned char)source[0] == 0xEF && (unsigned char)source[1] == 0xBB
                && (unsigned char)source[2] == 0xBF) {
                source.erase(0, 3);
            }
            clx::ASTContext scan_ctx;
            clx::Parser scan_parser(source.c_str(), input_files[fi].c_str(), scan_ctx);
            try {
                uint32_t scan_root = scan_parser.parse();
                clx_scan_globals(scan_ctx, scan_root, per_file_global_writes[fi], globals_dynamic);
            } catch (const std::exception&) {
            }
        }
    }
    std::set<std::string> all_global_writes;
    for (const auto& s : per_file_global_writes)
        all_global_writes.insert(s.begin(), s.end());

    for (size_t fi = 0; fi < input_files.size(); ++fi) {
        const auto& input_file = input_files[fi];
        std::ifstream t(input_file);
        if (!t.is_open()) {
            std::cerr << "Error: Cannot open input file " << input_file << "\n";
            return 1;
        }
        std::string source((std::istreambuf_iterator<char>(t)), std::istreambuf_iterator<char>());

        if (source.size() >= 3 && (unsigned char)source[0] == 0xEF && (unsigned char)source[1] == 0xBB
            && (unsigned char)source[2] == 0xBF) {
            source.erase(0, 3);
        }

        fs::path p_input(input_file);
        std::string generic_input_path = p_input.generic_string();

        clx::ASTContext ctx;
        clx::Parser parser(source.c_str(), generic_input_path.c_str(), ctx);
        uint32_t root = 0xFFFFFFFF;
        try {
            root = parser.parse();
        } catch (const std::exception& e) {
            std::cerr << e.what() << "\n";
            return 1;
        }

        std::string module_name = p_input.stem().string();

        clx::AnalysisState analysis;
        analysis.external_global_writes = all_global_writes;
        for (const auto& w : per_file_global_writes[fi])
            analysis.external_global_writes.erase(w);
        analysis.external_globals_dynamic = globals_dynamic;
        clx::Optimizer optimizer(ctx, analysis);
        optimizer.run(ctx, root);

        fs::path cpp_file;

        if (emit_cpp) {
            std::string per_name = output_name;
            if (input_files.size() > 1)
                per_name = custom_output_name.empty() ? module_name : output_name + "_" + module_name;
            fs::path cpp_dir = fs::path(per_name + ".cpp").parent_path();
            if (!cpp_dir.empty() && !fs::exists(cpp_dir))
                fs::create_directories(cpp_dir);
            cpp_file = per_name + ".cpp";
        } else {
            cpp_file = fs::temp_directory_path() / (module_name + "_tmp.cpp");
        }

        for (const auto& node : ctx.nodes) {
            switch (node.type) {
            case clx::NodeType::TableConstructor:
            case clx::NodeType::TableAccess:
            case clx::NodeType::GenericForStatement:
            case clx::NodeType::Vararg:
            case clx::NodeType::ExternFunction:
                link_ast_simple = false;
                break;
            default:
                break;
            }
            if (node.type == clx::NodeType::IntrinsicCall) {
                const char *cname = node.as.intrinsic_call.cname;
                if (!cname || (std::strcmp(cname, "__clx_type") != 0 && std::strcmp(cname, "__clx_tostring") != 0))
                    link_ast_simple = false;
            }
            if (node.type == clx::NodeType::UnaryOp && node.as.unary_op.op == static_cast<int>(clx::UnaryOp::Len))
                link_ast_simple = false;
            if (node.type == clx::NodeType::BinaryOp && node.as.bin_op.op == static_cast<int>(clx::BinaryOp::Concat))
                link_ast_simple = false;
            if (node.type == clx::NodeType::TableAccess) {
                const auto &ta = node.as.table_access;
                if (ta.table < ctx.nodes.size() && ta.key < ctx.nodes.size()) {
                    const clx::ASTNode &recv = ctx.nodes[ta.table];
                    const clx::ASTNode &key = ctx.nodes[ta.key];
                    bool recv_is_table = false;
                    if (recv.type == clx::NodeType::TableConstructor) {
                        recv_is_table = true;
                    } else if (recv.type == clx::NodeType::Identifier) {
                        std::string_view rn(recv.as.ident.name, recv.as.ident.length);
                        if (recv.as.ident.is_global) {
                            if ((clx::is_std_module_name(rn) && rn != "base") || rn == "arg")
                                recv_is_table = true;
                        } else if (analysis.table_typed_locals.count(rn) > 0) {
                            recv_is_table = true;
                        }
                    }
                    if (!recv_is_table) {
                        if (key.type == clx::NodeType::String) {
                            std::string_view kn(key.as.string.text, key.as.string.length);
                            if (clx::builtin_lookup("string", kn) != nullptr)
                                string_field_access = true;
                        } else if (key.type != clx::NodeType::Integer && key.type != clx::NodeType::Number
                            && key.type != clx::NodeType::TrueLiteral && key.type != clx::NodeType::FalseLiteral
                            && key.type != clx::NodeType::NilLiteral) {
                            string_field_access = true;
                        }
                    }
                }
            }
        }
        clx::CodeEmitter emitter(ctx, cpp_file.string().c_str(), analysis);
        try {
            emitter.emit(root, module_name, mode == BuildMode::Shared);
        } catch (const std::exception& e) {
            std::cerr << e.what() << "\n";
            return 1;
        }
        for (const auto& g : analysis.referenced_globals)
            all_referenced_globals.insert(g);
        any_dynamic_env = any_dynamic_env || analysis.uses_dynamic_env;
        cpp_files.push_back(cpp_file.string());
    }

    //------------------ adaptive runtime linking: choose link-level runtime components from all input scripts. every executable build mode selects only the components the scripts need (tiny environment table + no-GC stubs + main-thread object).
    bool startup_full_open = !precompiled_modules.empty() || dynamic_loading_enabled || any_dynamic_env
        || all_referenced_globals.count("require") > 0 || all_referenced_globals.count("package") > 0;
    bool link_globals_full = any_dynamic_env;
    bool link_globals_coroutine = all_referenced_globals.count("coroutine") > 0;
    {
        static const char* kFullProfileGlobals[] = {
            "require", "package", "collectgarbage", "setmetatable", "getmetatable",
            "rawequal", "rawget", "rawset", "rawlen", "pcall", "xpcall", "select",
            "next", "pairs", "ipairs", "load", "loadstring", "loadfile", "dofile",
            "getfenv", "setfenv", "_G", "_ENV", "arg",
            "string", "table", "math", "io", "os", "utf8", "coroutine", "debug", nullptr
        };
        for (const auto& g : all_referenced_globals) {
            for (const char** bad = kFullProfileGlobals; *bad; ++bad) {
                if (g == *bad) {
                    link_globals_full = true;
                    break;
                }
            }
        }
    }
    bool link_std_coroutine = std::find(std_modules.begin(), std_modules.end(), "coroutine") != std_modules.end();
    bool adaptive_link = mode == BuildMode::Executable;
    bool link_full_tables = !link_ast_simple || link_globals_full
        || !std_modules.empty() || !precompiled_modules.empty() || dynamic_loading_enabled;
    bool link_full_coroutine = link_globals_coroutine || link_std_coroutine
        || !precompiled_modules.empty() || dynamic_loading_enabled
        || (!minimal_active && startup_full_open);
    //------------------ lite GC is always paired with lite tables: the tiny table has no GC support
    bool use_lite_tables = adaptive_link && !link_full_tables;
    bool use_lite_threads = adaptive_link && !link_full_coroutine;
    //------------------ exported symbols are needed only when the program can load code at runtime or runs under the debugger
    bool export_dynamic = startup_full_open || debug_mode || all_referenced_globals.count("loadlib") > 0;
#ifdef __APPLE__
    std::string apple_no_lto = export_dynamic ? " -fno-lto" : "";
    std::string apple_export_flag = export_dynamic ? " -Wl,-export_dynamic" : "";
#else
    std::string apple_no_lto;
    std::string apple_export_flag;
#endif

    if (mode == BuildMode::Executable) {
        std::string main_module = fs::path(input_files[0]).stem().string();
        std::ofstream appender(cpp_files[0], std::ios::app);

        for (const auto& file : input_files) {
            std::string mod = fs::path(file).stem().string();
            appender << "\nextern clx::LValue luaopen_" << mod << "(clx::LState* L);\n";
        }
        for (const auto& file : input_files) {
            std::string m = fs::path(file).stem().string();
            auto hit = module_kinds.find(m);
            if (hit != module_kinds.end() && hit->second != ModuleLinkKind::Cpp) {
                std::cerr << "Error: input module \"" << m << "\" collides with the precompiled C module \"" << m << "\".\n";
                return 1;
            }
        }

        for (const auto& mod : precompiled_modules) {
            ModuleLinkKind kind = module_kinds.at(mod);
            if (kind == ModuleLinkKind::Cpp) {
                appender << "\nextern clx::LValue luaopen_" << clx_mod_symbol(mod) << "(clx::LState* L);\n";
            } else {
                std::string sym = (kind == ModuleLinkKind::CPrefixed) ? "clx_luaopen_" + clx_mod_symbol(mod) : "luaopen_" + clx_mod_symbol(mod);
                appender << "\nextern \"C\" int " << sym << "(struct lua_State*);\n";
                appender << "static clx::LValue clx_cmod_" << clx_mod_symbol(mod) << "(clx::LState* L) { return clx::luaapi_c_module_open(L, " << sym
                         << ", \"" << mod << "\"); }\n";
            }
        }

        if (dynamic_loading_enabled)
            appender << "extern \"C\" void clx_register_load_builtins(clx::LState *L);\n";
        appender << "int main(int argc, char* argv[]) {\n";
        //------------------ filtered std startup: register only referenced base functions, else fall back to the full open
        static const char* kBaseFns[] = { "print", "require", "error", "assert", "tostring", "tonumber",
            "rawequal", "rawget", "rawset", "rawlen", "setmetatable", "getmetatable", "collectgarbage",
            "type", "pcall", "xpcall", "warn", "next", "pairs", "ipairs", "select", nullptr };
        bool need_full = startup_full_open;
        std::set<std::string> need_base;
        if (!need_full) {
            for (const char** f = kBaseFns; *f; ++f) {
                if (all_referenced_globals.count(*f))
                    need_base.insert(*f);
            }
            if (need_base.count("pairs"))
                need_base.insert("next");
        }
        //------------------ arg table: built only when some code can observe the global "arg"
        static const char* kArgPeek[] = { "arg", "_G", "_ENV", "getfenv", "setfenv", "load", "loadstring",
            "loadfile", "dofile", "require", "debug", nullptr };
        bool need_arg = any_dynamic_env || dynamic_loading_enabled || !precompiled_modules.empty();
        for (const char** a = kArgPeek; *a && !need_arg; ++a)
            need_arg = all_referenced_globals.count(*a) > 0;
        const char* arg_args = need_arg ? "argc, argv" : "0, nullptr";
        if (need_full) {
            appender << "    clx::LState* L = clx::open(" << arg_args << ");\n";
        } else {
            appender << "    clx::LState* L = clx::open_bare(" << arg_args << ");\n";
            for (const char** f = kBaseFns; *f; ++f) {
                if (need_base.count(*f))
                    appender << "    clx::luastd_base_" << *f << "(L);\n";
            }
            if (all_referenced_globals.count("_VERSION")) {
                appender << "    { clx::LValue _g"
                             " = clx::LValue(clx::ValueType::Table, L->_G);\n";
                appender << "      clx::set_field(L, _g, \"_VERSION\", clx::string(L, \"Lua 5.5\")); }\n";
            }
        }

        if (!minimal_active) {
            if (need_full) {
                appender << "    clx::openlibs(L);\n";
            } else {
                //------------------ filtered std startup: open only the libraries this program can reach the string library/metatable is needed only for string globals, metatable inspection, or string field access
                bool need_string = string_field_access;
                static const char *const kStringLibraryGlobals[] = { "string", "getmetatable", "debug", "_G", "_ENV",
                    "getfenv", "setfenv", "load", "loadstring", "loadfile", "dofile", nullptr };
                for (const char *const *g = kStringLibraryGlobals; *g && !need_string; ++g)
                    need_string = all_referenced_globals.count(*g) > 0;
                if (!need_string)
                    need_string = std::find(std_modules.begin(), std_modules.end(), "string") != std_modules.end();
                if (need_string)
                    appender << "    clx::luastd_string(L);\n";
                static const char* kStdLibs[] = { "table", "math", "io", "os", "utf8", "coroutine", "debug", nullptr };
                for (const char** lib = kStdLibs; *lib; ++lib) {
                    if (all_referenced_globals.count(*lib))
                        appender << "    clx::luastd_" << *lib << "(L);\n";
                }
            }
        } else {
            for (auto &m : std_modules) {
                if (m != "base" && m != "package")
                    appender << "    clx::luastd_" << m << "(L);\n";
            }
            appender << "    clx::openlibs_minimal(L);\n";
        }
        if (dynamic_loading_enabled && !minimal_active) {
            appender << "    // --dynamic enabled: link libclx_lua.a (POSIX) or clx_lua.lib (Windows)\n";
            appender << "    //   In-tree: build/clx_lua/libclx_lua.a (or build/clx_lua/clx_lua.lib)\n";
            appender << "    //   Installed: <libdir>/libclx_lua.a (or <ProgramFiles>/clx/lib/clx_lua.lib)\n";
            appender << "    clx_register_load_builtins(L);\n";
        }
        appender << "    try {\n";

        for (size_t i = 1; i < input_files.size(); ++i) {
            std::string mod = fs::path(input_files[i]).stem().string();
            std::string lua_mod = input_files[i];
            size_t dot = lua_mod.rfind('.');
            if (dot != std::string::npos)
                lua_mod = lua_mod.substr(0, dot);
            for (auto& c : lua_mod)
                if (c == '/' || c == '\\')
                    c = '.';
            appender << "        L->register_module(\"" << lua_mod << "\", luaopen_" << mod << ");\n";
            if (lua_mod != mod)
                appender << "        L->register_module(\"" << mod << "\", luaopen_" << mod << ");\n";
        }
        for (const auto& mod : precompiled_modules) {
            ModuleLinkKind kind = module_kinds.at(mod);
            appender << "        {\n";
            if (kind == ModuleLinkKind::Cpp) {
                appender << "            clx::LValue _m = luaopen_" << clx_mod_symbol(mod) << "(L);\n";
                appender << "            L->register_loaded_module(\"" << mod << "\", _m);\n";
                appender << "            L->register_module(\"" << mod << "\", luaopen_" << clx_mod_symbol(mod) << ");\n";
            } else {
                appender << "            clx::LValue _m = clx_cmod_" << clx_mod_symbol(mod) << "(L);\n";
                appender << "            L->register_loaded_module(\"" << mod << "\", _m);\n";
                appender << "            L->register_module(\"" << mod << "\", clx_cmod_" << clx_mod_symbol(mod) << ");\n";
            }
            appender << "        }\n";
        }

        appender << "        luaopen_" << main_module << "(L);\n";

        appender << "    } catch (const clx::LRuntimeException& e) {\n";
        appender << "        std::fprintf(stderr, \"%s\\n\", e.what());\n";
        appender << "        clx::close(L);\n";
        appender << "        return 1;\n";
        appender << "    } catch (const std::exception& e) {\n";
        appender << "        std::fprintf(stderr, \"C++ Fatal Error: %s\\n\", e.what());\n";
        appender << "        clx::close(L);\n";
        appender << "        return 1;\n";
        appender << "    }\n";
        appender << "    clx::close(L);\n";
        appender << "    return 0;\n";
        appender << "}\n";
    }

    if (emit_cpp) {
        return 0;
    }

    std::string include_opt;
    std::string lib_link;
    std::string runtime_lib_dir;

    fs::path include_dir;
    if (!fs::exists(build_root / "include")) {
        auto inst_incl = clx_install_includedir();
        if (!inst_incl.empty()) {
            include_dir = inst_incl.is_absolute() ? inst_incl : clx_install_prefix() / inst_incl;
        }
    } else {
        include_dir = build_root / "include";
    }
    if (include_dir.empty() || !fs::exists(include_dir))
        include_dir = fs::current_path() / "include";

#ifdef _WIN32
    std::string include_path = fs::exists(include_dir) ? include_dir.string() : "include";
    if (msvc_dialect)
        include_opt = " /I\"" + include_path + "\"";
    else
        include_opt = " -I \"" + include_path + "\"";
#else
    include_opt = " -I " + (fs::exists(include_dir) ? include_dir.string() : "include");
#endif

    //------------------ Runtime library link line, from the same lib roots
    {
#ifdef _WIN32
        std::string lib_file;
        if (msvc_dialect)
            lib_file = size_mode ? "clx_size.lib" : "clx.lib";
        else
            lib_file = size_mode ? "libclx_size.a" : "libclx.a";
        fs::path lib_path;
        bool found = false;
        for (const auto& root : lib_roots) {
            lib_path = root / "Release" / lib_file;
            if (fs::exists(lib_path)) {
                found = true;
                break;
            }
            lib_path = root / lib_file;
            if (fs::exists(lib_path)) {
                found = true;
                break;
            }
        }
        if (!found) {
            lib_path = build_root / "lib" / lib_file;
            if (fs::exists(lib_path))
                found = true;
        }
        runtime_lib_dir = found ? lib_path.parent_path().string() : std::string();
#else
        std::string lib_file = size_mode ? "libclx_size.a" : "libclx.a";
        std::string lib_dir;
        for (const auto& root : lib_roots) {
            if (fs::exists(root / lib_file)) {
                lib_dir = root.string();
                break;
            }
        }
        runtime_lib_dir = lib_dir;
#endif
        //------------------ lite objects go before the core archive, so the linker picks them first
        std::string lite_objs;
        auto find_lite_obj = [&](const std::string &name) -> fs::path {
            std::vector<fs::path> dirs;
            if (!runtime_lib_dir.empty()) {
                dirs.push_back(fs::path(runtime_lib_dir) / "clx");
                dirs.push_back(fs::path(runtime_lib_dir));
            }
            for (const auto &root : lib_roots) {
                dirs.push_back(root / "clx");
                dirs.push_back(root);
            }
            for (const auto &d : dirs) {
                fs::path cand = d / name;
                if (fs::exists(cand))
                    return cand;
            }
            return fs::path();
        };
        const std::string suffix = size_mode ? "_size" : "";
#ifdef _WIN32
        const std::string lite_prefix = "clx_link_";
        const std::string lite_ext = ".obj";
#else
        const std::string lite_prefix = "libclx_link_";
        const std::string lite_ext = ".o";
#endif
        auto lite_path = [&](const char *name) {
            return find_lite_obj(lite_prefix + name + suffix + lite_ext);
        };
        if (use_lite_tables) {
            fs::path p1 = lite_path("tables");
            fs::path p2 = lite_path("gc");
            if (!p1.empty() && !p2.empty())
                lite_objs = " \"" + p1.string() + "\" \"" + p2.string() + "\"";
        }
        if (use_lite_threads) {
            fs::path p = lite_path("threads");
            if (!p.empty())
                lite_objs += " \"" + p.string() + "\"";
        }
#ifdef _WIN32
        if (found)
            lib_link = lite_objs + " \"" + lib_path.string() + "\"";
        else
            lib_link = msvc_dialect ? " \"clx.lib\"" : (size_mode ? " -lclx_size" : " -lclx");
#elif defined(__APPLE__)
        lib_link = lite_objs + (lib_dir.empty() ? (size_mode ? " -lclx_size" : " -lclx")
                                   : " -L " + lib_dir + (size_mode ? " -lclx_size" : " -lclx"));
#else
        lib_link = lite_objs + (lib_dir.empty() ? " -l:" + lib_file : " -L " + lib_dir + " -l:" + lib_file);
#endif
    }

    //------------------ Lua 5.5 C API bridge archive, linked only when a precompiled C module needs it
    {
        bool need_capi = false;
        for (const auto& kind : module_kinds) {
            if (kind.second != ModuleLinkKind::Cpp) {
                need_capi = true;
                break;
            }
        }
        if (need_capi) {
#ifdef _WIN32
            std::string capi_file;
            if (msvc_dialect)
                capi_file = size_mode ? "clx_capi_size.lib" : "clx_capi.lib";
            else
                capi_file = size_mode ? "libclx_capi_size.a" : "libclx_capi.a";
            fs::path capi_path = fs::path(runtime_lib_dir) / capi_file;
            if (!fs::exists(capi_path))
                capi_path = build_root / "Release" / capi_file;
            if (!fs::exists(capi_path))
                capi_path = build_root / "lib" / capi_file;
            lib_link += " \"" + capi_path.string() + "\"";
#else
            std::string capi_file = size_mode ? "libclx_capi_size.a" : "libclx_capi.a";
            bool found = !runtime_lib_dir.empty() && fs::exists(fs::path(runtime_lib_dir) / capi_file);
#ifdef __APPLE__
            lib_link += found ? " -L " + runtime_lib_dir + (size_mode ? " -lclx_capi_size" : " -lclx_capi")
                              : (size_mode ? " -lclx_capi_size" : " -lclx_capi");
#else
            lib_link += found ? " -L " + runtime_lib_dir + " -l:" + capi_file : " -l:" + capi_file;
#endif
#endif
        }
    }

    //------------------ std module archives: base + package always, the rest for full builds or --modules <name>
    {
        std::vector<std::string> want = { "base", "package" };
        if (!minimal_active) {
            for (const char *s : kStdModules) {
                if (std::string(s) != "base" && std::string(s) != "package")
                    want.push_back(s);
            }
        } else {
            for (auto &m : std_modules) {
                if (m != "base" && m != "package")
                    want.push_back(m);
            }
        }
        std::vector<fs::path> cand_dirs;
        if (!runtime_lib_dir.empty()) {
            cand_dirs.push_back(fs::path(runtime_lib_dir) / "clx");
#ifdef _WIN32
            cand_dirs.push_back(fs::path(runtime_lib_dir) / "clx" / "Release");
#endif
            cand_dirs.push_back(fs::path(runtime_lib_dir));
        }
        for (auto &m : want) {
            std::string fname = std_module_archive(m, size_mode, msvc_dialect);
            fs::path found;
            for (auto &d : cand_dirs) {
                if (fs::exists(d / fname)) {
                    found = d / fname;
                    break;
                }
            }
            if (found.empty()) {
                std::cerr << "Error: std module \"" << m << "\" archive " << fname
                          << " not found next to the runtime library"
                          << (runtime_lib_dir.empty() ? "" : std::string(" (") + runtime_lib_dir + "/clx)") << ".\n"
                          << "  Rebuild and install clx so <libdir>/clx/" << fname << " exists.\n";
                return 1;
            }
            lib_link += " \"" + found.string() + "\"";
        }
    }

    std::string all_cpp_files = "";
    for (const auto& f : cpp_files) {
        all_cpp_files += "\"" + f + "\" ";
    }
    //------------------ cpp_inputs_len: how much of all_cpp_files is generated source, so the module archives after it stay
    size_t cpp_inputs_len = all_cpp_files.size();

    std::string obj_files;
    for (const auto& f : cpp_files) {
        obj_files += fs::path(f).stem().string() + ".o ";
    }

    for (const auto& mod : precompiled_modules) {
        std::string exts[2] = { msvc_dialect ? ".lib" : ".a", msvc_dialect ? ".a" : ".lib" };
        bool found = false;
        for (const auto& dir : mod_search_dirs) {
            for (const auto& ext : exts) {
                fs::path full = dir / (mod + ext);
                if (fs::exists(full)) {
                    if (dir == fs::current_path())
                        all_cpp_files += "\"" + (mod + ext) + "\" ";
                    else
                        all_cpp_files += "\"" + fs::absolute(full).string() + "\" ";
                    found = true;
                    break;
                }
            }
            if (found)
                break;
        }
        if (!found) {
            std::cerr << "Error: Cannot find module \"" << mod << "\" (tried " << mod << exts[0] << " and "
                      << mod << exts[1] << " in the current directory and module search paths).\n";
            return 1;
        }
    }

    if (dynamic_loading_enabled) {
#if defined(__APPLE__) || defined(__linux__) || defined(__unix__)

        std::vector<std::string> lua_search_dirs;
        lua_search_dirs.push_back((build_root / "build" / "clx_lua").string());
        for (const auto& opt : cc_options) {
            if (opt.size() > 2 && opt[0] == '-' && opt[1] == 'L') {
                std::string dir = opt.substr(2);
                if (!dir.empty())
                    lua_search_dirs.push_back(dir);
            }
        }
        for (const auto& dir : mod_search_dirs)
            lua_search_dirs.push_back(dir.string());
        for (const auto& root : lib_roots)
            lua_search_dirs.push_back(root.string());

        std::string found_bridge_lib;
        std::string found_bare_lua_lib;
        for (const auto& dir : lua_search_dirs) {
            fs::path p_bridge = fs::path(dir) / "libclx_lua.a";
            if (fs::exists(p_bridge) && found_bridge_lib.empty())
                found_bridge_lib = fs::absolute(p_bridge).string();
            fs::path p_bare = fs::path(dir) / "liblua.a";
            if (fs::exists(p_bare) && found_bare_lua_lib.empty())
                found_bare_lua_lib = fs::absolute(p_bare).string();
        }

        if (!found_bridge_lib.empty()) {
            lib_link += " \"" + found_bridge_lib + "\"";
        } else if (!found_bare_lua_lib.empty()) {

            std::cerr << "clx: --dynamic requires libclx_lua.a (vendored Lua 5.5 + "
                      << "clx bridge). Found a bare liblua.a at " << found_bare_lua_lib
                      << " but it does not define clx_register_load_builtins.\n"
                      << "Fix:\n"
                      << "  - Run `cmake --build build -j` to build clx_lua (libclx_lua.a), OR\n"
                      << "  - Configure clx with -DCLX_LUA_SOURCES_DIR=/path/to/lua-5.5/src, OR\n"
                      << "  - Drop --dynamic if you don't need load/loadfile/dofile.\n";
            return 1;
        } else {
            std::cerr << "clx: --dynamic requires libclx_lua.a (vendored Lua 5.5 + "
                      << "clx bridge). Could not find it in:\n";
            for (const auto& dir : lua_search_dirs)
                std::cerr << "  " << dir << "/\n";
            std::cerr << "Fix:\n"
                      << "  - Run `cmake --build build -j` to build clx_lua (libclx_lua.a), OR\n"
                      << "  - Configure clx with -DCLX_LUA_SOURCES_DIR=/path/to/lua-5.5/src, OR\n"
                      << "  - Drop --dynamic if you don't need load/loadfile/dofile.\n";
            return 1;
        }
#elif _WIN32

        std::vector<fs::path> lua_win_search_dirs;
        lua_win_search_dirs.push_back(fs::path(input_files[0]).parent_path());
        lua_win_search_dirs.push_back(build_root / "build" / "clx_lua");
        lua_win_search_dirs.push_back(build_root / "lib");
        for (const auto& dir : mod_search_dirs)
            lua_win_search_dirs.push_back(dir);
        for (const auto& root : lib_roots)
            lua_win_search_dirs.push_back(root);
        std::string found_bridge_lib;
        std::string bridge_lib_name = msvc_dialect ? "clx_lua.lib" : "libclx_lua.a";
        for (const auto& dir : lua_win_search_dirs) {
            fs::path p = dir / bridge_lib_name;
            if (fs::exists(p)) {
                found_bridge_lib = fs::absolute(p).string();
                break;
            }
        }
        if (found_bridge_lib.empty()) {
            std::cerr << "clx: --dynamic requires " << bridge_lib_name << " (vendored Lua 5.5 + "
                      << "clx bridge). Could not find it in:\n";
            for (const auto& dir : lua_win_search_dirs)
                std::cerr << "  " << dir.string() << "\n";
            std::cerr << "Fix:\n"
                      << "  - Run `cmake --build build` to build clx_lua, OR\n"
                      << "  - Drop --dynamic if you don't need load/loadfile/dofile.\n";
            return 1;
        }
        lib_link += " \"" + found_bridge_lib + "\" ";
#endif
    }

    std::string cmd;
    if (msvc_dialect) {
        std::string tmp_dir = fs::temp_directory_path().string();
        while (!tmp_dir.empty() && (tmp_dir.back() == '\\' || tmp_dir.back() == '/'))
            tmp_dir.pop_back();

        std::string librarian = "lib";
#ifdef _WIN32
        if (is_clang_cl && !find_on_path("lib.exe") && find_on_path("llvm-lib.exe"))
            librarian = "llvm-lib";
#endif

        std::string fo_arg = " /Fo\"" + tmp_dir + "\\\\\"";
        std::string out_ext;
        if (mode != BuildMode::Object && mode != BuildMode::Static) {
            out_ext = ".exe";
            if (output_name.size() >= 4 && output_name.compare(output_name.size() - 4, 4, ".exe") == 0)
                out_ext = "";
        }
        std::string fe_arg = out_ext.empty() ? "" : " /Fe\"" + output_name + out_ext + "\"";

        std::string msvc_obj_files;
        for (const auto& f : cpp_files) {
            msvc_obj_files += "\"" + tmp_dir + "\\" + fs::path(f).stem().string() + ".obj\" ";
        }

        if (mode == BuildMode::Object) {
            cmd = cc.cmd + " /nologo /c " + msvc_opt_flags + msvc_dce_cl + " /std:c++20" + include_opt + " "
                + all_cpp_files + cc_compile_str + fo_arg;
        } else if (mode == BuildMode::Static) {
            std::string lib_out = output_name;
            if (!(lib_out.size() >= 4 && lib_out.compare(lib_out.size() - 4, 4, ".lib") == 0))
                lib_out += ".lib";
            cmd = cc.cmd + " /nologo /c " + msvc_opt_flags + msvc_dce_cl + " /std:c++20" + include_opt + " "
                + all_cpp_files + cc_compile_str + fo_arg + " && " + librarian + " /nologo /OUT:\"" + lib_out
                + "\" " + msvc_obj_files;
        } else if (mode == BuildMode::Shared) {
            //------------------ a DLL carries its own runtime copy, so the host needs no exported symbols
            std::string dll_name = output_name;
            if (!(dll_name.size() >= 4 && dll_name.compare(dll_name.size() - 4, 4, ".dll") == 0))
                dll_name += ".dll";
            cmd = cc.cmd + " /nologo /LD /DCLX_BUILD_AS_DLL " + msvc_opt_flags + " /std:c++20" + include_opt + " "
                + all_cpp_files + cc_compile_str + lib_link + " /Fe\"" + dll_name + "\"" + cc_link_str;
        } else {
            cmd = cc.cmd + " /nologo " + msvc_opt_flags + msvc_dce_cl + " /std:c++20" + include_opt + cc_compile_str
                + " " + all_cpp_files + fo_arg + lib_link + fe_arg + " " + msvc_dce_link + cc_link_str + msvc_stack;
        }
    } else {
        if (mode == BuildMode::Object)
            cmd = cc.cmd + " -c " + opt_flags + gcc_dce_cl + " -std=c++20" + include_opt + " -fPIC " + all_cpp_files
                + " -o \""
                + (fs::temp_directory_path() / (fs::path(input_files[0]).stem().string() + "_tmp.o")).string() + "\""
                + cc_options_str;
        else if (mode == BuildMode::Shared) {
            //------------------ one module as a loadable library; the running program supplies the runtime symbols
            std::string lib_name = output_name;
            bool has_ext = (lib_name.size() >= 3 && lib_name.compare(lib_name.size() - 3, 3, ".so") == 0)
                || (lib_name.size() >= 6 && lib_name.compare(lib_name.size() - 6, 6, ".dylib") == 0)
                || (lib_name.size() >= 4 && lib_name.compare(lib_name.size() - 4, 4, ".dll") == 0);
            if (!has_ext)
                lib_name += ".so";
#ifdef __APPLE__
            std::string shared_flag = " -dynamiclib -fPIC -Wl,-undefined,dynamic_lookup";
#else
            std::string shared_flag = " -shared -fPIC";
#endif
            cmd = cc.cmd + shared_flag + " " + opt_flags + " -std=c++20" + include_opt + " "
                + all_cpp_files + cc_options_str + " -o " + lib_name;
        } else if (mode == BuildMode::Static) {
            std::string ext = ".a";
            if (output_name.size() >= ext.size()
                && output_name.compare(output_name.size() - ext.size(), ext.size(), ext) == 0)
                cmd = cc.cmd + " -c " + opt_flags + gcc_dce_cl + " -std=c++20" + include_opt + " " + all_cpp_files
                    + cc_options_str + " && ar rcs " + output_name + " " + obj_files;
            else
                cmd = cc.cmd + " -c " + opt_flags + gcc_dce_cl + " -std=c++20" + include_opt + " " + all_cpp_files
                    + cc_options_str + " && ar rcs " + output_name + ".a " + obj_files;
        } else {
#ifdef _WIN32
            std::string ext = ".exe";
            if (output_name.size() >= ext.size()
                && output_name.compare(output_name.size() - ext.size(), ext.size(), ext) == 0)
                cmd = cc.cmd + " " + opt_flags + gcc_dce_cl + " -std=c++20" + include_opt + " " + all_cpp_files
                    + cc_options_str + lib_link + gcc_stack + gcc_dce_link + gcc_strip_link + " -o " + output_name;
            else
                cmd = cc.cmd + " " + opt_flags + gcc_dce_cl + " -std=c++20" + include_opt + " " + all_cpp_files
                    + cc_options_str + lib_link + gcc_stack + gcc_dce_link + gcc_strip_link + " -o " + output_name
                    + ".exe";
#else
            cmd = cc.cmd + " " + opt_flags + apple_no_lto + gcc_dce_cl + " -std=c++20" + include_opt + " " + all_cpp_files
#ifdef __APPLE__

                + cc_options_str + apple_export_flag + lib_link + gcc_dce_link + gcc_strip_link + " -o " + output_name;
#else

                + cc_options_str + lib_link + (export_dynamic ? " -rdynamic" : "") + gcc_dce_link + gcc_strip_link + " -o " + output_name;
#endif
#endif
        }
    }

#ifndef _WIN32
#endif

    int exit_code = 0;
    std::string output;
    {
        //------------------ incremental build: each generated module becomes a cached object, and only a changed module compiles
        bool split_build = mode == BuildMode::Executable && !cpp_files.empty() && cache_enabled();
        if (split_build) {
            std::string prefix;
            if (msvc_dialect)
                prefix = cc.cmd + " /nologo /c " + msvc_opt_flags + msvc_dce_cl + " /std:c++20" + include_opt + cc_compile_str;
            else
                prefix = cc.cmd + " -c " + opt_flags + apple_no_lto + gcc_dce_cl + " -std=c++20" + include_opt
                    + cc_options_str;
            std::string tool;
            std::error_code ec;
            for (const auto &e : fs::directory_iterator(include_dir, ec)) {
                if (e.is_regular_file() && e.path().extension() == ".h")
                    append_file_stamp(tool, e.path());
            }
            if (!runtime_lib_dir.empty()) {
                for (const auto &e : fs::directory_iterator(runtime_lib_dir, ec)) {
                    std::string n = e.path().filename().string();
                    if (e.is_regular_file() && n.rfind("libclx", 0) == 0)
                        append_file_stamp(tool, e.path());
                }
            }
            if (dynamic_loading_enabled)
                append_vm_stamp(tool, build_root, mod_search_dirs, lib_roots);
            std::string link_cmd = cmd;
            std::string objects;
            //------------------ split_failed: the objects or their link did not work, so the single command runs instead
            bool split_failed = false;
            for (const auto &f : cpp_files) {
                std::string material = "clx " + std::string(CLX_VERSION) + "\n" + cc.cmd + "\n" + prefix + "\n" + tool
                    + read_text_file(f);
                std::string key = cache_key_of(material);
                fs::path dir = cache_root() / key;
                fs::path obj = dir / (msvc_dialect ? "artifact.obj" : "artifact");
                if (read_text_file(dir / "stamp") != material || !fs::exists(obj, ec)) {
                    fs::create_directories(dir, ec);
                    std::string one = msvc_dialect
                        ? prefix + " /Fo\"" + obj.string() + "\" \"" + f + "\""
                        : prefix + " \"" + f + "\" -o \"" + obj.string() + "\"";
                    int code = 0;
                    std::string log = execute(one, code);
                    if (code != 0) {
                        if (msvc_dialect) {
                            fs::remove(obj, ec);
                            fs::remove(dir / "stamp", ec);
                            split_failed = true;
                            break;
                        }
                        std::cerr << (log.empty() ? std::string("clx: C++ compilation failed\n") : log + "\n");
                        exit_code = code;
                        break;
                    }
                    std::ofstream meta(dir / "stamp", std::ios::binary | std::ios::trunc);
                    meta << material;
                }
                if (msvc_dialect) {
                    objects += "\"" + obj.string() + "\" ";
                } else {
                    std::string quoted = "\"" + f + "\" ";
                    size_t at = link_cmd.find(quoted);
                    if (at != std::string::npos)
                        link_cmd.replace(at, quoted.size(), "\"" + obj.string() + "\" ");
                }
            }
            if (msvc_dialect && exit_code == 0 && !split_failed) {
                //------------------ link the cached objects with the one-shot command's libraries and link flags
                std::string fe_arg = " /Fe\"" + cached_output.string() + "\"";
                link_cmd = cc.cmd + " /nologo " + msvc_opt_flags + msvc_dce_cl + " /std:c++20" + include_opt + cc_compile_str
                    + " " + objects + all_cpp_files.substr(cpp_inputs_len) + lib_link + fe_arg + " " + msvc_dce_link
                    + cc_link_str + msvc_stack;
            }
            if (split_failed) {
                output = execute(cmd, exit_code);
            } else if (exit_code == 0) {
                output = execute(link_cmd, exit_code);
                if (msvc_dialect && exit_code != 0)
                    output = execute(cmd, exit_code);
            }
        } else {
            output = execute(cmd, exit_code);
        }
    }

    if (exit_code == 0 && mode == BuildMode::Executable && !input_key.empty())
        cache_store(input_key, cached_output, input_stamp);

    if (exit_code != 0) {
        if (!output.empty())
            std::cerr << output << std::endl;
        bool launch_failed = output.empty() || output.find(": not found") != std::string::npos
            || output.find("command not found") != std::string::npos;
        if (launch_failed) {
            std::cerr << "clx: could not run C++ compiler: \"" << cc.cmd << "\"\n";
#ifdef _WIN32
            std::cerr << "clx: install Visual Studio Build Tools (MSVC or the clang-cl/LLVM component) and run"
                         " from an \"x64 Native Tools Command Prompt\", or set CLX_CXX to a C++ compiler.\n";
#else
            std::cerr << "clx: install a C++ toolchain or set CLX_CXX to a C++ compiler.\n";
#endif
        } else {
#ifdef _WIN32
            bool missing_header = (cc.name == "MSVC" && output.find("C1083") != std::string::npos)
                || (cc.name == "ClangCL" && output.find("file not found") != std::string::npos);
            if (missing_header) {
                const char* include_env = std::getenv("INCLUDE");
                if (!include_env || !*include_env)
                    std::cerr << "clx: no MSVC/Windows SDK header environment (INCLUDE) found. Run from an"
                                 " \"x64 Native Tools Command Prompt\" (or \"Developer Command Prompt\") for your"
                                 " Visual Studio version.\n";
            }
#endif
        }
        for (const auto& f : cpp_files) {
            fs::remove(f);
            fs::path base = fs::path(f).parent_path() / fs::path(f).stem();
            fs::remove(fs::path(base.string() + ".obj"));
            fs::remove(fs::path(base.string() + ".o"));
        }
        return exit_code;
    }

    if (mode == BuildMode::Object) {
        std::string final_obj_name = output_name;
        if (fs::path(final_obj_name).extension() != ".obj" && fs::path(final_obj_name).extension() != ".o") {
#ifdef _WIN32
            final_obj_name += ".obj";
#else
            final_obj_name += ".o";
#endif
        }
        std::string module_name = fs::path(input_files[0]).stem().string();
        fs::path generated_obj = fs::temp_directory_path() / (module_name + "_tmp.obj");

        if (!fs::exists(generated_obj)) {
            generated_obj = fs::temp_directory_path() / (module_name + "_tmp.o");
        }

        if (fs::exists(generated_obj)) {
            std::error_code ec;
            fs::rename(generated_obj, final_obj_name, ec);
            if (ec) {
                fs::copy_file(generated_obj, final_obj_name, fs::copy_options::overwrite_existing, ec);
                fs::remove(generated_obj, ec);
            }
        }
    }

    for (const auto& f : cpp_files) {
        fs::remove(f);
        fs::path base = fs::path(f).parent_path() / fs::path(f).stem();
        fs::remove(fs::path(base.string() + ".obj"));
        fs::remove(fs::path(base.string() + ".o"));
    }

    return exit_code;
}