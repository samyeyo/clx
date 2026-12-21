-- Regression test: %s*() fast path edge cases for find and match.

local pass, fail = 0, 0
local function eq(actual, expected, name)
    if actual == expected then
        pass = pass + 1
    else
        fail = fail + 1
        print("[FAIL] " .. name .. ": got " .. tostring(actual) .. ", expected " .. tostring(expected))
    end
end

local function check(name, expected, ...)
    local n = select('#', ...)
    local parts = {}
    for i = 1, n do
        local v = select(i, ...)
        parts[i] = v == nil and "nil" or tostring(v)
    end
    eq(table.concat(parts, ","), expected, name)
end

check("find empty", "1,0,1", string.find("", "%s*()"))
check("match empty", "1", string.match("", "%s*()"))
check("find no whitespace", "1,0,1", string.find("abc", "%s*()"))
check("match no whitespace", "1", string.match("abc", "%s*()"))
check("find all whitespace", "1,3,4", string.find("   ", "%s*()"))
check("match all whitespace", "4", string.match("   ", "%s*()"))
check("find all ASCII whitespace", "1,6,7", string.find("\t\n\v\f\r x", "%s*()"))
check("match all ASCII whitespace", "7", string.match("\t\n\v\f\r x", "%s*()"))

check("find init 0", "1,2,3", string.find("  abc", "%s*()", 0))
check("find init -2", "4,3,4", string.find("  abc", "%s*()", -2))
check("find init 4", "4,3,4", string.find("  abc", "%s*()", 4))
check("find init 5", "5,4,5", string.find("  abc", "%s*()", 5))
check("find init past end", "nil", string.find("  abc", "%s*()", 99))
check("match init past end", "nil", string.match("  abc", "%s*()", 99))
check("match init 3", "3", string.match("  abc", "%s*()", 3))

check("find plain true miss", "nil", string.find("  abc", "%s*()", 1, true))
check("find plain true hit", "3,7", string.find("xx%s*()yy", "%s*()", 1, true))
check("find plain false", "1,2,3", string.find("  abc", "%s*()", 1, false))
check("find init float", "2,2,3", string.find("  abc", "%s*()", 2.0))
check("match init float", "3", string.match("  abc", "%s*()", 2.0))

local ok, a, b, c = pcall(string.find, 12345, "%s*()")
eq(ok, true, "find coerced number string succeeds")
eq(a, 1, "find coerced number start")
eq(b, 0, "find coerced number end")
eq(c, 1, "find coerced number capture")

local ok2, m = pcall(string.match, 12345, "%s*()")
eq(ok2, true, "match coerced number string succeeds")
eq(m, 1, "match coerced number capture")

local ok3, a3, b3, c3 = pcall(string.find, "  abc", "%s*()", "2")
eq(ok3, true, "find numeric-string init succeeds")
eq(a3, 2, "find numeric-string init start")
eq(b3, 2, "find numeric-string init end")
eq(c3, 3, "find numeric-string init capture")

check("find extra pattern suffix", "1,5,3", string.find("  abc", "%s*()abc"))
check("match extra pattern suffix", "3", string.match("  abc", "%s*()abc"))
check("match whitespace without capture", "  ", string.match("  abc", "%s*"))
check("match anchored whitespace capture", "2", string.match(" abc", "^%s*()"))
check("find after NUL", "2,3,4", string.find("\0 \tX", "%s*()", 2))
check("find at NUL", "1,0,1", string.find("\0 \tX", "%s*()"))
check("find high byte", "1,1,2", string.find(" " .. string.char(255) .. "x", "%s*()"))
check("find middle init 4", "4,5,6", string.find("abc  def", "%s*()", 4))
check("find middle init 3", "3,2,3", string.find("abc  def", "%s*()", 3))

local ok4, r = pcall(string.match, "  abc", "%s*()", 1, true)
eq(ok4, true, "match ignores extra plain-like argument")
eq(r, 3, "match extra argument capture")

print(string.format("pass=%d fail=%d", pass, fail))
if fail > 0 then
    error("REGRESSION: %s*() edge-case test failed")
end
