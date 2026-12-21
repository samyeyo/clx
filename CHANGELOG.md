# Changelog

All notable changes to this project will be documented in this file.

The format is loosely based on Keep a Changelog and the project follows Semantic Versioning where practical.

---

## [unreleased]

### Added

* `extern [[ ... ]]` blocks. Raw C++ inserted at file scope before the module body; every top-level function with a clx signature is auto-registered to Lua by name. `local extern` binds them as locals instead of globals. `extern` is a replaceable global function name, not a keyword.
* Loadable modules. `clx mylib.lua --shared -o mylib.so` builds one Lua module as a native library. `package.searchers[3]` is the C searcher in every build (including `--minimal`): it searches `package.cpath`, maps dots to directories and underscores, and calls `luaopen_*`. No `--dynamic` is needed. Linux and macOS use the host's runtime symbols; Windows links its own runtime copy. `--shared` takes one `.lua` file.
* `package.loadlib(path, symbol)` loads a `--shared` library from an explicit path and returns its loader, checking the `clx_module_abi` marker.
* Incremental build cache for executables. Unchanged inputs reuse the previous executable; each generated module is a cached object, so only a changed module is recompiled. `CLX_CACHE_DIR` sets the cache directory and `CLX_NO_CACHE=1` disables it. `--cpp`, `--object`, `--static`, and `--shared` builds skip the cache.
* Struct-array promotion. A file-scope local array of record tables built from one local constructor becomes a native C++ array of structs when its whole life is visible; element reads use bounds-checked struct pointers, and any other use keeps the whole array on the table path. `benchmarks/nbody.lua` is the motivating case.
* `collectgarbage("stats")` now reports `strings` and `string_cap`.

### Changed

* Adaptive runtime linking for executables. Builds select link-level runtime components from the compiled scripts: `libclx_link_tables` + `libclx_link_gc` (paired) for simple scripts, and `libclx_link_threads` for scripts without coroutines. Scripts using full tables, metatables, GC features, std or native modules, or coroutines link the full runtime. `CLX_MINIMAL_PROFILE` is removed; `--minimal` still links base + package only.
* On-demand standard library startup. String literals and lowered builtin calls no longer open the string library; a runtime `string` global, string method or dynamic field access, metatable inspection, or `--modules string` opens it.
* `--size` enables LTO (`-flto=auto`) on GCC/Clang outside Windows, matching `--fast`; `--debug` stays without LTO.
* On Linux, `-rdynamic` is emitted only when the program can load code at run time (`require`, `package`, `loadlib`, a `--modules` archive, or `--dynamic`) or builds with `--debug`.
* `LTable` has two sizes: an 88-byte compact form for tables built only from positional elements, and a 160-byte form with three inline named string fields for named or empty tables. The metatable pointer is in the header, the eight inline-cache entries are embedded in the extension, and small hash tables keep four entries in the extension.
* Dynamic arrays start in the two inline slots; the third write or a sparse write up to index 8 moves the array to an eight-slot heap block, preserving key placement and `next` behavior.
* Repeated method calls cache the `__index` lookup: two entries on the metatable and four per call site, invalidated by a class field, `__index`, metatable, or recycled-table change. Polymorphic call sites are supported.
* A new numeric-flow pass follows values through locals, assignments, array stores, and copies between arrays, proving numeric locals and arrays and keeping the integer subtype of array elements. Constant propagation handles single-write `x = x or N` globals and table keys held in local string constants. Repeated constant-index table reads share one guard per statement.
* Direct type checks. `type(x) == "name"` lowers to a `ValueType` tag comparison, and a local `type()` result used only for such comparisons stays a tag. A returned string-builder concatenation appends its trailing literal before the single intern.
* Compile-time string literals are laid out as one static image per module and adopted by the string pool, removing the slot-array build from startup.
* Interned strings are reclaimed by a major collection when unreachable, with a mark per string header, protection until the next cycle, a live-byte threshold, and size-class arena reuse. Deleted table string keys drop their pointer and table cache hits verify the stored key; tombstones keep the deleted key hash so `next` matches only the deleted key and raises for absent keys, and insert skips tombstones before reusing one.
* `string.format` uses `std::to_chars` for plain integers and finite floats, falling back to `snprintf`. `string.find`, `gmatch`, and `gsub` skip bytes that cannot start a leading pattern head with a SIMD scan (SSE2, AVX2, NEON, scalar fallback) covering `%` and bracket classes, refreshing on locale change.
* Single-result call sites can use a one-value generated body without a `MultiValue`; calls into generated Lua bodies skip the caller root range because the body roots its own arguments.
* Compare-swap loops keep the array header outside the loop and refresh it only after a slow store.
* The global `arg` table is built only when the program can observe it (`arg`, `_G`, `_ENV`, `load`, `require`, modules, or dynamic features).
* `--dynamic` chunks share the program's `package` table; their `require` uses `package.cpath` and can load `--shared` modules, with the Lua-file searcher still running before the C searcher.
* `table.sort` is now stable: equal elements keep their original order.
* The generational collector paces marking by allocation, traces compact and inline table fields, and keeps write barriers active during a mark.

### Fixed

* `--dynamic` builds no longer replace `package.searchers[3]` with the old C-loader stub, so `require` of a `--shared` module works in compiled code and loaded chunks.
* `package.searchers[3]` and `package.loadlib` check the `clx_module_abi` marker; a stock Lua C module is rejected with `<path> is not a valid clx shared library`. Link stock C modules with `--modules`.
* A function parameter used in arithmetic is no longer assumed numeric; a table argument now calls its arithmetic metamethods.
* A function parameter used in arithmetic only inside a runtime `type()` guard or after an early return is no longer coerced to a number at function entry, so dynamic calls that take the non-numeric path stay valid (bcfeaa5).
* A closure that captures a function parameter no longer lets the garbage collector free the captured value: the parameter's heap cell is now included in the closure's traced cells, so captured tables stay valid after `collectgarbage()` and after enough allocations to trigger a collection (2c34bca).
* `rawequal` now compares runtime-created strings by content, so a string returned by `string.sub` or concatenation is raw-equal to an equal string literal (793c572).
* A recycled table cannot skip `__newindex` from a stale inline-array hint, cannot answer from a previous life's `__index` or method cache, and a recycled metatable resets its cached `__mode`.
* `next(t, key)` after the current key was deleted continues after the tombstone instead of raising `invalid key to 'next'`; absent keys still raise.
* A weak table moves inline named fields into the hash before collection; inline fields are traced and visible to finalizers.
* Inline named fields are copied both ways between clx and `--dynamic` VM tables, including metatables.
* Minor collections no longer free old objects; a promoted table remembers any young child that stays young after the walk.
* Numeric table-field hints and `table_set_direct` now require a non-escaping table (no alias, global/field store, return, capture, call argument including `setmetatable`, or dynamic key), field writes must be proven numeric, and hinted field reads use checked number coercion instead of silently returning `0.0` on a non-number.
* Global constant propagation now accounts for writes from all input files, single-assignment and source-order checks, and dynamic global writes (`_G`, `_ENV`, wildcard `global`, `rawset`, `setfenv`, loaders, `require`), so a module constant updated from another translation unit is read through the global environment.
* On macOS, executables that can load code at run time now link with `-export_dynamic` and without LTO, so `--shared` modules resolve runtime symbols and TLS wrappers from the host executable.

### Tests

* The suite now has 117 tests, covering inline fields, small arrays and recycling, struct-array promotion and escaping fallback, metamethod dispatch on parameters, method-cache invalidation, loadable modules in AOT and `--dynamic` builds, `package.loadlib`, stock C module rejection, and when the string library opens.
* Cross-module regression tests (`tests/conformance/crossmod_*`) cover escaped record fields, foreign metatable `__newindex` interception, cross-TU global writes, and source-order global folding.
* `tests/run.sh` exports `CLX` so tests that build a second program use the same compiler.

### Documentation

* Updated the CLI reference, modules, compatibility, dynamic Lua, architecture, runtime, optimization, installation, and C API pages, plus the website. Added the inline C++ (`extern`) guide. The docs cover loadable modules and `--shared`, `package.cpath` and `package.loadlib`, searcher precedence, incremental builds (`CLX_CACHE_DIR`/`CLX_NO_CACHE`), adaptive runtime linking and link-selected objects, on-demand standard library startup, `--size` LTO, struct-array promotion, cross-TU global constants, numeric-table-field escape filtering, the two-size `LTable`, and the Windows/POSIX `--shared` runtime linking.

### Build

* New link-selected runtime objects (`libclx_link_{tables,gc,threads}.o` / `clx_link_*.obj`, with `_size` variants) are built and installed to `<libdir>/clx`; CMake targets use matching `clxlink_*` names and MSVC runtime settings.
* Header guards are now `#pragma once`.
* `CLX_ARENA_DEFAULT_FIELDS` is a fixed `constexpr` and `LTABLE_INLINE_FIELDS` is fixed at 3 (no `-D` override). `CLX_INSTALL_BINDIR` and `CLX_ARCH` compile definitions are removed; `CLX_ARCH` remains a CMake option that sets arch flags.
* `CLX_BUILD_AS_DLL` is defined for Windows `--shared` builds so `CLX_API` exports `luaopen_*` from the DLL.

### Benchmarks

* New `benchmarks/lorem.lua` pattern-matching benchmark over a 2.2 MB Lorem Ipsum file covering `%` classes, bracket and negated classes, the escaped bracket class `["\\]`, `gsub`, and plain `find`.

## [0.6.0] - 2026-12-06

### Added

* The `clx.hpp` high level object oriented C++ API: value-semantic `lua::Table`/`String`/`Function`/`UserData`/`Thread`, automatic C++ conversions, lambda bindings and `lua::Class<T>` for userdata types, installed next to `clx.h` (see `doc/hl-api.md`)
* New `fs` example: a `Path` userdata class plus directory listing, built with `--minimal --modules fs,table`
* The `debug` standard library, as a per-module archive (`libclx_debug.a`) and a global like the other libraries. `getmetatable`, `setmetatable`, `getuservalue`/`setuservalue`, `traceback`, `getregistry` and `getupvalue`/`setupvalue`/`upvalueid` work on compiled code; `getlocal`, `setlocal`, `sethook`/`gethook`, `getinfo` and `upvaluejoin` raise, since compiled frames carry no line tables and the emitted C++ lambda has no rebindable cell. Under `--dynamic`, `getinfo` and `getupvalue` are answered by the embedded VM's debug data, and a chunk's `require "debug"` returns the VM's complete library

### Changed

* Fast functions no longer raise the stack-overflow error from inside the recursive body.
* Vendored Lua VM bumped from 5.5.0 to 5.5.1. The tree is byte-identical to the official 5.5.1 source tarball and stays unpatched; `deps/fetch_lua.sh` fetches 5.5.1 by default
* `tests/lua55/` now holds the official `lua-5.5.1-tests.tar.gz` testsuite. Every spot that cannot run against a compiled clx binary is commented out in place and marked with `-- clx: disabled -- …` so it can be found and restored
* Garbage collection is cheaper. A collection no longer wipes the marks off every object before it starts: each pass stamps what it reaches with its own generation, so older marks simply stop counting.
* Table access is cheaper. An array element that is already present is read directly, and a field such as `v.x` remembers where it was found, so a loop over the same records no longer looks the name up again on every iteration. The usual two-variable swap (`local a = t[i]; local b = t[j]; t[i] = b; t[j] = a`) becomes a single exchange instead of four table operations and two temporary values
* A function call protects its arguments against the collector only when a later argument can actually allocate. A literal, a string or a plain local no longer needs one, so ordinary calls stop paying for the whole argument list
* Coroutines that yield from a return statement are recycled without unwinding their abandoned body on Windows.
* The compiler hoists library lookups out of loops for every standard module instead of only a few, and a numeric parameter is no longer kept boxed just because the function it is passed to is not proven numeric yet. Comparing an integer variable against a constant no longer allocates, and converting an integer to a string is done without `snprintf`
* An array presized from a loop bound can now reach 16 million elements before the hint is ignored, instead of stopping at one million and reallocating

### Fixed

* Long `--dynamic` runs no longer grow the embedded VM: a crossing restores the VM stack it used, and registering a wrapper drives the collector's pacing, so a wrapper and its registry reference die with the value. 100k crossings of a chunk returning a function went from 20.5 MB to 0.2 MB of VM memory (RSS 24.6 MB to 5.4 MB)
* Dead closures no longer leak their size in the collector's accounting: sweeping a function recycled it without subtracting the charge taken at creation, which drifted `allocated_bytes` up and inflated the collection threshold until closure-heavy code effectively stopped collecting
* `coroutine.close()` with no argument closes the running coroutine, as in Lua 5.5: closing the main thread raises `cannot close main thread`, and a coroutine that closes itself (with or without passing its own thread) unwinds instead of returning, runs its `<close>` handlers, and finishes without an error — even when the close happens inside a `__close` during error unwinding. `coroutine.close` on a suspended coroutine whose `__close` raises now returns `false, err` instead of swallowing the error
* `collectgarbage` argument errors raised from `--dynamic` chunks now read like stock: `bad argument #1 to 'collectgarbage' (invalid option 'bogus')` with the caller's `file:line`. The VM-globals shim forwarded the call, so the error came from one C frame deeper, where the function name resolved to `?` and the location was dropped; the shim now checks the option and the `param` name in its own frame
* Global deletion under `--dynamic`. `_ENV` is the VM's real globals table, so once a chunk has written a name its later `x = nil` is a direct table delete and never reaches the `__newindex` shim, which left clx's mirrored `_G` holding the old value and resurrected it on the next read. Names written through the shim are now remembered, and a remembered name missing from the real table is treated as the chunk deleting it
* Calls whose last argument expands to more than 16 values (`f(table.unpack(t))` with a long array, a vararg pass-through) wrote past a fixed 16-slot stack buffer (`_dyn_buf[16]`) and corrupted the frame; generated code now uses the growable `clx::DynArgs`
* `global` is not a reserved word in the embedded VM: 5.5.1 ships `LUA_COMPAT_GLOBAL` on by default, so `load("global = 1; return global")` parses as an assignment like the official 5.5 interpreter, while `global x = 42` / `global<const> y` declarations behave as before
* A local that the optimizer proves numeric is no longer emitted as a native `double` when a later assignment in the same scope can produce nil
* Integer/float comparisons are exact again. `==`, `~=`, `<`, `<=`, `>`, `>=` between an `Int64` and a `Double` used to round the integer through `double`, so `(1 << 53) + 1 == 2.0^53 + 1.0` was true and `math.maxinteger < 2.0^63` was false. They now follow stock Lua's `LTintfloat`/`LEintfloat`/`luaV_equalobj` rules (integral float within `int64` range compared as integers, everything else ordered by value, NaN never compares), both in the runtime helpers (`clx::eq`, `lt`, `le`, `gt`, `ge`) and in the generated fast paths
* Comparisons whose integer operand cannot be expressed as an exact `int64` (`#t`, calls, table reads) stay on the general path instead of being compared against the constant `0`, which made `#s > 0` and `#s == 4` false in compiled code
* `table.sort` keeps `Int64` elements as integers; the numeric fast path used to convert every element to `double`, so sorting a list near `2^63` silently lost precision
* A C stack overflow is measured against the current fiber's own stack, computed from the calling thread and saved/restored across a coroutine switch, so a recycled fiber keeps its own threshold and raises stock's `stack overflow` instead of aborting
* `--dynamic` chunks run with the embedded VM's own globals table. `_ENV` and `_G` are that table, `rawget`/`pairs` see exactly what they would on the VM, a name missing there falls through to the compiled program's globals, and a write from either side is visible to the other
* A clx callable or table read by a loaded chunk maps to one stable VM proxy (identity and `tostring` agree inside the chunk), and a chunk's `require` answers from the VM's own `package.loaded` first — so `require "debug"` reaches the VM's library — then falls through to clx's `require` with the shared `package.path` and `package.loaded`
* Values keep their identity in both directions under `--dynamic`: a table or function that comes out of a loaded chunk and is handed back in is the VM's own object again instead of a second copy. Only a copy the compiled side wrote to is synced back, so in-place changes made inside a chunk (`table.sort`) survive the round trip
* A failed bridged call no longer leaves `top_root` pointing into the abandoned stack frame — the VM unwinds with `longjmp`, skipping the root frames' destructors — so the next collection no longer marks a dead stack
* Deleting a table field could make later reads ignore `__index`. The deleted key stayed behind in the table's lookup cache and in the array part, so a read returned nothing instead of consulting the metatable. A deleted entry is now treated as absent everywhere: the cache is dropped when its slot is reused, and a cleared array element continues into the hash part and `__index`

### Tests

* `tests/lua55/` now runs on all three platforms from the same logic: `run.sh` for macOS and Linux, `run.bat` for Windows (a thin wrapper around `run.ps1`), both driving a shared `harness.lua` that rebuilds `all.lua`'s prelude from the vendored suite at run time. Per-file, `--all`, `--list`, `--extra`, `SOFT`/`PORT` and the per-test timeout behave identically everywhere, and options like `TIMEOUT`, `SOFT` and `BUILD` are available on Windows too
* `tests/lua55/run.sh` gives every test an empty pipe on stdin, so the `io.stdin:seek` checks see a non-seekable stream instead of inheriting the terminal
* Against the official 5.5.1 suite, all 29 tests driven by `all.lua` pass, in both per-file mode and `--all`; `bwcoercion.lua` also passes via `--extra`. The spots that cannot run against a compiled binary are disabled in place with `-- clx: disabled` comments rather than left red: `files.lua`'s `/dev/full` flush and popen/execute entries, `attrib.lua`'s `package.loadlib` and "external strings" blocks, `all.lua`'s `debug.sethook`, and `big.lua`'s trailing `coroutine.yield`
* `tests/run_via_load.lua` compares `os.execute` results against stock Lua's `true, "exit", 0` shape
* New regression tests cover coroutine reuse across fibers, arguments surviving a collection during a call, and `__index` after a field is deleted; the array, swap, comparison, integer and numeric-field suites gained cases for the new fast paths

### Benchmarks

* Refreshed Linux, Windows x86-64 and macOS ARM64 tables, with captions that record the toolchain and instruction set actually used, including the portable baseline build under WSL2

## [0.5.0] - 2026-11-01

### Added

* Lua 5.5 C API bridge. C modules written against the official API (`lua.h`, `lauxlib.h`, `lualib.h`) now compile and run unchanged on top of the clx runtime, including thread context support, state hooks, GC references for C API objects, and `lua_callk`/`lua_pcallk` continuations that run on yield. New `weather` example (LuaSocket over the C API) with a Windows build script, plus C API bridge documentation and webpage sections. Module archives are scanned for C/C++ openers and linked accordingly, with readable errors for missing modules
* Filtered standard-library registration. `--minimal` plus `--modules` link only the std functions a program references (with full-open fallback), backed by per-module archives, per-function registrars, an `open_bare` state opener, and reference tracking for globals, `_ENV` and string-builder concatenation. Binaries that use little of the std library are smaller and start faster
* Faster pattern matching. The `%s*()` idiom used at every JSON token boundary now takes a dedicated whitespace-scan fast path instead of warming up the full pattern engine
* New unboxed integer comparisons and a `clx::Integer()` constructor for hot integer paths in generated code
* New ray tracer benchmark source, a Windows x86-64 MSVC benchmark table, and refreshed Linux (GCC 15.2) and macOS ARM64 numbers
* New C API test module with continuation idioms and call counters, `lua_callk`/`lua_pcallk` conformance tests, a rooting-across-collection regression test, and a metamethod-cache test
* MinGW and clang-cl toolchain support on Windows, with `CLX_CXX` dialect selection documented in the CLI reference
* `MultiValue` primitive constructors (`int64_t`/`bool`, `(bool, LValue)`, 3x`int64_t`) and in-place `push_back` overloads: single-value returns construct directly with no `LValue` temporary, and result lists grow in the inline slots instead of detouring through a `std::vector`
* `MultiValue::assign()`: reuses already-constructed inline slots when refilling a value (used for coroutine `resume_args`/`yield_args`)

### Changed

* New root-frame garbage-collector rooting model. The shadow stack is replaced by `RootRange`/`Frame`/`FrameGuard` regions: call args, returns, loader values, converted values, finalizers, sort comparators and fiber switches root through frames instead of per-value stack slots. Allocation-heavy programs spend less time rooting, and several rare use-after-free crashes are gone
* Cheaper strings. `StringBuilder` arenas rewind instead of orphaning on clear, concatenation and `to_string` dropped temp allocations, zero-init passes and double copies, and `string.format`/`gsub` tails, long `read_line` chunks, `utf8.char` codepoints and short strings are arena-copied instead of interned one by one
* Smarter optimizer. Struct-shaped locals promote to native C++ structs, the integer subtype survives more expressions, numeric builtins (including `math` constants folded at compile time) promote to native arithmetic, and new multi-native / no-GC-locals passes keep more values in registers. `string.format` now matches stock output
* Stock error messages across the runtime. Bad-argument, concat/insert/create, bitwise, comparison and UTF-8 errors now use Lua's exact wording via shared helpers, and index errors carry `file:line`
* Stock string-escape handling. Escapes decode once at parse time with `file:line` errors: strict `\x`/`\u`, `\z` and line continuations, digit escapes capped at 255, invalid escapes rejected, and long-bracket strings left raw. Generated C++ string literals are pure ASCII, so non-UTF8 bytes can no longer leak into them
* Faster fractal zooming. The Mandelbrot example's escape loop is now plain native-double arithmetic (parameterized inputs, cached squares, literal bound) and renders interlaced rows, roughly 6-8x faster per frame when zoomed in; `sokol.pixels()` uploads dense numeric buffers straight from table storage
* Adaptive minor collections. Byte accounting now covers array side buffers, hash growth, swept bytes and converted arrays, the minor threshold starts at the minimum and paces itself, dead young objects are reclaimed in-cycle, and nested collections during a minor are blocked
* Batched, GC-safe IO. Output is batched per `FILE*`, `print`/`warn` route through the batch, and open files are protected from collection during setup and held across `io.input()`/`io.output()` reassignment
* Hardened call dispatch. Call-site flags live on a frame stack preserved across metamethod dispatch, guarded dispatch paths reset them, and `pcall` clears them, closing several rare state-corruption windows
* Friendlier module UX. `--modules` tries both `.a` and `.lib`, missing modules and `/link` flags on GCC produce clear errors instead of cryptic failures, and the sokol bindings log initialization failures instead of dying silently
* Quieter, more portable Windows builds. MSVC UTF-8 source handling, `/EHs` so `extern "C"` Lua functions may throw, GCC-only section flags kept off clang-cl, and Windows path lookup plus stack options in the driver
* `resume()` builds `(ok, yields...)` directly in the return slot instead of filling a temp buffer and re-copying; `pcall`/`xpcall` and the `coroutine.wrap` trampoline build results in place. The 5M coroutine probe went 0.28s to 0.25s
* The three copy-pasted platform context switches (fiber end, `resume`, `yield`) are folded into one `coro_switch_to()` helper with identical platform conditions
* Back to C++20. The runtime, the vendored Lua VM, the test harnesses, the native-module examples and the docs all target C++20 again: MSVC 14.50 mis-compiles `#line`-annotated generated code under `/std:c++17` when nested generic lambdas are involved, while GCC and clang accept it. The C++17 workarounds (`using enum`, lambda structured bindings) stay in place harmlessly, and `[[likely]]` hints are applied by every toolchain again

### Fixed

* Fixed return expressions evaluating after the frame was restored, integer flags desyncing after multi-assign, and call results being folded into integer-flag expressions
* Fixed flow-reference checks for table constructors and intrinsic calls in arena analysis
* Fixed finalizer and remembered-set handling during minor collections, and pinned byte accounting on array-churning tables
* Fixed `string.find`/`match` arity, `%q` escaping, and decimal-escape decoding to match stock Lua byte-for-byte
* Fixed Windows file-readability checks in `package`, and table `next()` bitmap scanning
* Fixed `include/clx_runtime.h` not compiling under MSVC: `CLX_INLINE_COLD` uses `__declspec(noinline)` instead of the GNU `__attribute__`, and a parameter was renamed away from `small`, which `<rpcndr.h>` defines to `char`
* Fixed buffered output being dropped on exit: the per-`FILE*` output batch is now drained by an `atexit` handler, so `os.exit()` and an early return from an uncaught Lua error no longer lose whatever was still batched
* Fixed `build.bat` failing from a plain prompt (`Running 'nmake' '-?' failed: no such file or directory`) by locating the toolchain with `vswhere` and entering the MSVC environment up front, skipping that step for `mingw`/`clang-cl` and reporting clearly when no compiler is available
* Fixed MSVC warnings on UTF-8 encoded files
* Fixed coroutine yield bookkeeping overtaking rooted-call error handling
* A trailing call returning zero values (`local v = f()`) now assigns nil instead of reading a stale inline slot. An exhausted `coroutine.wrap` closure returned its last value again instead of ending the loop

### Tests

* New regression coverage for rooting across collections in return expressions, C API continuations, and the metamethod cache
* Native/capi module builds are now gated on the detected `clx --cxx` dialect (`g++`/`ar` vs `cl`/`clang-cl`), and benchmark harnesses run from `benchmarks/` with Windows-safe timing wrappers
* `string_format_stock` expects whatever `%a` layout the C library produces, matching stock Lua's delegation: UCRT always prints all 13 fractional hex digits, glibc and musl trim to the shortest exact form

### Refactored

* Split the three compiler monoliths into thematic files with no behavior change: `runtime.cpp` into threads/values/tables/state/gc/calls plus `internal.h`, `codegen.cpp` into helpers/expressions/statements/loops/assignments, and `optimizer.cpp` into a pass orchestrator over owners/numbers/functions/tables with shared state in `PassScratch`
* Narrowed `hash_version` bumps to rehashes only so hot inline-cache reads survive cold writes, and corrected the per-table inline-cache size to 8 entries

### Documentation

* New Lua C API bridge docs, `--minimal`/`--modules`/per-module-archive docs, `CLX_CXX` and clang-cl support notes, and Windows install prerequisites
* Synced the website with the docs sources, restored the C++ API section, and added a new blog entry

### Build

* MinGW and clang-cl support, `/EHs` for throwing C functions, MSVC/Clang UTF-8 handling, and fixed MSVC warnings
* `for`-loop counter analysis replaced with referenced-globals tracking for filtered registration; vararg payloads emit only for vararg functions

### Benchmarks

* New ray tracer source, refreshed Linux and Windows tables, updated macOS ARM64 results, and portable benchmark-runner paths

---

## [0.4.0] - 2026-09-28

### Added

* New generational garbage collector, enabled by default. Short-lived objects are now collected cheaply without rescanning long-lived data. Allocation-heavy programs run faster and use less memory. Tune it with `CLX_GC_MODE`, `CLX_GC_MINOR_KB` and `CLX_GC_MAJOR_KB`. Inspect it with `collectgarbage("mode")` and `collectgarbage("stats")`. Set `CLX_GC_MODE=incremental` to get the previous collector back
* Faster function calls. Local functions are now called directly without intermediate boxing, so recursive code runs much faster. The binarytrees benchmark now beats Lua 5.5 by about 1.6x (AVX2 `--fast`)
* More robust memory handling. Values held by running C++ code can no longer be freed too early. This covers native modules, sort comparators, string-search replacements, module loaders and protected calls. It fixes several rare crashes
* Native modules found via `--modules` now show up in `package.loaded` as expected. `require()` resolves builtin modules again
* Faster string operations using SIMD instructions on x86 and ARM. This covers case conversion, searching and reversing
* `require()` can now load plain Lua scripts through the embedded Lua VM. `math.fmod` is now recognized by the compiler
* Benchmark site: regexdna benchmark, and a strings-oriented benchmark (regxdna)
* Faster table loops. Locals, parameters and generic-for variables whose uses never force them into memory no longer keep their address taken for the garbage collector, so they stay in registers instead of memory. 
* `ipairs()` and `pairs()` over a numeric array local now compile to a plain C++ for-loop over the array itself, skipping the iterator protocol; growth during iteration still behaves like Lua

### Changed

* Compiling with the default `--size` mode is now about 3.6x faster. Inlining and LTO are disabled there
* Single-character `string.sub(s, i, i)` is now effectively free
* Smarter type tracking in the optimizer. More arithmetic now compiles to fast native code
* Safer and faster generated code for table access and integer arithmetic
* `io.open()` on a missing file returns `nil` plus an error message. This matches Lua 5.5
* Table hash storage now lives in one zero-initialized block with tombstone markers instead of a linked chain, so lookups walk it once and growing a table is much cheaper. Interned-string pool slots shrink to a third of their previous size (8 bytes)
* Read-modify-write table loops such as `t[k] = t[k] + 1` fuse into a single hash walk when the optimizer can prove no metatable can interfere, skipping the generic get/set path

### Fixed

* Fixed several collector bugs found while developing the generational collector. This includes runaway memory growth where short-lived objects were never freed, and a slow leak when reused tables shrank
* Closed write-barrier gaps on inlined table stores and direct table updates. Old-to-young references could otherwise lose live objects. Stores of plain numbers now skip the barrier entirely
* Old-generation accounting is now released when objects are freed. Full collections no longer repeat once the old budget is crossed
* Fixed compilation failures for some valid programs using captured variables, duplicate parameter names (#33), and `repeat...until` loops that leaked redeclared locals into global scope (#36)
* Fixed wrong results from string concatenation in longer expressions (#38). Fixed variables used before assignment being miscompiled. Integer arithmetic now promotes to double on overflow
* Fixed crashes when returning many values without an active state (#37). Fixed collecting values held by coroutines, finalizers, and closures
* Fixed wrong Lua line numbers in error messages after closures (#35)
* Fixed crashes and wrong results for error messages created outside Lua code (#40, #41). Fixed strings containing embedded zero bytes (#43)
* Fixed tables. Deleting keys during `next()` iteration no longer breaks the loop. Numeric sorting no longer corrupts string arrays. `#t` and table constructors now behave correctly with mixed keys and trailing calls
* Writing past the end of an array now fills the gap with nil, so reading a skipped index returns nil instead of stale data
* `table.insert` and `table.move` now run write barriers while shifting elements, so old-to-young references moved into a growing table survive minor collections. Array reads are bounded by the real array length
* Fixed SIMD table scans on ARM dropping every other byte. Fixed out-of-bounds array access on missing capacity. `math.frexp()` with no arguments is now rejected like Lua. Multiline strings now lex correctly
* Fixed two cases where the compiler itself hung or burned CPU. One was deeply nested numeric code. The other was files with many function definitions
* Fixed compiler failures and wrong results when a numeric array local is used where a single Lua value is expected: arithmetic, conditions, concatenations, constructors, call arguments, for-loop bounds, returns and more now handle it correctly
* A generic-for loop whose iterator is not a function now raises Lua's "attempt to call a number value" error instead of crashing
* The cached length behind `#t` is now discarded whenever the array can grow, so loop appends, unknown-index writes and holes no longer report a stale length
* Numeric-for loops with non-numeric bounds now raise a catchable Lua error, matching Lua, instead of terminating the program
* More minor-collection gaps closed: young tables, environments, threads and closures reachable from old code are now remembered, function-arena tables have their marks cleared every cycle, and dead metatable lists are pruned in a single pass
* Comparing incompatible values now uses Lua's "attempt to compare" wording for `__lt` and `__le`, with matching messages for length, bitwise and concatenation errors
* Fixed a dangling-pointer bug in optimizer state that could make `pairs()` report `9.0` instead of `9` for array values
* Fixed rare crashes or corrupted values when the last argument of a call is itself a call returning multiple values, such as `f(g())` or `obj:m(g())`. The garbage collector could run while stale references from the finished call were still around
* Fixed rare crashes after a runtime error unwound a function call. The error path now releases everything the call was holding before the error propagates
* Fixed rare crashes while opening files or reading lines: `io.open()`, `io.lines()` and the standard streams could be garbage-collected before their setup finished. The same window while the `string` library registers at startup is closed too
* Fixed memory growing without bound in programs that call `io.input()` or `io.output()` in a loop; each call now lets go of the previously held file. Internal thread tracking is also initialized up front so an early collection cannot read uninitialized memory
* Fixed a compiler warning about inline macros appearing on every build. Cleaned up other warnings. Fixed the Windows MSVC build

### Tests

* New stress tests that hammer the collector and error handling. New regression tests for table edge cases, closures, integer handling, and file IO
* New regression tests for numeric arrays in value positions (including iterator and length-edge guards), comparison metamethods, `next()`/`pairs()` consistency, and hash growth with tombstones
* New regression test for multi-value trailing-argument calls, such as `f(g())` and `obj:m(g())`, running as part of `tests/run.sh`

### Refactored

* Cleaned up source comments to section headers only and applied uniform WebKit formatting across `include/` and `src/`
* Source comments condensed to single-line section headers throughout the compiler and runtime, with the longer explanations rewritten to one tight line each
* Removed the dead `_gf_base_N` shadow-stack base emission from generic-for loops; the loop's `ScopeGuard` already restores the iterator triplet

### Documentation

* New installation instructions, and documented the new collector options in the runtime internals
* Refreshed the internals docs: the architecture and runtime pages describe the generational collector, and the optimizations page documents header hoisting and snapshot shadow-stack rooting. The CLI reference now lists the real `CLX_*` environment variables

### Build

* `CLX_*` environment variables (including `CLX_ARCH`) are now forwarded to the build. x64 defaults to SSE2 with AVX/AVX2/AVX512 opt-ins
* Removed a bogus SSE2 flag that warned on MSVC. Fixed builds on case-sensitive filesystems. Fixed tail-call optimization on ARM64 Linux (GCC)

### Benchmarks

* Refreshed ARM64 numbers on the benchmark site
* Refreshed all x86-64 benchmark numbers with new 10-run measurements, including the new regexdna row, and cross-checked benchmark outputs against Lua 5.5

---

## [0.3.0] - 2026-08-21

### Changed

* Shrunk LTable to 80 bytes using a lazy LTableExt indirection (6594386)
* Trimmed the `create_table` hot path (b732bcf)
* Restored table byte accounting and keep small arrays inline (97b90e9)
* Implemented a slow path for table lookup with metamethods to fix the MSVC performance issue (34c0e42)
* Maintain the metatable list in `setmetatable` (335c2c1)
* Added metatable-list links, a dynamic inline cache, permanent roots, and a VM-proxy flag (5e3805c)
* Fixed LTable accounting symmetry, retain array buffers, and protect only metatabled tables (6772dd8)
* Track coroutine wrapper tables in the metatable list (b1dbf8a)
* Hardened integer arithmetic (428afc2)
* Precompute hashes for compile-time string literals in table codegen, avoiding repeated runtime hashing (2546bc4)
* Optimized table constructor emission logic in CodeEmitter (59a92d8)
* Emit `as_number()` for known numeric string-key table fields (6ee409b)
* Rewrote numeric inference (parameters, returns, table fields, native integer tracking, function locals) in the optimizer (7cc3e98)
* Upgraded clx to version 0.3.0 (eac8b8f)
* Removed old per-function CacheSlot mechanism (114 lines net deletion) — replaced by per-LTable inline cache
* Per-LTable inline cache: 4 entries indexed by `key ^ (key >> 17) ^ (key >> 33) % 4`, stores `(key_payload, entry_idx, table_ver)`. Uses `hash_version` (structural changes only) not per-entry version (every write), so read-then-write patterns hit — 64 bytes overhead per LTable
* Simplified MultiValue to be trivially destructible: `inline_vals[3]` (was 8), `LState*` bump allocator for overflow (was `new[]/delete[]`), added 2-arg and 3-arg constructors, size reduced from 144 to 72 bytes
* Enabled `[[clang::musttail]]` for Clang alongside existing GCC `[[gnu::musttail]]`
* Removed ScopeGuard from generated function bodies — caller-side shadow_top save/restore instead; block/for-loop ScopeGuards kept for GC correctness
* Replaced `wyhash64` with `key ^ (key >> 17) ^ (key >> 33)` for inline cache indexing — cheaper hash function
* Coroutine resume() return values now use stack buffer (3 inline) with bump allocator overflow instead of std::vector heap allocation
* Removed `version` field from `HashEntry` — per-entry versioning replaced by table-level `hash_version`
* Code formatting applied with WebKit style via clang-format
* Introduce AnalysisState as a shared data structure between Optimizer and CodeEmitter (7190cd0)
* Updated CodeEmitter constructor to accept an AnalysisState reference (7190cd0)
* Updated Optimizer constructor to accept an AnalysisState reference (19cf523)
* Changed Optimizer::run to be non-static and updated its implementation (19cf523)
* Modified yields_number to take AnalysisState as a parameter (19cf523)
* Removed unused static variables from CodeEmitter related to optimization analysis (7190cd0)
* Integrated AnalysisState into the CLI driver for code generation (e91b04d)
* Wired Optimizer into CLI driver — each file now runs escape/numeric analysis before codegen (35f83d4)
* Arena tables fall back to heap allocation on growth instead of refusing arena (e949fd2)
* Bumped wyhash to 64-bit and grew baked string header to 16 bytes (f70ac4e)
* Reduced cs_max from 20 to 4 in AnalysisState for less memory overhead and faster code (14750ed)
* Replaced bind_all with set_lazy_funcs for lazy registration of coroutine, os, string, table, and utf8 modules (48cb301)
* Record known_table_lengths for tables created with fixed constructors; detect setmetatable, table.insert, and table.remove to populate tables_with_dynamic_length, preventing incorrect # constant folding on mutated tables (bbf80ea)
* Optimized string interning at startup: strings ≤6 bytes now use inline `LValue::istr()` instead of going through the StringPool, eliminating ~60-80% of pool operations (e155f2c)
* Long strings (>6 bytes) now use pre-computed slot positions — codegen simulates the hash table insertion at transpile time and emits a `PrecomputedEntry` array, allowing `bulk_fill_precomputed()` to write all slots in a single pass with zero linear probing (9b7e6eb)
* Fixed hash function mismatch for 7-byte strings: codegen now uses `swar_hash_8` for strings ≤8 bytes to match the runtime `intern_string()` threshold (e155f2c)
* Updated the base module for better Lua 5.5 compatibility (d4b52d3)
* Enhanced `io.read_line()` to optionally keep end-of-line characters and improved Lua 5.5 format matching for `read` operations (d72c6b7)
* Shrunk the default coroutine stack from 1MB to 256KB (1b80c38)
* Recycled dead coroutine threads+stacks — GC sweep keeps the thread pool (56feaf3)
* Reused pooled fibers on Windows via a trampoline loop and a pre_unwind hook (960890a)
* Optimized intrinsic math function mappings in the parser for ceil, floor, abs, fmod, and log (b4ca81d)
* Used Lua-compatible `clx_format_double()` in `LValue::to_string`, `tostring`, and concat paths (55ed64d, 7387b88, 526775f)
* Enhanced `LValue::to_string()` to support UserData values (bde87cb)
* Enhanced math functions for better integer handling and precision (737e69a)
* Emitted `%lld` for integer concat operands and `%.17g`+`.0` for float literals (4e62924)
* Stopped treating whole-valued floats as integers via the new `is_integer_typed_expr()` helper (bf311f1)
* Extended table arithmetic codegen detection to `t[k]=t[k]-N` and `t[k]=t[k]/N` patterns (2c5b4ed)
* Detected `t[k]=t[k]+N` patterns in codegen, emitted native `#`, and skipped LValue for known-numeric for-loop bounds (61a1b4d)
* Added table_increment/table_multiply and table_decrement/table_divide helpers for `t[k]=t[k]±N` and `t[k]=t[k]*/N` (762db3b, c220d1a)
* Used correct runtime type sizes for arena optimization instead of bulk sizes (9dd1883)
* Replaced get_binary_string with get_string and switched to the StringBuilder arena (7867dda)
* Added standalone inline fallbacks for the CLX_INLINE macros so builds work without forced inlining (80314d6)
* Stripped ".exe" from output names via replace_extension on Windows (a55c485)

### Added

* Added an embedded Lua 5.5 VM plus a runtime bridge, enabling `--dynamic`/`load()` execution (f8610bb, 5ea465e)
* Added a `--dynamic` proxy for the `clx_lua` library (c77bfae)
* Added VM proxy registration with the clx GC and pacing of the embedded VM's GC (`clx_register_vm_proxy`, `clx_free_vm_proxy_ptr`, `pace_vm_gc`) — VMTableProxy and VMFunction are now marked and registered (7db6d76, 2942a5d, 3247f9e, 77b580a, 50b5a58)
* Added standard io streams: `io.stdin`, `io.stderr`, and `io.stdout` (cb8ea45)
* Added faster coroutine context switching for x86_64 on Linux via `coro_switch_x86_64.s` (bd4faa1)
* Added SIMD runtime scans for nil/non-nil values (bab993b)
* Added `LState::alloc_overflow()` bump allocator for MultiValue overflow — no individual frees, reset at GC cycle
* Added `MultiValue(a, b)` and `MultiValue(a, b, c)` constructors for common 2/3-value returns without array allocation
* Added `file_line_prefix(L)` helper for consistent file:line error prefixes
* Added native int64_t generation support in CodeEmitter (7190cd0)
* Added new dedicated emit methods for each AST node type in CodeEmitter (7190cd0)
* Added analysis_state.h to centralize all optimizer analysis data (19cf523)
* Added `is_purely_integer_expr` shared function to analysis_state.h — single source of truth for integer detection, replacing 6 divergent inline lambdas in codegen and 1 in optimizer (ad72242)
* Added native int64 codegen for bitwise operations (BitAnd, BitOr, BitXor, Shl, Shr) and BNot when both operands are purely integer (ad72242)
* Added per-function memory arena allocator (FuncArena) to reduce GC pressure for short-lived tables (ad72242)
* Added escape analysis pass that classifies local tables as escaping (captured, returned, global-stored, function-arg, method-target, grown) vs arena-safe (e949fd2)
* Added CLX_ARENA_DEFAULT_FIELDS configurable define for arena table preallocation size (default 8) (e949fd2)
* Added arena analysis fields to AnalysisState (5950ccd)
* Added escape analysis and arena size computation to optimizer (6b3cef9)
* Added arena allocation for non-escaping tables in codegen (35f83d4)
* Added `_ENV` support for closures in LCFunction and LState (4d7cd48)
* Added `set_fenv()` and `get_fenv()` to manage a function's `_ENV` (209974b)
* Added `_ENV` support for closures in CodeEmitter (b586674)
* Enhanced `require()` to support custom `_ENV` as second parameter (56e2a0e)
* Added `StringPool::PrecomputedEntry` struct and `bulk_fill_precomputed()` method for zero-probing string pool initialization (9b7e6eb)
* Added AVX2 optimizations and new SIMD validation functions (9a2e0d7)
* Added hash_bitmap to LTable for efficient hash slot occupancy tracking (a9c65d1)
* Added bitmap-based `next()` hash-part iteration (7b527c8)
* Added mappings for pure numeric function parameters and node ownership in optimizer (45d4019)
* Added function parameter tracking as pure numeric in `yields_number` with scope validation (6305c91)
* Added Pass 4: detect function params used as integer-keyed numeric arrays; node_func_owner scope map (95ab663)
* Added AVX2 GC mark loop + protect_wl SIMD; bitmap alloc/update/free; bitmap-based GC hash scanning (cf62396)
* Added SIMD enhancements and fast paths for table concat, sort, and move (44a7697)
* Added StringArena for efficient string memory management in StringPool (f577737)
* Added `table_set_direct()` and `table_set_direct_cs()` for direct table writes bypassing `set_value()`'s redundant gettable check (3794233)
* Added `tables_with_dynamic_length` set and `known_table_lengths` map to AnalysisState (6924cb8)
* Added 3 new table optimizations in codegen (76a86d2)
* Added `StringPool::PrecomputedEntry` struct and `bulk_fill_precomputed()` for zero-probing startup interning (9b7e6eb)
* Added sets for integer-returning functions and typed locals in optimizer (40a966b)
* Added real-world compatibility tests (422a86d)
* Added tests for custom `_ENV` in child functions and in `require()` (c5f4def, 563f92a)
* Added `table.create()` to initialize tables with specified array and hash sizes (590e459)
* Added `coroutine.isyieldable()` and improved error handling in `coroutine_wrap` (dbc5d7a)
* Added float-to-integer conversion and numeric string parsing helpers; increased MultiValue INLINE_CAPS for `pairs()` (0a00883)
* Added a free_threads pool and growable ShadowStack to LState for coroutine recycling (3bb196d)
* Added fiber_started/pre_unwind flags and a fiber pool counter to LThread/LState (9e210de)

### Fixed

* Root the string metatable (6459b4e)
* Root io `default_input`/`default_output` userdata to prevent GC collection (29b7698)
* Replaced NaN representation with `std::numeric_limits` in `clx_to_vm_value_()` (4f36640)
* Fixed mask calculation in `clx_find_first_nil()` for SIMD operations (f0be578)
* Defined NOMINMAX for Windows and streamlined the CLX_MUSTTAIL definition (de02f22)
* Fixed global declaration issue (0be2e3c)
* Fixed temp directory path formatting when compiling multiple files on Windows (b2536d2)
* Fixed gcc error using CLX_INLINE_HOT for `table_get()` and `table_set()` (db60d96)
* Fixed `type_error` to extract actual type name from the argument at the given position (was hardcoded to "nil")
* Fixed duplicate `hash_count = 0` assignment in `create_table`
* Fixed redundant `!= Nil && == Function` checks in GC finalizer invocation (3 sites)
* Fixed `CLX_MUSTTAIL` was empty on Clang — now enabled via `[[clang::musttail]]`
* Fixed missing file/line in "attempt to call a nil value" error (7459b98)
* Fixed issues #17 and #18 with MSVC compiler (e6640c7)
* Fixed #16 by splitting `get_string`/`intern_string` to prevent uninitialized len in `utf8.codes()` (168ac0c)
* Fixed #15 by correcting the inverted SSE2 operands in `table_concat` type range check (1030340)
* Fixed annoying MSVC warning message D9025 when compiling clx_size.lib (d716fa1)
* Fixed GC quadratic hash scan, CacheSlot stability, sub-alloc tracking, double-free (5a1f442)
* Fixed CacheSlot reads for numeric fields and int64 inner loops for `j=i+1` (e89a8e9)
* Fixed `tonumber` returning nil for integer values (#28) (ca309e2)
* Improved error handling in `next()` for invalid keys (f0c20a1)
* Fixed `next()` transitions to the hash part after the array pivot key (2a1ccbf)
* Fixed hex integer literal parsing at base 16 (6dddb1d)
* Fixed floor-modulo and UB-unsafe int64 arithmetic in the fast path (4cfa559)
* Fixed a function recursion crash in emitted code (244d540)
* Improved LValue::eq() equality checks to handle non-Double types (7c1e103)
* Avoided zero divisor by substituting infinity on MSVC (8a2a822)
* Added UTF-8 support in MSVC optimization flags and BOM handling in source files (af03628)
* Moved the fiber declaration under a conditional so POSIX builds compile (c247aa8)

### Tests

* Added a VM proxy RSS leak regression test (4c74675)
* Added a table sweep stress regression test (586a7df)
* Relaxed the gc.lua pool-reuse assertion to non-expansion (cf4d9b8)
* Excluded load.lua from Lua file processing in run.bat (cdd7d6a)
* Added VM boundaries tests — coroutine boundary, load()-aware assertions, and VM/clx incompatibility checks (8a4829f)
* Added a test suite runner for dynamic loading of Lua code (a0ba7c9)
* Added real-world compatibility tests for Lua scripts (c76153b)
* Corrected the case of the Lua version string in an assertion (6a63d0e)

### Refactored

* Extracted `LState::invoke_gc_finalizer()` helper — replaces 3 copy-pasted __gc finalizer invocation patterns
* Extracted `file_read_args()`, `file_write_args()`, `make_lines_iter()` in io.cpp — replaces duplicated lambdas between `make_file` and `get_std_file`
* Removed dead code: `get_binary_string` (pass-through to `get_string`), `visitor.cpp`/`visitor.h` (unused traverse module)
* Removed all non-header, non-section-divider single-line comments from `src/` and `include/` files
* Removed unused includes: `#include "../codegen/codegen.h"` from runtime.cpp, `#include "../syntax/parser.h"` from optimizer.h, `#include <functional>` and `#include <unordered_map>` from codegen.h
* Added `call_table_op` template in codegen for table_increment/decrement/multiply/divide — eliminates 4 structural clone functions
* Extracted shared `emit_table_op` helper in codegen — eliminates duplicated table-op optimization in last_is_call vs generic paths
* Added `file_line_prefix(L)` inline helper in clx_runtime.h — eliminates duplicate string construction in base.cpp and runtime.cpp
* Refactored CodeEmitter for better readability and code organization (7190cd0)
* Refactored Optimizer code to improve readability (19cf523)
* Improved pure integers detection in the optimizer (19cf523)
* Consolidated 6 duplicated integer-detection lambdas in codegen into calls to the shared `is_purely_integer_expr` function (ad72242)
* Replaced optimizer's incomplete `is_int_expr` lambda with the shared function, enabling detection of Mod, And, Or, FloorDiv, ParenExpression, UnaryOp(Minus) as integer-producing (ad72242)
* Marked several functions as `CLX_INLINE_HOT` for performance improvements (6c84a86, fa67b2f)
* Replaced hardcoded minimum fields with `CLX_ARENA_DEFAULT_FIELDS` constant for consistency (247d16b)
* Enhanced for-loop and while-loop detection in optimizer (62fdd9a)
* Enhanced vector path qualification by disqualifying non-simple keys in array optimizations (37c49e7)
* Reverted fib.lua to tree-recursive (O(2^n)) for benchmarking — tail-recursive version is O(n) and too trivial to show CLX speedup
* Rewrote coro.lua benchmark to 5M resume/yield cycles for meaningful comparison
* Cleaned up helper comments in runtime code (08d8000)
* Simplified error handling by using `clx::check_table()` (d89a7e8)
* Switched string functions, `read_all()`, and `make_file()` to `make_string_pooled()` for pooled memory management (c523b46, a18b04f)
* Replaced direct table field setting with `clx::set_field()` for consistency (881dbf2)

### Documentation

* Corrected spelling (86b5c03)
* Updated installation instructions and enhanced runtime documentation (3fffdae)
* Added installation path functions and updated library root logic for improved module loading (788342c)
* Updated runtime documentation with details on string allocation, inline cache structure, and performance optimizations (ff90a6a)
* Enhanced optimizations documentation — native integer tracking, table memory layout, and runtime optimizations (5b78a07)
* Updated modules documentation with search paths for native modules (ef25def, 1c50b6e)
* Added dynamic Lua VM documentation and corrected the index link (e784c30)
* Updated the README with improved build instructions and output details (ec70a2e)
* Fixed a typo in dynamic Lua documentation references (6df7da5)
* Documented the `--dynamic` compiler option and the dynamic Lua feature (c99009b, 6d324dd, b7dc422, 6313cdd)
* Fixed a typo in LICENSE (ba841cf)
* Updated the website and documentation for API, architecture, benchmarks, CLI, and optimizations (f10535e, 0388524, 5d0ada9)
* Refactored the documentation for better readability for end users (139b121)
* Removed example projects from the README (221deaf)
* Fixed the repository URL and updated feature descriptions in the README (383fb7c)

### Build

* Installed `clx_simd.h` alongside the other public headers (9f0df50)
* Derived `--version` from the CMake project version (c838d99)
* Improved the artifact creation process for Linux and Windows (e48fd7d)
* Enhanced the uninstall process and updated default install paths for Windows (6d2ed0d)
* Added Lua runtime fetch scripts and embedded Lua VM CMake files (8a6ef1e, f03de7a)

### Benchmarks

* Updated default N values in fannkuchredux and fasta benchmarks (78d8a7e)
* Updated performance metrics for the docs and web page (49c5276)
* Skip run_load_shim.lua in the benchmark scripts and the load() benchmark loop (5b7c756, 18b75b4)
* Increased benchmark parameters for more meaningful times (934efc4)
* Enhanced output formatting and added load()-specific benchmarking scripts, including on Windows (cfcbf70, c3b1920, ccff011)
* Added a skynet coroutine benchmark (44c00d5)
* Updated benchmark results (da0f7f0, c7d34e3)
* Removed a leftover debug script (61577de)

### Examples

* Added the clx examples directory (1c77cad)
* Improved Mandelbrot rendering and zoom functionality (2433588)

---

## [0.2.0] - 2026-07-08

### Changed

* Replaces NaN tagging based Value to shadow types memory with inline string support (55824b4)
* Added full support for 64 bits integers (55824b4)
* New numeric dispatch helpers (add/sub/mul/div with Int64 fast path) (55824b4)
* Updates CacheSlot for table inline caching (55824b4)
* shadow type Values migration (badb4d2)
* improved native arithmetic with int64_t code emission (badb4d2)
* improved CacheSlot implementation (badb4d2)
* faster function arguments implementation (badb4d2)
* C++ compiler is now the one used to build clx (4d87603)
* use std::from_chars() for integer parsing (fb2c741)
* Refactored LTable to use a new hash table implementation with improved memory management (5409c3b)
* Updated memory allocation and deallocation strategies for hash table entries (5409c3b)
* Removed clx_* prefix in C++ API for better clarity and consistency (5409c3b)
* Updated with new clx C++ API (b06f157)
* Updated codegen to use new clx C++ API (ec4df84)
* clx C++ API now support coroutine management functions (5409c3b)

### Added

* Enables assembler ARM64 context switching to replace the broken ucontext shim on Darwin ARM64 (55824b4)
* add ARM64 coroutine context switching via clx_coro_switch(), conditional on __APPLE__ && __aarch64__ (9a37ebd)
* coroutines implementation now in runtime.cpp (e1afaf1)
* added support for macOS ARM64 context switching (e1afaf1)
* add SIMD helpers for cross-platform performance optimization (b72701a)
* Add clx -o shorthand for --output flag (4d87603)
* Add coroutine.close() support and update documentation for coroutine functions (7a882e5)
* Add tests for coroutine.close() functionality (d3d6594)
* Add coroutine close functionality and refactor coroutine management using new clx C++ API (bc07f91)
* Implement read_line and read_all functions for improved file handling in io module (d8f6fc4)
* Add built-in function lookup and refactor intrinsic calls (44fcbb9)
* Introduced `lookup_builtin` function to map module and function names to C++ function names (44fcbb9)
* Updated `IntrinsicCall` structure to use C++ function names instead of integer identifiers (44fcbb9)
* Refactored intrinsic function parsing in the `Parser` to utilize a map for better readability and maintainability (44fcbb9)
* Enhanced the `yields_number` function to exclude specific intrinsic functions from number checks (44fcbb9)
* nil-comparison disqualification in function parameters (47e3d00)
* pure numeric array detection before disqualification (47e3d00)
* optimization for simple record tables and function parameter record arrays (47e3d00)
* stack-based traversal of function bodies detecting arithmetic on params, with call-chain propagation (47e3d00)
* adds param_names filter so function parameters don't leak into g_native_numbers (47e3d00)
* enhanced string handling functions to optimize for inline strings (4cb6c2e)
* introduced SIMD optimizations for strings (4cb6c2e)
* Add tests for coroutine.close functionality (d3d6594)
* Add executable permission to shell scripts (2c9f468)
* Add .gitattributes to enforce LF line endings (f008cf6)
* Add robots.txt to allow all user agents (7990e69)

### Fixed

* Remove CLX_MUSTTAIL macro definition for Clang compatibility (7a60bd2)
* remove CLX_MUSTTAIL macro definitions from code emitter (a2a56e6)
* enhance compiler detection, path searching, and linking for Apple platforms (7e84049)
* add _XOPEN_SOURCE definition for Apple builds (21dbcad)
* suppress deprecated declaration warnings for Apple builds (1f466fd)
* Fix function call in math_tointeger for consistency with naming conventions (e69d38b)
* Fix GitHub link in footer to correct URL (bcdb0a4)
* fix minifier: drop inline css/js minification (9809d19)

### Refactored

* Refactor table functions to improve consistency in version handling (94bc75e)
* Refactor string handling functions for improved consistency and performance (57c94dd)
* Refactor pack_require and luastd_package functions for improved readability and consistency (44d2742)
* Refactor time wrapper functions to remove 'clx_' prefix for consistency (7b527cf)
* Refactor function names to use 'lua_' prefix for consistency in base module (cf24988)
* Remove commented line in test_api function for clarity (a93e67b)
* Remove Bitwise Operations section from index.html (old implementation) (0b365b3)
* Remove bitwise operations section from runtime.md (old implementation) (0f813e7)

### Documentation

* updated with new clx ValueTypes aliases (26ef75b)
* updated for clx 0.2.0 (396f269 and 9ff2daa)
* fixed the command to run tests (4a20cae)
* Updated clx C++ API documentation and webpage (1d342bb)

### Build

* add ARM64 coroutine assembly for macOS and set defines for current used compiler (6cb22d8)
* update script permissions and add platform-specific linker flags (1f66c72)
* Use NMakefile generator on Windows (a2c60e2)
* Now static CRT is used for clx.exe when using MSVC, libs use dynamic CRT (2296a17)

### Benchmarks

* Benchmark batch script now uses only luajit for *_luajit.lua files (00503d0)
* Add --fast option in benchmarks/run.bat (00503d0)
* Increase default value of N in benchmarks for better consistency (0507629)
* Updated benchmarks result (5a51606)

### Website

* Publish website (51c5433)
* use python minifier instead of html-minifier-terser (ae5a711)
* version inline next to clx logo (5e7afe4)
* Fixed github link (a5f3ab0)

---

## [0.1.0] - 2026-06-17

First public release.

### Added

* Ahead-of-time Lua 5.5 compiler
* Native executable generation
* Object file generation
* Static library generation
* Native C++ clx API
* Cross-platform support through Clang, GCC, and MSVC
* NaN-boxed value representation
* Inline string optimization
* Fast-path table access caches
* Lightweight AOT-oriented runtime
* Real life examples

### Lua Features

* Functions and closures
* Tables and metatables
* Coroutines
* Modules and package system
* Most standard libraries

### Tooling

* Benchmark suite
* Conformance tests
* Regression tests
* Edge-case tests
* Stress tests

### Examples

* Hello World
* Native clx Sokol module example
* Mandelbrot example
* Pong game using the clx Sokol module

### Documentation

* Architecture overview
* Runtime internals
* Optimization pipeline
* Module system and migration guide
* CLI reference
* Compatibility guide
* FAQ

### Known limitations

The following features are intentionally unsupported due to the AOT compilation model:

* load()
* loadfile()
* dofile()
* string.dump()
* debug library
