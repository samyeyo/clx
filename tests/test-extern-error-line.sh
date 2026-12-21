#!/bin/bash
# C++ errors in a multiline extern block must report the Lua source line.
# The sources live in tests/extern_error_line so this check and
# test-extern-error-line.bat compile exactly the same Lua text.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"
SRC_DIR="$SCRIPT_DIR/extern_error_line"

if [ -x "$ROOT_DIR/build/clx" ]; then
    COMPILER="$ROOT_DIR/build/clx"
elif [ -x "$ROOT_DIR/build/bin/clx" ]; then
    COMPILER="$ROOT_DIR/build/bin/clx"
elif command -v clx >/dev/null 2>&1; then
    COMPILER="$(command -v clx)"
else
    echo "[FAIL] extern error line -- compiler not found"
    exit 1
fi

TMP_DIR="${TMPDIR:-/tmp}/clx-extern-line.$$"
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM
mkdir -p "$TMP_DIR" || exit 1
export CLX_NO_CACHE=1

# check_line: compile one bad block and require an error on the given Lua line
check_line() {
    local name="$1"
    local line="$2"
    local src="$SRC_DIR/$name.lua"
    local log="$TMP_DIR/$name.log"
    local bin="$TMP_DIR/$name"

    "$COMPILER" "$src" --output "$bin" > "$log" 2>&1
    if [ -f "$bin" ]; then
        echo "[FAIL] extern error line -- $name compiled"
        return 1
    fi
    # MSVC and clang-cl report name(line), GNU-style compilers report name:line:
    if grep -q -e "$name.lua:$line:" -e "$name.lua($line" "$log"; then
        echo "[OK]   $name reports line $line"
        return 0
    fi
    echo "[FAIL] extern error line -- $name did not report line $line"
    cat "$log"
    return 1
}

FAIL=0
check_line global_block 4 || FAIL=1
check_line local_block 5 || FAIL=1

if [ "$FAIL" -ne 0 ]; then
    echo "[FAIL] extern_error_line"
    exit 1
fi

echo "[PASS] extern_error_line"
