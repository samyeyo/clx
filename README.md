<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="www/img/clx-logo-dark.png">
  <source media="(prefers-color-scheme: light)" srcset="www/img/clx-logo-light.png">
  <img alt="CLX Logo" src="www/img/clx-logo-light.png" width="300">
</picture>
<br /><br />

Cross-platform ahead-of-time Lua compiler

![Lua 5.5.1](https://img.shields.io/badge/Lua-5.5.1-E65100?logo=lua&logoColor=white)
![C++20](https://img.shields.io/badge/C%2B%2B-20-1565C0?logo=cplusplus&logoColor=white)
![License: MIT](https://img.shields.io/badge/license-MIT-4CAF50?logo=opensourceinitiative&logoColor=white)
[![ko-fi](https://img.shields.io/badge/Ko--fi-Support%20me-FF5E5B?logo=kofi&logoColor=white)](https://ko-fi.com/samirtine)

</div>
<br /><br />

**clx** is a cross-platform ahead-of-time Lua compiler and runtime that generates standalone native executables through modern C++ toolchains.

The current `dev` branch focuses on raw performance. New compiler and runtime optimizations make clx competitive with LuaJIT: it matches or beats LuaJIT on call-heavy, string-heavy, and allocation-heavy code. LuaJIT is still faster on some compute-heavy loops.

## Quick Start

```bash
git clone https://github.com/samyeyo/clx.git
cd clx
./build.sh install       # or build.bat install on Windows
clx examples/hello/hello.lua
./hello

Hello clx!
```

## What makes clx useful

- **Just write Lua.** clx targets Lua 5.5.1, so your code works like ordinary Lua.
- **Fast native speed** — your scripts are compiled to optimized native machine code.
- **Efficient memory management** — a generational garbage collector and several memory efficient optimizations.
- **Standalone binaries** — no interpreter or extra runtime to install alongside your program.
- **Small outputs** — size-friendly builds can create very compact executables.
- **Cross-platform** — works on Linux, macOS, and Windows.
- **Extensible** — Compatible with the Lua 5.5 C API: just recompile your existing binary modules and clx links them into the final executable seamlessly — no code changes.
- **No FFI needed** - Use an `extern` function that integrate C++ code inside a Lua script, with seamless function calls from Lua.
- **A modern C++ API** — the high level `clx.hpp` layer exposes Lua as ordinary C++ objects with automatic onversions and no stack to manage.

## Examples built with clx

clx ships real, runnable examples that show native desktop application development using standard Lua code.

### Pong

![Pong](examples/pong/pong.gif)

A complete game written in Lua and compiled into a standalone native executable.

### Mandelbrot viewer

![Mandelbrot](examples/mandelbrot/mandelbrot.jpg)

A Mandelbrot viewer written in Lua and compiled into a standalone native executable.

## Project status

clx is currently in **beta**. It can already compile real Lua applications, and compatibility and performance work continues.

The current `dev` branch focuses on raw performance. It adds compact table layouts with inline fields, small arrays, method caches, struct and struct-array promotion, numeric flow analysis, direct type checks, SIMD string scans, single-value call paths, and lower allocation and GC overhead. On current tests, clx matches or beats LuaJIT on call-heavy, string-heavy, and allocation-heavy workloads. LuaJIT remains faster on some compute-heavy loops.

> **The official Lua 5.5.1 test suite passes.** The suite runs on Linux, macOS and Windows: all 29 test files (except a few checks that only a bytecode interpreter can satisfy).
## Requirements

- **Linux**: `g++` or `clang++`
- **macOS**: `clang++` (Xcode) or `g++` via Homebrew
- **Windows**: MSVC (`cl`), LLVM `clang-cl`, or `g++` (MinGW)
- **CMake 3.15+** to build from source

> The compiler that builds clx is the same one used to compile your Lua scripts, keeping everything consistent. If you need a different compiler, just rebuild clx with it.

## Using clx

The easiest way to use clx is to compile a Lua file into a runnable program:

```bash
clx file.lua          # compiles file.lua and produces an executable
./file                # run it
```

A few common options when you need more control:

```bash
clx file.lua --size        # optimize for size (default)
clx file.lua --fast        # optimize for speed
clx file.lua --output app  # give the output a custom name
clx file.lua --dynamic     # allow loading Lua code at runtime
clx --help                 # see all options
```

- **`load()` / `loadfile()` / `dofile()`** run on an embedded Lua engine and are only available when you compile with `--dynamic`. See [Dynamic Lua](./doc/dynamic-lua.md).
- To write native modules, clx offers a **high level C++ API** (`clx.hpp`), its low-level **clx C++ API** (`clx.h`) and the **standard Lua 5.5 C API** (`lua.h`, `lauxlib.h`, `lualib.h`) — existing C modules compile and run unchanged and are linked into the executable with `--modules`. See [High Level C++ API](./doc/hl-api.md), [Modules](./doc/modules.md) and the [Lua C API](./doc/luacapi.md).

## Benchmarks

Selected benchmark results from Linux x86-64:

| Script | lua 5.5 | LuaJIT | clx `--fast` |
|--------|---------|--------|--------------------------|
| fib.lua | 0.755s (1.00x) | 0.119s (6.34x) | **0.036s (20.97x)** |
| arraysum.lua | 0.493s (1.00x) | 0.167s (2.95x) | **0.161s (3.06x)** |
| spectralnorm.lua | 1.010s (1.00x) | **0.043s (23.49x)** | 0.052s (19.42x) |
| canada.lua | 0.266s (1.00x) | **0.102s (2.61x)** | 0.143s (1.86x) |
| knucleotide.lua | 0.213s (1.00x) | **0.122s (1.74x)** | 0.157s (1.35x) |
| warmup.lua | 0.004s (1.00x) | 0.005s (0.80x) | **0.002s (2.00x)** |

> Measured on an Intel® Core™ Ultra 5 125U CPU @ 4.30GHz · Linux (Ubuntu 24.04.5) · GCC 15.2.0 · Average of 10 runs · clx `--fast` built with AVX2 (`CLX_ARCH=avx2`)

> Full benchmarks are available in **[clx benchmarks](./doc/benchmarks.md)**

## Documentation

Detailed guides live in the `doc/` directory:

- [Getting Started](./doc/getting-started.md)
- [CLI Reference](./doc/cli.md)
- [Dynamic Lua](./doc/dynamic-lua.md)
- [Inline C++ (`extern`)](./doc/extern-cpp.md)
- [Compatibility](./doc/compatibility.md)
- [Modules](./doc/modules.md)
- [High Level C++ API](./doc/hl-api.md)
- [Clx C++ API](./doc/clx-api.md)
- [Lua C API](./doc/luacapi.md)
- [Migration Guide](./doc/migration-guide.md)
- [Benchmarks](./doc/benchmarks.md)

Start at the **[Documentation Index](./doc/index.md)**.

## License

**clx** is MIT Licensed — Copyright (c) 2026 Tine Samir
