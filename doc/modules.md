# Modules in clx

Modules help you split your Lua project across multiple files. clx supports four
ways to organize and load them, all used through Lua's familiar `require()`:

- **Lua source modules** — other `.lua` files compiled together with your entry point
- **Native C++ modules** — precompiled code you link with `--modules`
- **Native C/C++ modules** — existing C code using the standard Lua 5.5 C API, the clx C++ API or the C++ high-level layer also
  linked with `--modules`
- **Loadable modules** — a native library (`.so`, `.dylib`, or `.dll`) that
  `require` loads at run time, built either from a `.lua` file with `clx --shared`
  or directly in C/C++ with the clx C++ API or the C++ high-level layer.

## Lua source modules

Pass multiple `.lua` files to clx — the **first** one is the entry point, the
rest become modules you can load with `require`:

```bash
clx main.lua mymodule.lua utils.lua --output myapp
```

Inside `main.lua`, load them by name (the filename without `.lua`):

```lua
-- main.lua
local mymodule = require("mymodule")
local utils = require("utils")

mymodule.say_hello()
utils.help()
```

When Lua calls `require("mymodule")`:

1. If `mymodule` was already loaded, the cached value is returned immediately.
2. Otherwise the module's code runs just once so your module can set up
   functions and return whatever it wants (typically a table).

There's nothing special to write — just ordinary Lua files. clx bundles them
into a single native binary, so there's nothing to copy alongside your program.

## Runtime-loaded Lua modules (`package.path`)

`require()` walks three searchers: `package.preload` first, then Lua files found
through `package.path`, then native libraries found through `package.cpath`.
Unlike stock Lua, there is no fourth Croot searcher.

The Lua-file searcher needs `--dynamic`. It compiles the file and
executes it on the embedded Lua 5.5 VM — it is *not* AOT-compiled:

```bash
clx main.lua --dynamic --output myapp
```

```lua
-- main.lua
package.path = package.path .. ";./lib/?.lua;./lib/?/init.lua"
local greet = require("greet")   -- ./lib/greet.lua, runs on the embedded VM
```

Because required files execute on the VM:

- their code is interpreted, not compiled to native code — keep hot loops in
  your AOT-compiled files;
- the value they return crosses the clx/VM boundary (copied or proxied), the
  same as any `load()`-ed chunk;
- they run on the VM's own standard libraries and globals.

Modules compiled into the binary (the previous section) and native C++ modules
(`--modules`) are found by the preload searcher first, so they always take
precedence and never touch the VM. The C searcher is last, so in a `--dynamic`
build a `.lua` file with the same name wins over a compiled library.

The C searcher needs no `--dynamic`. It loads a library built with `--shared` or using a C/C++ dynamic binary module  in every build mode; see [Loadable modules](#loadable-modules---shared).

In plain AOT builds `package.path`, `package.searchers`, and
`package.searchpath` still exist — `package.searchpath()` can locate files —
but `require` of a Lua file module reports that `--dynamic` is required.

See [Dynamic Lua](./dynamic-lua.md) for the boundary details.

## Native C++ modules

If you have existing C++ code (or want extra performance), you can compile it
into a module and link it in:

```bash
clx main.lua --modules my_native_mod
```

Your module is a C++ file that exposes a single registration function:

```cpp
// my_native_mod.cpp
#include <clx.h>

CLX_API clx::LValue luaopen_my_native_mod(clx::LState* L) {
    clx::LValue t = L->create_table();
    clx::LTable* mod = static_cast<clx::LTable*>(t.as_pointer());

    mod->bind(L, "add", [](clx::LState* L, const clx::LValue* args, size_t n) -> clx::MultiValue {
        double a = args[0].as_number();
        double b = args[1].as_number();
        return clx::MultiValue(clx::LValue(a + b));
    });

    return t;
}
```

Then compile it to a static library and link it:

```bash
# Linux/macOS
g++ -c -std=c++20 -I/path/to/clx/include my_native_mod.cpp -o my_native_mod.o
ar rcs my_native_mod.a my_native_mod.o

# Windows (MSVC)
cl /c /std:c++20 /utf-8 /I.\path\to\clx\include my_native_mod.cpp /Fomy_native_mod.obj
lib /OUT:my_native_mod.lib my_native_mod.obj

# Link with your Lua program
clx main.lua --modules my_native_mod
```

clx looks for the module (`.a` / `.lib`) in the current directory first, then a
few standard install locations. The `--modules` name is the filename without
its extension. Need more details on where it searches or how to write native
modules? See the [C++ API](./clx-api.md).

## Standard library modules

Each std module ships as its own archive — `libclx_<name>.a` on POSIX,
`clx_<name>.lib` on Windows (`_size` variants for `--size` builds) — installed
to `<libdir>/clx` (in-tree: `build/` on POSIX, `lib/clx/` on Windows). A plain
build links them all; `--minimal` links only `base` + `package`, and any other
std module comes back with `--modules`:

```bash
clx main.lua --minimal --modules string,io,math -o main
```

Executable builds also choose link-level runtime objects from the features the
compiled scripts use. Scripts that need full tables, metatables, GC, std
modules, native modules, or coroutines link the full runtime. The driver links
these objects before the core archive in every executable mode (`--size`,
`--fast`, `--debug`, and `--minimal`).

In a normal build, the standard libraries open at startup only when the program
can reach them. String literals alone do not open the string library. It opens
for a runtime reference to the `string` global (for example `local m = string`),
a string method or dynamic field access, metatable inspection, or
`--modules string`. Direct calls such as `string.upper("abc")` that compile to
runtime helpers do not open it.

Names matching a std module (`base`, `package`, `string`, `table`, `math`,
`io`, `os`, `utf8`, `coroutine`, `debug`) always resolve to the runtime's archives next
to `libclx.a`, never to a same-named user file. Using a std function without its
module (e.g. `string.format` in a bare `--minimal` build) is caught at link time as an
undefined `clx::str_format` reference — add the module and rebuild. Reaching the library
through a value instead (e.g. `local s = string; s.format(...)`, or `("x"):rep(2)`)
compiles, then fails at runtime with an index-on-nil or call-a-nil-value error.

The same rule applies to native modules: a module built against the runtime's helpers
needs the archive that implements them. `clx::str_*` — and the high level API's
`String::find`, `String::format`, `String::gsub` and friends — lives in `string`;
`clx::table_*` (`Table::sort`, `Table::concat`, `Table::insert`, `Table::remove`,
`Table::move`, `Table::unpack`, `Table::pack`) in `table`:

```bash
clx main.lua --minimal --modules my_mod,string,table -o main
```

Indexing, `size`, iteration and the numeric/string conversions live in `base`, so a
module that only moves values around needs nothing beyond `base` + `package`.

If your native module depends on external libraries, pass the link flags too:

```bash
clx main.lua --modules my_native_mod -lm -lz
```

## Native C modules (standard Lua 5.5 C API)

clx ships the standard Lua 5.5 C API headers — `lua.h`, `lauxlib.h` and
`lualib.h` — plus a bridge that implements that API on top of the clx runtime,
so existing C modules written against the official API compile and run
unchanged:

```bash
# fetch a module such as luafilesystem, then:
cc -c -O2 -I/path/to/clx/include lfs.c -o lfs.o
ar rcs lfs.a lfs.o

clx main.lua --modules lfs -o main
./main
```

The `--modules` argument is the archive filename without its extension, and
the module must export a C `luaopen_<name>` symbol:

```c
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int luaopen_lfs(lua_State *L);   /* declared by lfs.h */
```

clx classifies each archive before code generation by scanning its symbols:

- an Itanium/MSVC-mangled `luaopen_<name>` is treated as a **C++ module** and
  declared as `clx::LValue luaopen_<name>(clx::LState*)`.
- a plain, unmangled `luaopen_<name>` is treated as a **C module**; clx emits
  `extern "C" int luaopen_<name>(struct lua_State*)` and a small adapter that
  runs it and seeds `package.loaded` for `require`.
- `clx_luaopen_<name>` (the prefixed form some wrappers emit) is also treated
  as a **C module**, declared under that symbol.

Dotted require names work too: for `--modules socket.core` clx looks for the
archive `socket.core.a` and the symbol `luaopen_socket_core` — dots become
underscores, exactly like stock Lua's `luaopen_a_b_c` naming for
`require("a.b.c")`.

Names are resolved in the current directory first, then in clx's own `lib/clx`
install locations and any `-L` flags you pass. An input `.lua` file whose stem
collides with a precompiled C module name is rejected.

Two things to know when writing C modules:

- `luaL_checkoption` returns the **index** of the chosen option in `lst`, not
  the string (this is a Lua 5.5 change).
- `luaL_openlibs` and `luaL_openselectedlibs` live in `lualib.h`, not
  `lauxlib.h` — include it if you call them.

### Linking: the C API wrapper is its own archive

The C API bridge is **not** part of `libclx.a` / `libclx_size.a`. It is built
into a dedicated archive installed alongside them:

| archive | contents |
|---------|----------|
| `libclx.a` / `clx.lib` | core runtime — values, tables, GC, stdlibs, coroutines |
| `libclx_size.a` / `clx_size.lib` | the same core runtime, `-Os` (default) |
| `libclx_capi.a` / `clx_capi.lib` | Lua 5.5 C API wrapper — `lua_*`, `luaL_*`, `luaopen_*` adapters |
| `libclx_capi_size.a` / `clx_capi_size.lib` | the same wrapper, `-Os` (default) |

clx links `libclx_capi*.a` **only** when `--modules` pulls in an archive that
classifies as a C module. C++ modules and plain Lua programs never pull it in,
so they pay nothing for the wrapper.

The core archive and the wrapper always come as a matched pair — pick the
variant once with `--size` (default) or `--fast`:

```bash
clx main.lua --modules lfs -o main          # libclx_size.a + libclx_capi_size.a
clx main.lua --modules lfs --fast -o main   # libclx.a      + libclx_capi.a
```

Both archives are resolved together, in the same places, in order: `build/`,
`lib/` and `lib64/` next to the `clx` binary, then the install prefix's libdir
(the one used at `cmake --install` time). If the wrapper archive cannot be
found the link stops with a "library not found" error; if it is found but
stale, with undefined `lua_*` or `clx::luaapi_c_module_open` symbols.

If you link by hand instead of going through the driver:

```bash
# default (--size) build
c++ main.o lfs.a -L/path/to/clx/lib -lclx_size -lclx_capi_size -o main

# --fast build
c++ main.o lfs.a -L/path/to/clx/lib -lclx -lclx_capi -o main
```

Keep the pair consistent: `-Os` and `-O3` objects are interchangeable at link
time, but only one core/wrapper variant should be pulled into a given binary.

## Building Lua as a library

You can also compile a `.lua` file into a static library or object file that
other programs can link:

```bash
clx mylib.lua --static --output mylib   # mylib.a (POSIX) / mylib.lib (Windows)
clx mylib.lua --object --output mylib   # mylib.o / mylib.obj
```

These export a `luaopen_mylib` function that a host C++ program can register and
call. Globals are optimized only within the files of one `clx` command; a static
module built separately can fold its own root constants without seeing global
writes from the host or another module. See the [C++ API](./clx-api.md) for the
details.

## Loadable binary modules

A module can also become a loadable library that `require` loads at run time.
For a Lua module, build it with `--shared`:

```bash
clx mylib.lua --shared -o mylib.so     # Linux and macOS
clx mylib.lua --shared -o mylib.dll    # Windows
```

Without `-o`, the library is named after the input file and gets `.so` on Linux
and macOS (`.dll` on Windows). On macOS you can also pass `-o mylib.dylib`; add
`./?.dylib` to `package.cpath` when you do.

The library exports `luaopen_mylib` with C linkage. It is native code, so it
does not run on the embedded VM and needs no `--dynamic`:

```lua
local mylib = require("mylib")
```

`require` finds the file through `package.cpath`. The default is `./?.so` on
Linux and macOS and `./?.dll` on Windows. The C searcher is
`package.searchers[3]` and is part of every build, including `--minimal`.

### Building a C/C++ loadable module

You can also build a loadable module directly in C or C++ with the clx C++
API — no Lua input or `--shared` needed. The library must export the module
entry point `luaopen_<name>` with C linkage (taking `clx::LState*` and returning
`clx::LValue`) and the ABI marker `clx_module_abi`. Compile with
`-DCLX_DYNAMIC_MODULE` and `<clx.h>` defines and exports `clx_module_abi` for
you:

```cpp
// mylib.cpp
#include <clx.h>

extern "C" CLX_API clx::LValue luaopen_mylib(clx::LState* L) {
    clx::LValue t = L->create_table();
    clx::LTable* mod = static_cast<clx::LTable*>(t.as_pointer());

    mod->bind(L, "add", [](clx::LState*, const clx::LValue* args, size_t) -> clx::MultiValue {
        return clx::MultiValue(clx::LValue(args[0].as_number() + args[1].as_number()));
    });

    return t;
}
```

Compile it as a shared library and load it the same way:

```bash
# Linux
g++ -shared -fPIC -std=c++20 -DCLX_DYNAMIC_MODULE \
    -I/path/to/clx/include mylib.cpp -o mylib.so

# macOS
g++ -dynamiclib -fPIC -std=c++20 -DCLX_DYNAMIC_MODULE \
    -Wl,-undefined,dynamic_lookup -I/path/to/clx/include mylib.cpp -o mylib.so

# Windows (build a DLL with /DCLX_DYNAMIC_MODULE /DCLX_BUILD_AS_DLL so
# CLX_API exports the symbols, and link the runtime archive)
```

On Linux and macOS the runtime symbols (`clx::LState`, `clx::LTable`, …) stay
undefined in the library and are resolved from the host program at load time.
The host must therefore be built with runtime support for loadable modules (it
links the full runtime when it can `require`, `package.loadlib`, or load a
`--modules` archive).

On Windows the DLL links the runtime library and carries its own copy; define
`CLX_BUILD_AS_DLL` when compiling so `CLX_API` adds `__declspec(dllexport)`.

`CLX_DYNAMIC_MODULE` can be defined in any translation unit that includes
`<clx.h>` (the header emits a weak/COMDAT definition, so multi-file modules are
fine). `luaopen_<name>` must use C linkage (`extern "C"`), since the loader
looks both symbols up by name with `dlsym` / `GetProcAddress`. Names with dots
use underscores, exactly like stock Lua: `luaopen_a_b` for `require("a.b")`.

### How the loader finds a module

1. `require "mylib"` tries each `package.cpath` template in order. Dots in the
   name become directory separators, so `require "a.b"` looks for `a/b.so` with
   the default path.
2. The first readable file is loaded. The symbol is `luaopen_` plus the module
   name with dots replaced by underscores: `require "a.b"` calls
   `luaopen_a_b`.
3. The file must also export `clx_module_abi`, a marker that clx adds to every
   `--shared` module and that hand-built C/C++ modules must define themselves.
   A stock Lua C module does not have this marker and is rejected with
   `<path> is not a valid clx shared library`. Link stock C modules with
   `--modules` instead.
4. The loader runs with the module name and the library path as arguments.
   `require` stores a non-`nil` result in `package.loaded`, so a second
   `require` returns the stored value.
4. The library stays loaded for the life of the program. It is never closed.

If no file is found, the file is not a valid clx module, or it has no entry
symbol, `require` raises `module 'mylib' not found:` followed by the paths it
tried and the reason.

`package.loadlib(path, symbol)` loads one clx loadable module (built with
`--shared` or in C/C++) from an explicit path and returns its loader function.
It checks the same `clx_module_abi` marker, so a stock Lua C module is rejected
with
`<path> is not a valid clx shared library` and the result `"init"`. It does not
call the loader and does not touch `package.loaded`:

```lua
local loader = package.loadlib("./mylib.so", "luaopen_mylib")
assert(loader, "cannot load mylib")
local mylib = loader()
```

On failure `package.loadlib` returns `nil`, a message, and `"open"` (the file
did not load) or `"init"` (the file loaded but is not a valid clx module or has
no such symbol).

### Rules and limits

- For a `--shared` Lua module, the module name is the input file's stem.
  `require "mylib"` needs the file `mylib.so` and the symbol `luaopen_mylib`.
  A C/C++ module follows the same naming: file `mylib.so`, exports
  `luaopen_mylib` and `clx_module_abi`.
- On Linux the library leaves the runtime symbols undefined, and the running
  program exports them (`-rdynamic`) when the program can load code at run time
  (it references `require`, `package`, or `loadlib`, links a `--modules`
  archive, or uses `--dynamic`) or when it builds with `--debug`. On macOS the
  library resolves them at load time (`-undefined dynamic_lookup`), and the
  program exports every runtime symbol (`-export_dynamic`) and skips LTO when it
  can load code at run time, so unreferenced runtime functions and TLS wrappers
  stay in the executable. The program must have the runtime functions the
  module calls. A program that loads modules through `require` or
  `package.loadlib` links the full runtime; a `--minimal` build may not have
  every standard module.
- On Windows the DLL links the runtime archive, so it carries its own copy.
- Compile-time global constant folding only sees the Lua input files passed to
  the same `clx` command. A separately compiled module is not scanned, so its
  global writes cannot invalidate folded constants in the host or in another
  module. This covers loadable modules (`--shared`, dynamic binary modules) and
  static modules (`--static`, `--object`). `--dynamic`, `--modules`, and a direct
  global `require(...)` disable folding in the host, but `package.loadlib(...)`
  and an aliased `require` do not, and a `--shared` or static module compiled
  alone can fold its own root constants even if the host writes them. Linked
  manually without `--modules`, a static module does not disable host folding
  either. Avoid relying on cross-module global constants for separately compiled
  modules.
- `--shared` builds one `.lua` file as a loadable module. C/C++ loadable
  modules are built outside the clx driver (see above). `--modules` names user
  static archives, and those are rejected; std modules come from the program.
- Build the module with the same clx version as the program. The two share the
  runtime's data layout.
- A loadable module can `require` other modules, including other loadable
  modules. It uses the program's `package.path`, `package.cpath`, and
  `package.loaded`.
- A `--dynamic` chunk can `require` a loadable module too. Its `require` falls
  through to the program's `require`, so it uses the same `package.cpath`.
- Set `package.cpath` before the first `require` to load from another
  directory.

## Combining approaches

You can mix all of these in one build:

```bash
clx main.lua utils.lua --modules native_processor --output app
```

```lua
local utils = require("utils")            -- Lua source module
local proc = require("native_processor")  -- native C++ module
```

## Options at a glance

| Option | What it does |
|--------|--------------|
| `--modules <list>` | Link std modules (string, table, math, io, os, utf8, coroutine, debug) or prebuilt C++/C modules (comma-separated) |
| `--fast` | Link `libclx.a` (optimize for speed); adds `libclx_capi.a` only if a C module is linked |
| `--size` | Link `libclx_size.a` (default); adds `libclx_capi_size.a` only if a C module is linked |
| `--minimal` | Link base + package only; add std modules back with `--modules` |
| `--static` | Build a static library that exports `luaopen_*` |
| `--object` | Build an object file that exports `luaopen_*` |
| `--shared` | Build one `.lua` file as a loadable module that `require` loads at run time |

## More on the C++ API

For a full look at the native C++ API — values, tables, calling functions,
coroutines, and error handling — see the [C++ API reference](./clx-api.md). The
[High Level Object Oriented C++ API](./hl-api.md) covers `clx.hpp`, the
higher-level binding most new modules are written with. If
you're porting an existing Lua C (C API) module, the [Migration Guide](./migration-guide.md)
walks you through it step by step.