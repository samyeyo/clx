-- Inline named fields: a small table keeps up to three string fields in LTable.
-- A fourth field falls back to the hash. These cases check the fallback, deletion,
-- iteration, weak tables, finalizers, and the VM copy path.

local passed = 0
local failed = 0

local function check(ok, name, actual, expected)
    if ok then
        passed = passed + 1
        print("[OK]   ", name)
    else
        failed = failed + 1
        print("[FAIL] ", name, "| Expected:", expected, "Got:", actual)
    end
end

local function eq(actual, expected, name)
    check(actual == expected, name, actual, expected)
end

local function pair_count(t)
    local n = 0
    for _ in pairs(t) do
        n = n + 1
    end
    return n
end

local function print_summary()
    print("-----")
    print("SUITE :", "INLINE_FIELDS")
    print("PASS  :", passed)
    print("FAIL  :", failed)
    print("-----")
end

print("----------------- 1. Inline fields and overflow")
local t = { a = 1, b = 2, c = 3 }
eq(t.a, 1, "first field")
eq(t.b, 2, "second field")
eq(t.c, 3, "third field")
t.d = 4
t.e = 5
eq(t.a, 1, "inline field after overflow")
eq(t.d, 4, "fourth field falls back")
eq(t.e, 5, "fifth field falls back")
eq(pair_count(t), 5, "pairs sees all five fields")
t[1] = 10
eq(t[1], 10, "array part beside inline fields")
eq(pair_count(t), 6, "pairs sees array and fields")

print("----------------- 1b. Array constructor with later named fields")
local ac = { 10, 20 }
ac.x = 1
ac.y = 2
ac.z = 3
ac.w = 4
eq(ac[1], 10, "compact table keeps array index 1")
eq(ac[2], 20, "compact table keeps array index 2")
eq(ac.x, 1, "named field on a compact table")
eq(ac.w, 4, "overflow field on a compact table")
eq(pair_count(ac), 6, "pairs sees compact array and named fields")

print("----------------- 2. Delete and re-add")
local u = { x = 1, y = 2, z = 3 }
u.y = nil
eq(u.y, nil, "deleted field is nil")
eq(pair_count(u), 2, "pairs skips deleted field")
u.y = 20
eq(u.y, 20, "re-added field")
u.w = 4
eq(u.w, 4, "new field reuses a deleted slot")
eq(pair_count(u), 4, "pairs sees re-added and new fields")
u.x = nil
u.y = nil
u.z = nil
u.w = nil
eq(pair_count(u), 0, "all fields deleted")
u.p = 7
u.q = 8
u.r = 9
eq(u.p + u.q + u.r, 24, "three new fields after deleting all")
eq(pair_count(u), 3, "pairs sees the three new fields")

print("----------------- 3. Pairs and next")
local p = { 10, 20, a = 1, b = 2, c = 3, d = 4 }
eq(pair_count(p), 6, "pairs counts array and hash parts")
local seen = {}
for k, v in pairs(p) do
    seen[k] = v
end
eq(seen[1], 10, "pairs sees array index 1")
eq(seen[2], 20, "pairs sees array index 2")
eq(seen.a, 1, "pairs sees inline a")
eq(seen.d, 4, "pairs sees overflow d")
local k, v = next(p)
check(k ~= nil and v ~= nil, "next returns the first pair")

print("----------------- 4. Weak tables")
local weak = setmetatable({}, { __mode = "v" })
weak.keep = 1
weak.gone = {}
collectgarbage("collect")
eq(weak.keep, 1, "weak table keeps a scalar")
eq(weak.gone, nil, "weak table clears a dead value")

local weak2 = { keep = 1, gone = {} }
setmetatable(weak2, { __mode = "v" })
collectgarbage("collect")
eq(weak2.keep, 1, "inline fields moved when the weak metatable was set")
eq(weak2.gone, nil, "weak value cleared after moving inline fields")

local compact_weak = setmetatable({ 1, 2 }, { __mode = "v" })
compact_weak.keep = 1
compact_weak.gone = {}
collectgarbage("collect")
eq(compact_weak[1], 1, "compact table keeps its array part")
eq(compact_weak.keep, 1, "compact weak table keeps a scalar")
eq(compact_weak.gone, nil, "compact weak value cleared")

print("----------------- 5. Finalizers")
local runs = 0
do
    local f = setmetatable({ a = 1, b = 2 }, { __gc = function() runs = runs + 1 end })
    f = nil
end
collectgarbage("collect")
eq(runs, 1, "table finalizer runs once")

local compact_runs = 0
do
    local f = setmetatable({ 1, 2 }, { __gc = function() compact_runs = compact_runs + 1 end })
    f = nil
end
collectgarbage("collect")
eq(compact_runs, 1, "compact array table finalizer runs once")

local replaced = ""
do
    local mt = { __gc = function() replaced = "first" end }
    local f = setmetatable({ a = 1 }, mt)
    mt.__gc = function() replaced = "second" end
    f = nil
end
collectgarbage("collect")
eq(replaced, "second", "replaced inline __gc runs")

local cleared = 0
do
    local mt = { __gc = function() cleared = cleared + 1 end }
    local f = setmetatable({ a = 1 }, mt)
    mt.__gc = nil
    f = nil
end
collectgarbage("collect")
eq(cleared, 0, "cleared inline __gc does not run")

print("----------------- 6. VM copy")
if type(load) == "function" then
    local sum = load("return function(t) return t.a + t.b end")()
    eq(sum({ a = 10, b = 32 }), 42, "clx table copied to the VM")

    local make = load("return function() return { x = 1, y = 2, z = 3, w = 4 } end")()
    local vm = make()
    eq(vm.x, 1, "VM table copied to clx: x")
    eq(vm.w, 4, "VM table copied to clx: overflow field w")
    eq(vm.y + vm.z, 5, "VM table copied to clx: y + z")

    local bump = load("return function(t) t.x = t.x + 1; return t.x end")()
    local c = { x = 5, y = 6 }
    eq(bump(c), 6, "clx table copied to the VM and changed")
    eq(c.x, 6, "VM change copied back to clx")
else
    print("[OK]   VM copy skipped (no load(); run with --dynamic)")
end

print_summary()
