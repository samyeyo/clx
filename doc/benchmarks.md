# Benchmarks

clx ships a suite of benchmarks under the `benchmarks/` directory. Each is a
self-contained Lua script you can run with plain Lua, LuaJIT, or as a
clx-compiled binary, so the three can be compared directly.

## What you need

| Tool | Purpose |
|---|---|
| `lua` (5.5) | Reference interpreter |
| `luajit` (2.1) | JIT comparison |
| `clx` | Built from source — see [Getting Started](getting-started.md) |
| `hyperfine` (POSIX only) | Optional, for the manual timing workflow |

> Windows users: create a `lua\` folder in the clx root containing `lua.exe` /
> `luajit.exe` plus their DLLs (`lua55.dll` / `lua51.dll`). The runner invokes
> the commands `lua` and `luajit`, so the binaries must be named accordingly.

## Running the suite

### Linux / macOS

From the project root:

```sh
./benchmarks/run.sh
```

The script compiles each benchmark with clx, times all three engines over 10
runs (plus 3 warmup), pins to a single CPU core when possible, and prints a
formatted speedup table.

To tweak the C++ compiler flags (for example, a different optimization level),
set `CPPFLAGS` — note it **replaces** the default `--fast`, so keep that in the
value if you still want the speed-linked runtime:

```sh
CPPFLAGS="--fast -O2" ./benchmarks/run.sh
```

A `hyperfine`-based variant is also provided:

```sh
./benchmarks/run-hyperfine.sh
```

### Windows

Run from a Developer Command Prompt with MSVC. A `lua\` folder with the
interpreters must exist as described above.

```bat
cd \path\to\clx
benchmarks\run.bat
```

## Current results

### Linux x86-64

Speedups vs. Lua 5.5 (10-run average, single CPU, `hyperfine`):

| Script | lua 5.5 | LuaJIT | clx (speedup, `--fast`) |
|--------|---------|--------|--------------------------|
| 3ddist.lua | 2.056s (1.00x) | 0.249s (8.26x) | **0.107s (19.21x)** |
| ackermann.lua | 0.677s (1.00x) | 0.100s (6.77x) | **0.059s (11.47x)** |
| arraysum.lua | 0.493s (1.00x) | 0.167s (2.95x) | **0.161s (3.06x)** |
| binarytrees.lua | 0.338s (1.00x) | 0.180s (1.88x) | **0.106s (3.19x)** |
| bubble.lua | 0.847s (1.00x) | **0.029s (29.21x)** | 0.222s (3.82x) |
| canada.lua | 0.266s (1.00x) | **0.102s (2.61x)** | 0.143s (1.86x) |
| coro.lua | 0.464s (1.00x) | **0.184s (2.52x)** | 0.302s (1.54x) |
| fannkuchredux.lua | 2.020s (1.00x) | 0.417s (4.84x) | **0.338s (5.98x)** |
| fasta.lua | 0.262s (1.00x) | 0.086s (3.05x) | **0.080s (3.27x)** |
| fib.lua | 0.755s (1.00x) | 0.119s (6.34x) | **0.036s (20.97x)** |
| hashtable.lua | 0.869s (1.00x) | **0.319s (2.72x)** | 0.375s (2.32x) |
| json.lua | 1.700s (1.00x) | 16.124s (0.11x) | **0.058s (29.31x)** |
| knucleotide.lua | 0.213s (1.00x) | **0.122s (1.74x)** | 0.157s (1.35x) |
| life.lua | 0.438s (1.00x) | **0.080s (5.47x)** | 0.100s (4.38x) |
| lorem.lua | 0.351s (1.00x) | 0.232s (1.51x) | **0.127s (2.76x)** |
| mandelbrot.lua | 0.779s (1.00x) | 0.087s (8.95x) | **0.084s (9.27x)** |
| nbody.lua | 2.160s (1.00x) | 0.157s (13.76x) | **0.059s (36.61x)** |
| pi.lua | 0.431s (1.00x) | 0.218s (1.98x) | **0.119s (3.62x)** |
| ray.lua | 0.340s (1.00x) | **0.020s (17.00x)** | 0.131s (2.60x) |
| realworld.lua | 0.701s (1.00x) | **0.318s (2.20x)** | 0.447s (1.57x) |
| regexdna.lua | 0.089s (1.00x) | 0.083s (1.07x) | **0.074s (1.20x)** |
| sieve.lua | 0.366s (1.00x) | **0.168s (2.18x)** | 0.202s (1.81x) |
| skynet.lua | 0.366s (1.00x) | 0.156s (2.35x) | **0.151s (2.42x)** |
| spectralnorm.lua | 1.010s (1.00x) | **0.043s (23.49x)** | 0.052s (19.42x) |
| warmup.lua | 0.004s (1.00x) | 0.005s (0.80x) | **0.002s (2.00x)** |

> Measured on an Intel® Core™ Ultra 5 125U CPU @ 4.30GHz · Linux (Ubuntu 24.04.5) · GCC 15.2.0 · Average of 10 runs · clx `--fast` built with AVX2 (`CLX_ARCH=avx2`)

### macOS ARM64

Speedups vs. Lua 5.5 (10-run average, `hyperfine`):

| Script | lua 5.5 | LuaJIT | clx (speedup, `--fast`) |
|--------|---------|--------|--------------------------|
| 3ddist.lua | 0.382s (1.00x) | 0.045s (8.49x) | **0.013s (29.38x)** |
| ackermann.lua | 0.158s (1.00x) | **0.022s (7.18x)** | 0.047s (3.36x) |
| arraysum.lua | 0.196s (1.00x) | 0.065s (3.02x) | **0.051s (3.84x)** |
| binarytrees.lua | 0.380s (1.00x) | 0.109s (3.49x) | **0.105s (3.62x)** |
| bubble.lua | 0.275s (1.00x) | **0.013s (21.15x)** | 0.024s (11.46x) |
| canada.lua | 0.165s (1.00x) | **0.080s (2.06x)** | 0.121s (1.36x) |
| coro.lua | 0.513s (1.00x) | **0.096s (5.34x)** | 0.251s (2.04x) |
| fannkuchredux.lua | 1.893s (1.00x) | **0.274s (6.91x)** | 0.578s (3.28x) |
| fasta.lua | 0.233s (1.00x) | **0.081s (2.88x)** | 0.094s (2.48x) |
| fib.lua | 0.250s (1.00x) | 0.031s (8.06x) | **0.026s (9.62x)** |
| hashtable.lua | 0.301s (1.00x) | **0.090s (3.34x)** | 0.099s (3.04x) |
| json.lua | 0.131s (1.00x) | 0.513s (0.26x) | **0.016s (8.19x)** |
| knucleotide.lua | 0.072s (1.00x) | **0.036s (2.00x)** | 0.039s (1.85x) |
| life.lua | 0.315s (1.00x) | 0.037s (8.51x) | **0.028s (11.25x)** |
| mandelbrot.lua | 0.277s (1.00x) | 0.024s (11.54x) | **0.020s (13.85x)** |
| nbody.lua | 0.209s (1.00x) | **0.013s (16.08x)** | 0.057s (3.67x) |
| pi.lua | 0.365s (1.00x) | 0.539s (0.68x) | **0.040s (9.12x)** |
| ray.lua | 0.402s (1.00x) | **0.018s (22.33x)** | 0.249s (1.61x) |
| realworld.lua | 0.594s (1.00x) | **0.269s (2.21x)** | 0.532s (1.12x) |
| regexdna.lua | 0.046s (1.00x) | 0.044s (1.05x) | **0.033s (1.39x)** |
| sieve.lua | 0.198s (1.00x) | 0.216s (0.92x) | **0.106s (1.87x)** |
| skynet.lua | 0.440s (1.00x) | 0.119s (3.70x) | **0.108s (4.07x)** |
| spectralnorm.lua | 0.358s (1.00x) | **0.014s (25.57x)** | 0.021s (17.05x) |
| warmup.lua | 0.005s (1.00x) | 0.004s (1.25x) | **0.004s (1.25x)** |

> Measured on an Apple A18 Pro · macOS 26.6.2 (ARM64) · Apple clang 21.0.0 · Average of 10 runs · clx `--fast`

### Windows x86-64 (MSVC cl.exe)

Speedups vs. Lua 5.5 (10-run average, `benchmarks\run.bat`):

| Script | lua 5.5 | LuaJIT | clx (speedup, `--fast`) |
|--------|---------|--------|--------------------------|
| 3ddist.lua | 2.936s (1.00x) | 0.492s (5.97x) | **0.358s (8.20x)** |
| ackermann.lua | 1.017s (1.00x) | **0.247s (4.11x)** | 0.452s (2.25x) |
| arraysum.lua | 0.633s (1.00x) | 0.341s (1.86x) | **0.289s (2.19x)** |
| binarytrees.lua | 0.623s (1.00x) | **0.279s (2.24x)** | 0.322s (1.93x) |
| bubble.lua | 1.355s (1.00x) | **0.177s (7.66x)** | 0.208s (6.53x) |
| canada.lua | 0.326s (1.00x) | **0.180s (1.81x)** | 0.252s (1.30x) |
| coro.lua | 6.036s (1.00x) | **0.286s (21.09x)** | 0.782s (7.72x) |
| fannkuchredux.lua | 1.988s (1.00x) | **0.480s (4.14x)** | 0.587s (3.38x) |
| fasta.lua | 1.760s (1.00x) | 1.576s (1.12x) | **0.240s (7.32x)** |
| fib.lua | 0.902s (1.00x) | 0.242s (3.72x) | **0.209s (4.31x)** |
| hashtable.lua | 1.178s (1.00x) | **0.501s (2.35x)** | 0.506s (2.33x) |
| json.lua | 5.626s (1.00x) | 18.890s (0.30x) | **0.183s (30.81x)** |
| knucleotide.lua | 0.306s (1.00x) | **0.265s (1.16x)** | 0.361s (0.85x) |
| life.lua | 0.505s (1.00x) | **0.164s (3.08x)** | 0.398s (1.27x) |
| lorem.lua | 0.420s (1.00x) | 0.325s (1.29x) | **0.199s (2.11x)** |
| mandelbrot.lua | 0.879s (1.00x) | 0.294s (2.99x) | **0.163s (5.39x)** |
| nbody.lua | 1.864s (1.00x) | 0.225s (8.29x) | **0.152s (12.28x)** |
| pi.lua | 0.488s (1.00x) | 0.307s (1.59x) | **0.185s (2.64x)** |
| ray.lua | 0.450s (1.00x) | **0.144s (3.12x)** | 0.281s (1.61x) |
| realworld.lua | 0.750s (1.00x) | **0.368s (2.04x)** | 0.637s (1.18x) |
| regexdna.lua | 0.160s (1.00x) | 0.155s (1.03x) | **0.150s (1.07x)** |
| sieve.lua | 0.360s (1.00x) | **0.227s (1.58x)** | 0.256s (1.41x) |
| skynet.lua | 1.364s (1.00x) | **0.241s (5.66x)** | 0.333s (4.09x) |
| spectralnorm.lua | 0.991s (1.00x) | **0.123s (8.05x)** | 0.164s (6.05x) |
| warmup.lua | 0.082s (1.00x) | 0.086s (0.96x) | **0.081s (1.01x)** |

> Measured on an Intel® Core™ Ultra 5 125U CPU @ 4.30GHz · Windows 11 · MSVC 19.50.35717 · Average of 10 runs · clx `--fast` built with AVX2 (`CLX_ARCH=avx2`)

## What each benchmark tests

| Script | What it stresses |
|--------|------------------|
| **fib** | Recursive Fibonacci — function-call overhead and simple arithmetic |
| **ackermann** | Deep recursion — call overhead and stack handling |
| **spectralnorm** | Dense math with arrays — numeric type inference |
| **nbody** | Planetary gravity simulation — float math and struct-like tables |
| **mandelbrot** | Mandelbrot set — tight math loop with early exits |
| **fannkuchredux** | Permutation counting — heavy table access and integer math |
| **binarytrees** | Millions of tree nodes — garbage-collection speed |
| **knucleotide** | DNA sequence counting — string hashing and table inserts |
| **fasta** | DNA sequence generation — math, string building, and I/O |
| **bubble** | Bubble sort — array read/write throughput |
| **arraysum** | Summing a large numeric array — loop and array-read speed |
| **hashtable** | String-keyed insert/read — string interning and hashing |
| **pi** | Monte Carlo π — tight integer/float arithmetic |
| **3ddist** | Distance math — `math` library dispatch and float math |
| **life** | Conway's Game of Life — 2D array traversal |
| **sieve** | Prime sieve — array writes and branching |
| **json** | Hand-rolled JSON encoder — strings, recursion, mixed data (no third-party dependency) |
| **coro** | Coroutine yield cycles — coroutine overhead |
| **canada** | Parsing a real 2.2 MB GeoJSON file with dkjson — the most realistic workload |
| **skynet** | Actor-model coroutine stress test — millions of coroutine create/resume/yield cycles |
| **ray** | Ray tracer — float math, table-heavy scene traversal |
| **realworld** | Mixed real-world workload (parse + transform + aggregate) |
| **warmup** | A one-line script — startup latency only |

### About `canada.lua`

This parses the canonical `canada.json` GeoJSON dataset with
[dkjson](http://dkolf.de/src/dkjson-lua.fsl/home) and walks every coordinate to
find the bounding box. It's the most representative real-world test: real file
I/O, big strings, a third-party library, and deep table traversal.

**Required files** (both must be in the working directory):

| File | Source |
|---|---|
| `dkjson.lua` | <http://dkolf.de/src/dkjson-lua.fsl/home> |
| `canada.json` | <https://github.com/nicholasgasior/gsfmt/blob/master/testdata/canada.json> |

Expected output (all three engines must agree):

```
features:     1
total points: 55563
bbox x:       [-141.002991, -52.614449]
bbox y:       [41.675552, 83.113876]
```

### About `warmup.lua`

A one-line script (`local x = 5`). It measures how long the runtime takes to start
up and reach the first statement, rather than execution speed.
