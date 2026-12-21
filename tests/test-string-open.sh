#!/bin/bash
# Filtered startup opens the string library only when a script can reach it.
# Compile each case with --cpp and inspect the generated startup code.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"

if [ -x "$ROOT_DIR/build/clx" ]; then
    COMPILER="$ROOT_DIR/build/clx"
elif [ -x "$ROOT_DIR/build/bin/clx" ]; then
    COMPILER="$ROOT_DIR/build/bin/clx"
elif command -v clx >/dev/null 2>&1; then
    COMPILER="$(command -v clx)"
else
    echo "[FAIL] string library open -- compiler not found"
    exit 1
fi

TMP_DIR="${TMPDIR:-/tmp}/clx-string-open.$$"
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM
mkdir -p "$TMP_DIR" || exit 1
export CLX_NO_CACHE=1

FAIL=0

# check_case: write one Lua source from stdin and check if the startup opens the string library
check_case() {
    local name="$1"
    local expect="$2"
    local flags="${3:-}"

    cat > "$TMP_DIR/$name.lua"
    "$COMPILER" --cpp $flags "$TMP_DIR/$name.lua" -o "$TMP_DIR/$name" > "$TMP_DIR/$name.log" 2>&1
    if [ ! -f "$TMP_DIR/$name.cpp" ]; then
        echo "[FAIL] string library open -- $name did not emit C++"
        cat "$TMP_DIR/$name.log"
        FAIL=$((FAIL + 1))
        return
    fi

    local got="closed"
    if grep -qF "clx::luastd_string(L);" "$TMP_DIR/$name.cpp"; then
        got="open"
    fi

    if [ "$got" = "$expect" ]; then
        echo "[OK]   $name: string library $got"
    else
        echo "[FAIL] string library open -- $name: expected $expect, got $got"
        FAIL=$((FAIL + 1))
    fi
}

check_case literal closed <<'EOF'
local s = "abc"
assert(tostring(s) == s)
EOF

check_case table_receiver closed <<'EOF'
local t = { upper = function() return "ok" end }
assert(t.upper() == "ok")
EOF

check_case unrelated_field closed <<'EOF'
local s = tostring(1)
assert(s.unknown == nil)
EOF

check_case direct_builtin closed <<'EOF'
assert(string.upper("abc") == "ABC")
EOF

check_case method open <<'EOF'
local s = tostring(42)
assert(s:upper() == "42")
EOF

check_case bracket_field open <<'EOF'
local s = tostring(42)
assert(s["upper"](s) == "42")
EOF

check_case dynamic_key open <<'EOF'
local function field(obj, key, depth)
    if depth > 0 then
        return field(obj, key, depth - 1)
    end
    return obj[key]
end
local s = tostring(42)
local upper = field(s, "upper", 1)
assert(upper(s) == "42")
EOF

check_case string_global open <<'EOF'
local m = string
assert(m.upper("abc") == "ABC")
EOF

check_case getmetatable open <<'EOF'
assert(type(getmetatable(tostring(1))) == "table")
EOF

check_case debug_global open <<'EOF'
assert(type(debug.getmetatable(tostring(1))) == "table")
EOF

check_case std_module_flag open "--modules string" <<'EOF'
local x = 1
assert(x == 1)
EOF

if [ "$FAIL" -ne 0 ]; then
    echo "[FAIL] string library open"
    exit 1
fi

echo "[PASS] string library open"
exit 0
