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
| 3ddist.lua | 0.312s (1.00x) | 0.056s (5.57x) | **0.020s (15.60x)** |
| ackermann.lua | 0.159s (1.00x) | 0.028s (5.68x) | **0.015s (10.60x)** |
| arraysum.lua | 0.257s (1.00x) | **0.082s (3.13x)** | 0.096s (2.68x) |
| binarytrees.lua | 0.293s (1.00x) | 0.150s (1.95x) | **0.109s (2.69x)** |
| bubble.lua | 0.246s (1.00x) | **0.011s (22.36x)** | 0.026s (9.46x) |
| canada.lua | 0.256s (1.00x) | **0.100s (2.56x)** | 0.200s (1.28x) |
| coro.lua | 0.446s (1.00x) | **0.170s (2.62x)** | 0.389s (1.15x) |
| fannkuchredux.lua | 1.915s (1.00x) | **0.378s (5.07x)** | 1.521s (1.26x) |
| fasta.lua | 0.197s (1.00x) | **0.068s (2.90x)** | 0.121s (1.63x) |
| fib.lua | 0.280s (1.00x) | 0.048s (5.83x) | **0.015s (18.67x)** |
| hashtable.lua | 0.775s (1.00x) | **0.263s (2.95x)** | 0.350s (2.21x) |
| json.lua | 0.310s (1.00x) | 1.648s (0.19x) | **0.020s (15.50x)** |
| knucleotide.lua | 0.097s (1.00x) | **0.065s (1.49x)** | 0.086s (1.13x) |
| life.lua | 0.276s (1.00x) | 0.039s (7.08x) | **0.035s (7.89x)** |
| mandelbrot.lua | 0.186s (1.00x) | 0.025s (7.44x) | **0.023s (8.09x)** |
| nbody.lua | 0.170s (1.00x) | **0.017s (10.00x)** | 0.066s (2.58x) |
| pi.lua | 0.276s (1.00x) | 0.135s (2.04x) | **0.075s (3.68x)** |
| ray.lua | 0.326s (1.00x) | **0.018s (18.11x)** | 0.215s (1.52x) |
| realworld.lua | 0.615s (1.00x) | **0.286s (2.15x)** | 1.160s (0.53x) |
| regexdna.lua | 0.055s (1.00x) | 0.047s (1.17x) | **0.042s (1.31x)** |
| sieve.lua | 0.312s (1.00x) | **0.152s (2.05x)** | 0.207s (1.51x) |
| skynet.lua | 0.349s (1.00x) | **0.147s (2.37x)** | 0.151s (2.31x) |
| spectralnorm.lua | 0.299s (1.00x) | **0.017s (17.59x)** | 0.021s (14.24x) |
| warmup.lua | 0.004s (1.00x) | 0.004s (1.00x) | **0.002s (2.00x)** |

> Measured on an Intel® Core™ Ultra 5 125U CPU @ 4.30GHz · Windows 11 + WSL2 (Ubuntu 24.04) · GCC 15.2.0 · Average of 10 runs · clx `--fast` built with the portable baseline (`CLX_ARCH` unset)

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
| 3ddist.lua | 0.341s (1.00x) | 0.090s (3.78x) | **0.074s (4.58x)** |
| ackermann.lua | 0.209s (1.00x) | **0.072s (2.92x)** | 0.107s (1.96x) |
| arraysum.lua | 0.273s (1.00x) | 0.138s (1.98x) | **0.126s (2.16x)** |
| binarytrees.lua | 0.471s (1.00x) | **0.195s (2.41x)** | 0.229s (2.06x) |
| bubble.lua | 0.301s (1.00x) | **0.058s (5.19x)** | 0.067s (4.48x) |
| canada.lua | 0.288s (1.00x) | **0.136s (2.12x)** | 0.249s (1.16x) |
| coro.lua | 4.499s (1.00x) | **0.218s (20.67x)** | 0.698s (6.45x) |
| fannkuchredux.lua | 1.801s (1.00x) | **0.412s (4.37x)** | 1.288s (1.40x) |
| fasta.lua | 1.612s (1.00x) | 1.314s (1.23x) | **0.233s (6.91x)** |
| fib.lua | 0.308s (1.00x) | 0.093s (3.33x) | **0.081s (3.79x)** |
| hashtable.lua | 0.947s (1.00x) | **0.327s (2.90x)** | 0.398s (2.38x) |
| json.lua | 0.645s (1.00x) | 2.037s (0.32x) | **0.066s (9.73x)** |
| knucleotide.lua | 0.138s (1.00x) | **0.097s (1.43x)** | 0.125s (1.11x) |
| life.lua | 0.302s (1.00x) | **0.100s (3.01x)** | 0.131s (2.31x) |
| mandelbrot.lua | 0.258s (1.00x) | 0.114s (2.27x) | **0.074s (3.49x)** |
| nbody.lua | 0.219s (1.00x) | **0.067s (3.24x)** | 0.119s (1.84x) |
| pi.lua | 0.334s (1.00x) | 0.206s (1.62x) | **0.112s (3.00x)** |
| ray.lua | 0.424s (1.00x) | **0.109s (3.89x)** | 0.329s (1.29x) |
| realworld.lua | 0.754s (1.00x) | **0.334s (2.26x)** | 1.430s (0.53x) |
| regexdna.lua | 0.089s (1.00x) | 0.087s (1.03x) | **0.086s (1.04x)** |
| sieve.lua | 0.329s (1.00x) | **0.190s (1.73x)** | 0.228s (1.44x) |
| skynet.lua | 1.341s (1.00x) | **0.202s (6.65x)** | 0.308s (4.36x) |
| spectralnorm.lua | 0.329s (1.00x) | **0.055s (5.94x)** | 0.114s (2.88x) |
| warmup.lua | **0.043s (1.00x)** | 0.045s (0.96x) | 0.044s (0.98x) |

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
