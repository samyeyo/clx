#!/bin/bash

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR=$(dirname "$SCRIPT_DIR")

if [ -f "$ROOT_DIR/build/clx" ]; then
    COMPILER="$ROOT_DIR/build/clx"
elif [ -f "$ROOT_DIR/build/bin/clx" ]; then
    COMPILER="$ROOT_DIR/build/bin/clx"
else
    COMPILER="/usr/bin/clx"
fi

cd "$SCRIPT_DIR" || exit

# Tests that build a second program need the compiler they run under.
export CLX="$COMPILER"

# load / loadfile / dofile require the explicit --dynamic switch.
# The dedicated tests/test-load.sh and tests/test-load.bat harnesses exercise
# that path; this script runs the default AOT suite.

PASS=0
FAIL=0

# Lua tests via clx compiler — walk each subdirectory
for dir in conformance regression stress edge_cases; do
    [ -d "$dir" ] || continue
    for file in "$dir"/*.lua; do
        [ -f "$file" ] || continue
        name=$(basename "$file" .lua)
        # Skip files handled by dedicated tests below
        case "$file" in
            conformance/package.lua|conformance/mymod.lua|conformance/test_native_mod.lua|conformance/test_capi_mod.lua|            conformance/test_capi_sched.lua|conformance/test_capi_lightud.lua|conformance/test_capi_gc.lua|conformance/struct_odr_main.lua|conformance/struct_odr_a.lua|conformance/struct_odr_b.lua|conformance/crossmod_main.lua|conformance/crossmod_escape.lua|conformance/crossmod_mutator.lua|conformance/crossmod_mutator_meta.lua|conformance/crossmod_owner.lua|conformance/crossmod_const.lua|conformance/crossmod_order.lua) continue ;;
        esac
        if [ "$(basename "$file")" = "load.lua" ]; then
            echo "SKIP: $file (run tests/test-load.sh to exercise --dynamic)"
            continue
        fi
        bin="$SCRIPT_DIR/${dir}_${name}"
        compile_log="$bin.compile.log"
        output_log="$bin.output.log"

        "$COMPILER" "$file" --output "$bin" > "$compile_log" 2>&1

        if [ -f "$bin" ]; then
            "$bin" > "$output_log" 2>&1
            exit_code=$?
            cat "$output_log"

            if [ "$exit_code" -ne 0 ]; then
                echo "[FAIL] $dir/$name -- runtime exit code $exit_code"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$output_log"; then
                echo "[FAIL] $dir/$name"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] $dir/$name"
                PASS=$((PASS + 1))
            fi
            rm -f "$bin" "$compile_log" "$output_log"
        else
            echo "[FAIL] $dir/$name -- compilation failed"
            cat "$compile_log"
            FAIL=$((FAIL + 1))
            rm -f "$compile_log"
        fi
    done
done

# Real-world compatibility tests
if [ -d "realworld" ]; then
    echo ""
    echo "--- realworld ---"

    for dir in realworld/*; do
        [ -d "$dir" ] || continue
        [ -f "$dir/test.lua" ] || continue

        name=$(basename "$dir")

        bin="$SCRIPT_DIR/realworld_${name}"
        compile_log="$bin.compile.log"
        output_log="$bin.output.log"

        "$COMPILER" "$dir"/*.lua --output "$bin" > "$compile_log" 2>&1

        if [ -f "$bin" ]; then
            "$bin" > "$output_log" 2>&1
            exit_code=$?

            cat "$output_log"

            if [ "$exit_code" -ne 0 ]; then
                echo "[FAIL] realworld/$name -- runtime exit code $exit_code"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$output_log"; then
                echo "[FAIL] realworld/$name"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] realworld/$name"
                PASS=$((PASS + 1))
            fi

            rm -f "$bin" "$compile_log" "$output_log"
        else
            echo "[FAIL] realworld/$name -- compilation failed"
            cat "$compile_log"
            FAIL=$((FAIL + 1))
            rm -f "$compile_log"
        fi
    done
fi

# Native module test (--modules)
NATIVE_SRC="$SCRIPT_DIR/conformance/native_mod.cpp"
NATIVE_TEST_LUA="$SCRIPT_DIR/conformance/test_native_mod.lua"
NATIVE_BIN="$SCRIPT_DIR/native_mod_test"
if [ -f "$NATIVE_SRC" ] && [ -f "$NATIVE_TEST_LUA" ]; then
    g++ -c -std=c++20 -fPIC -I "$ROOT_DIR/include" -o "$SCRIPT_DIR/native_mod.o" "$NATIVE_SRC" 2>/dev/null
    if [ -f "$SCRIPT_DIR/native_mod.o" ]; then
        NATIVE_A="$SCRIPT_DIR/native_mod.a"
        ar rcs "$NATIVE_A" "$SCRIPT_DIR/native_mod.o" 2>/dev/null

        NATIVE_OUT="$SCRIPT_DIR/native_mod_out.log"
        "$COMPILER" "$NATIVE_TEST_LUA" --modules native_mod --output "$NATIVE_BIN" 2>/dev/null
        if [ -f "$NATIVE_BIN" ]; then
            "$NATIVE_BIN" > "$NATIVE_OUT" 2>&1
            native_exit=$?
            cat "$NATIVE_OUT"
            if [ "$native_exit" -ne 0 ]; then
                echo "[FAIL] native_mod -- runtime exit code $native_exit"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$NATIVE_OUT"; then
                echo "[FAIL] native_mod"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] native_mod"
                PASS=$((PASS + 1))
            fi
            rm -f "$NATIVE_BIN" "$NATIVE_OUT"
        fi

        rm -f "$NATIVE_A" "$SCRIPT_DIR/native_mod.o"
    fi
fi

# Lua C API module test (--modules, lua_pcallk yieldability)
CAPI_SRC="$SCRIPT_DIR/conformance/capi_mod.cpp"
CAPI_TEST_LUA="$SCRIPT_DIR/conformance/test_capi_mod.lua"
CAPI_BIN="$SCRIPT_DIR/capi_mod_test"
if [ -f "$CAPI_SRC" ] && [ -f "$CAPI_TEST_LUA" ]; then
    g++ -c -std=c++20 -fPIC -I "$ROOT_DIR/include" -o "$SCRIPT_DIR/capi_mod.o" "$CAPI_SRC" 2>/dev/null
    if [ -f "$SCRIPT_DIR/capi_mod.o" ]; then
        CAPI_A="$SCRIPT_DIR/capi_mod.a"
        ar rcs "$CAPI_A" "$SCRIPT_DIR/capi_mod.o" 2>/dev/null

        CAPI_OUT="$SCRIPT_DIR/capi_mod_out.log"
        "$COMPILER" "$CAPI_TEST_LUA" --modules capi_mod --output "$CAPI_BIN" 2>/dev/null
        if [ -f "$CAPI_BIN" ]; then
            "$CAPI_BIN" > "$CAPI_OUT" 2>&1
            capi_exit=$?
            cat "$CAPI_OUT"
            if [ "$capi_exit" -ne 0 ]; then
                echo "[FAIL] capi_mod -- runtime exit code $capi_exit"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$CAPI_OUT"; then
                echo "[FAIL] capi_mod"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] capi_mod"
                PASS=$((PASS + 1))
            fi
            rm -f "$CAPI_BIN" "$CAPI_OUT"
        else
            echo "[FAIL] capi_mod -- linking with clx compiler failed"
            FAIL=$((FAIL + 1))
        fi

        rm -f "$CAPI_A" "$SCRIPT_DIR/capi_mod.o"
    else
        echo "[FAIL] capi_mod -- g++ compilation of capi_mod.cpp failed"
        FAIL=$((FAIL + 1))
    fi
fi

# Lua C API scheduler test (--modules, C-driven coroutines)
SCHED_SRC="$SCRIPT_DIR/conformance/capi_sched_mod.cpp"
SCHED_TEST_LUA="$SCRIPT_DIR/conformance/test_capi_sched.lua"
SCHED_BIN="$SCRIPT_DIR/capi_sched_mod_test"
if [ -f "$SCHED_SRC" ] && [ -f "$SCHED_TEST_LUA" ]; then
    g++ -c -std=c++20 -fPIC -I "$ROOT_DIR/include" -o "$SCRIPT_DIR/capi_sched_mod.o" "$SCHED_SRC" 2>/dev/null
    if [ -f "$SCRIPT_DIR/capi_sched_mod.o" ]; then
        SCHED_A="$SCRIPT_DIR/capi_sched_mod.a"
        ar rcs "$SCHED_A" "$SCRIPT_DIR/capi_sched_mod.o" 2>/dev/null

        SCHED_OUT="$SCRIPT_DIR/capi_sched_mod_out.log"
        "$COMPILER" "$SCHED_TEST_LUA" --modules capi_sched_mod --output "$SCHED_BIN" 2>/dev/null
        if [ -f "$SCHED_BIN" ]; then
            "$SCHED_BIN" > "$SCHED_OUT" 2>&1
            sched_exit=$?
            cat "$SCHED_OUT"
            if [ "$sched_exit" -ne 0 ]; then
                echo "[FAIL] capi_sched_mod -- runtime exit code $sched_exit"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$SCHED_OUT"; then
                echo "[FAIL] capi_sched_mod"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] capi_sched_mod"
                PASS=$((PASS + 1))
            fi
            rm -f "$SCHED_BIN" "$SCHED_OUT"
        else
            echo "[FAIL] capi_sched_mod -- linking with clx compiler failed"
            FAIL=$((FAIL + 1))
        fi

        rm -f "$SCHED_A" "$SCRIPT_DIR/capi_sched_mod.o"
    else
        echo "[FAIL] capi_sched_mod -- g++ compilation of capi_sched_mod.cpp failed"
        FAIL=$((FAIL + 1))
    fi
fi

# Lua C API light userdata test (--modules, value type separation)
LUD_SRC="$SCRIPT_DIR/conformance/capi_lightud_mod.cpp"
LUD_TEST_LUA="$SCRIPT_DIR/conformance/test_capi_lightud.lua"
LUD_BIN="$SCRIPT_DIR/capi_lightud_mod_test"
if [ -f "$LUD_SRC" ] && [ -f "$LUD_TEST_LUA" ]; then
    g++ -c -std=c++20 -fPIC -I "$ROOT_DIR/include" -o "$SCRIPT_DIR/capi_lightud_mod.o" "$LUD_SRC" 2>/dev/null
    if [ -f "$SCRIPT_DIR/capi_lightud_mod.o" ]; then
        LUD_A="$SCRIPT_DIR/capi_lightud_mod.a"
        ar rcs "$LUD_A" "$SCRIPT_DIR/capi_lightud_mod.o" 2>/dev/null

        LUD_OUT="$SCRIPT_DIR/capi_lightud_mod_out.log"
        "$COMPILER" "$LUD_TEST_LUA" --modules capi_lightud_mod --output "$LUD_BIN" 2>/dev/null
        if [ -f "$LUD_BIN" ]; then
            "$LUD_BIN" > "$LUD_OUT" 2>&1
            lud_exit=$?
            cat "$LUD_OUT"
            if [ "$lud_exit" -ne 0 ]; then
                echo "[FAIL] capi_lightud_mod -- runtime exit code $lud_exit"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$LUD_OUT"; then
                echo "[FAIL] capi_lightud_mod"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] capi_lightud_mod"
                PASS=$((PASS + 1))
            fi
            rm -f "$LUD_BIN" "$LUD_OUT"
        else
            echo "[FAIL] capi_lightud_mod -- linking with clx compiler failed"
            FAIL=$((FAIL + 1))
        fi

        rm -f "$LUD_A" "$SCRIPT_DIR/capi_lightud_mod.o"
    else
        echo "[FAIL] capi_lightud_mod -- g++ compilation of capi_lightud_mod.cpp failed"
        FAIL=$((FAIL + 1))
    fi
fi

# Lua C API userdata finalizer test (--modules, __gc at collection and at state close)
GCM_SRC="$SCRIPT_DIR/conformance/capi_gc_mod.cpp"
GCM_TEST_LUA="$SCRIPT_DIR/conformance/test_capi_gc.lua"
GCM_BIN="$SCRIPT_DIR/capi_gc_mod_test"
if [ -f "$GCM_SRC" ] && [ -f "$GCM_TEST_LUA" ]; then
    g++ -c -std=c++20 -fPIC -I "$ROOT_DIR/include" -o "$SCRIPT_DIR/capi_gc_mod.o" "$GCM_SRC" 2>/dev/null
    if [ -f "$SCRIPT_DIR/capi_gc_mod.o" ]; then
        GCM_A="$SCRIPT_DIR/capi_gc_mod.a"
        ar rcs "$GCM_A" "$SCRIPT_DIR/capi_gc_mod.o" 2>/dev/null

        GCM_OUT="$SCRIPT_DIR/capi_gc_mod_out.log"
        "$COMPILER" "$GCM_TEST_LUA" --modules capi_gc_mod --output "$GCM_BIN" 2>/dev/null
        if [ -f "$GCM_BIN" ]; then
            "$GCM_BIN" > "$GCM_OUT" 2>&1
            gcm_exit=$?
            cat "$GCM_OUT"
            if [ "$gcm_exit" -ne 0 ]; then
                echo "[FAIL] capi_gc_mod -- runtime exit code $gcm_exit"
                FAIL=$((FAIL + 1))
            elif grep -q "\[FAIL\]" "$GCM_OUT"; then
                echo "[FAIL] capi_gc_mod"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS] capi_gc_mod"
                PASS=$((PASS + 1))
            fi
            rm -f "$GCM_BIN" "$GCM_OUT"
        else
            echo "[FAIL] capi_gc_mod -- linking with clx compiler failed"
            FAIL=$((FAIL + 1))
        fi

        rm -f "$GCM_A" "$SCRIPT_DIR/capi_gc_mod.o"
    else
        echo "[FAIL] capi_gc_mod -- g++ compilation of capi_gc_mod.cpp failed"
        FAIL=$((FAIL + 1))
    fi
fi

# Multi-module static test (package.lua + mymod.lua)
echo ""
echo "--- package.lua + mymod.lua ---"
PKG_BIN="$SCRIPT_DIR/package_mymod_test"
"$COMPILER" "$SCRIPT_DIR/conformance/package.lua" "$SCRIPT_DIR/conformance/mymod.lua" --output "$PKG_BIN" 2>"$SCRIPT_DIR/package_compile.log"
if [ -f "$PKG_BIN" ]; then
    "$PKG_BIN" > "$SCRIPT_DIR/package_output.log" 2>&1
    pkg_exit=$?
    cat "$SCRIPT_DIR/package_output.log"
    if [ "$pkg_exit" -ne 0 ]; then
        echo "[FAIL] package+mymod -- runtime exit code $pkg_exit"
        FAIL=$((FAIL + 1))
    elif grep -q "\[FAIL\]" "$SCRIPT_DIR/package_output.log"; then
        echo "[FAIL] package+mymod"
        FAIL=$((FAIL + 1))
    else
        echo "[PASS] package+mymod"
        PASS=$((PASS + 1))
    fi
    rm -f "$PKG_BIN"
else
    echo "[FAIL] package+mymod -- compilation failed"
    cat "$SCRIPT_DIR/package_compile.log"
    FAIL=$((FAIL + 1))
fi
rm -f "$SCRIPT_DIR/package_compile.log" "$SCRIPT_DIR/package_output.log"

# Cross-TU struct shape-name collision (struct_odr_main + struct_odr_a + struct_odr_b)
echo ""
echo "--- struct_odr (cross-TU struct name collision) ---"
ODR_BIN="$SCRIPT_DIR/struct_odr_test"
"$COMPILER" "$SCRIPT_DIR/conformance/struct_odr_main.lua" "$SCRIPT_DIR/conformance/struct_odr_a.lua" "$SCRIPT_DIR/conformance/struct_odr_b.lua" --output "$ODR_BIN" 2>"$SCRIPT_DIR/struct_odr_compile.log"
if [ -f "$ODR_BIN" ]; then
    "$ODR_BIN" > "$SCRIPT_DIR/struct_odr_output.log" 2>&1
    odr_exit=$?
    cat "$SCRIPT_DIR/struct_odr_output.log"
    if [ "$odr_exit" -ne 0 ]; then
        echo "[FAIL] struct_odr -- runtime exit code $odr_exit"
        FAIL=$((FAIL + 1))
    elif grep -q "\[FAIL\]" "$SCRIPT_DIR/struct_odr_output.log"; then
        echo "[FAIL] struct_odr"
        FAIL=$((FAIL + 1))
    else
        echo "[PASS] struct_odr"
        PASS=$((PASS + 1))
    fi
    rm -f "$ODR_BIN"
else
    echo "[FAIL] struct_odr -- compilation failed"
    cat "$SCRIPT_DIR/struct_odr_compile.log"
    FAIL=$((FAIL + 1))
fi
rm -f "$SCRIPT_DIR/struct_odr_compile.log" "$SCRIPT_DIR/struct_odr_output.log"

# Cross-module global/table sharing safety (crossmod_main + modules)
echo ""
echo "--- crossmod (cross-module sharing safety) ---"
CROSS_BIN="$SCRIPT_DIR/crossmod_test"
"$COMPILER" "$SCRIPT_DIR/conformance/crossmod_main.lua" "$SCRIPT_DIR/conformance/crossmod_escape.lua" "$SCRIPT_DIR/conformance/crossmod_mutator.lua" "$SCRIPT_DIR/conformance/crossmod_mutator_meta.lua" "$SCRIPT_DIR/conformance/crossmod_owner.lua" "$SCRIPT_DIR/conformance/crossmod_const.lua" "$SCRIPT_DIR/conformance/crossmod_order.lua" --output "$CROSS_BIN" 2>"$SCRIPT_DIR/crossmod_compile.log"
if [ -f "$CROSS_BIN" ]; then
    "$CROSS_BIN" > "$SCRIPT_DIR/crossmod_output.log" 2>&1
    cross_exit=$?
    cat "$SCRIPT_DIR/crossmod_output.log"
    if [ "$cross_exit" -ne 0 ]; then
        echo "[FAIL] crossmod -- runtime exit code $cross_exit"
        FAIL=$((FAIL + 1))
    elif grep -q "\[FAIL\]" "$SCRIPT_DIR/crossmod_output.log"; then
        echo "[FAIL] crossmod"
        FAIL=$((FAIL + 1))
    else
        echo "[PASS] crossmod"
        PASS=$((PASS + 1))
    fi
    rm -f "$CROSS_BIN"
else
    echo "[FAIL] crossmod -- compilation failed"
    cat "$SCRIPT_DIR/crossmod_compile.log"
    FAIL=$((FAIL + 1))
fi
rm -f "$SCRIPT_DIR/crossmod_compile.log" "$SCRIPT_DIR/crossmod_output.log"

# C++ error line inside a multiline extern block
echo ""
echo "--- extern error line ---"
if bash "$SCRIPT_DIR/test-extern-error-line.sh"; then
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Filtered startup string library opening rules
echo ""
echo "--- string library open ---"
if bash "$SCRIPT_DIR/test-string-open.sh"; then
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

echo ""
echo "Results: $PASS passed, $FAIL failed."
if [ "$FAIL" -gt 0 ]; then exit 1; fi
