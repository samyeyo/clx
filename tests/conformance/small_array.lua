-- Small arrays: dynamic writes from an empty table start in the inline two-slot buffer.
-- The third element moves the array to the heap; these cases check the transition,
-- values, named fields, hash migration, and later writes.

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

print("----------------- 1. First two array writes")
local t = {}
eq(#t, 0, "empty table has length zero")
t[1] = 10
eq(t[1], 10, "first write is readable")
eq(#t, 1, "first write extends the length")
t[2] = 20
eq(t[2], 20, "second write is readable")
eq(#t, 2, "second write extends the length")
eq(pair_count(t), 2, "pairs sees both array entries")

print("----------------- 2. Third write grows the array")
t[3] = 30
eq(t[1], 10, "first value survives the growth")
eq(t[2], 20, "second value survives the growth")
eq(t[3], 30, "third value is readable")
eq(#t, 3, "third write extends the length")

print("----------------- 3. Many writes")
local a = {}
for i = 1, 10 do
    a[i] = i * 2
end
eq(#a, 10, "loop fills ten entries")
eq(a[1], 2, "loop first value")
eq(a[2], 4, "loop second value")
eq(a[10], 20, "loop last value")

print("----------------- 4. Numeric key 2 before key 1")
local g = {}
g[2] = "b"
g[1] = "a"
eq(g[1], "a", "late key 1 is readable")
eq(g[2], "b", "early hash key 2 survives")
eq(#g, 2, "hash key 2 moves into the array")

print("----------------- 5. Named fields before the array")
local mixed = {}
mixed.name = "node"
mixed[1] = 1
mixed[2] = 2
eq(mixed.name, "node", "inline field before the array")
eq(mixed[1], 1, "array entry with a named field")
eq(mixed[2], 2, "second array entry with a named field")
mixed[3] = 3
mixed.age = 7
eq(mixed.name, "node", "inline field survives array growth")
eq(mixed.age, 7, "second inline field after array growth")
eq(mixed[3], 3, "array growth with named fields")
eq(pair_count(mixed), 5, "pairs counts array and named fields")

print("----------------- 6. Overflow named fields before the array")
local record = { a = 1, b = 2, c = 3, d = 4 }
record[1] = 10
record[2] = 20
record[3] = 30
eq(record.a, 1, "first inline field")
eq(record.b, 2, "second inline field")
eq(record.c, 3, "third inline field")
eq(record.d, 4, "overflow field")
eq(record[1], 10, "array entry beside overflow field")
eq(record[3], 30, "grown array beside overflow field")
eq(pair_count(record), 7, "pairs counts all record entries")

print("----------------- 7. table.insert")
local q = {}
table.insert(q, "x")
table.insert(q, "y")
table.insert(q, "z")
eq(#q, 3, "table.insert fills three entries")
eq(q[1], "x", "table.insert first value")
eq(q[2], "y", "table.insert second value")
eq(q[3], "z", "table.insert third value")

print("----------------- 8. Metatable")
local mt = {}
local m = setmetatable({}, mt)
m[1] = 1
m[2] = 2
m[3] = 3
eq(getmetatable(m), mt, "metatable is kept")
eq(m[1], 1, "first entry with a metatable")
eq(m[3], 3, "grown entry with a metatable")

print("----------------- 9. Delete and refill")
local d = {}
d[1] = 1
d[2] = 2
d[1] = nil
eq(d[1], nil, "deleted first entry")
eq(d[2], 2, "second entry survives the delete")
d[3] = 3
eq(d[3], 3, "refill after delete")
eq(pair_count(d), 2, "pairs counts live entries after delete")

print("----------------- 10. Sparse slots keep array placement")
local sp = {}
sp[1] = 1
sp[3] = 3
eq(sp[1], 1, "sparse first entry")
eq(sp[3], 3, "sparse third entry")
eq(next(sp, 2), 3, "next from a sparse hole finds the third slot")
local sp2 = {}
sp2[1] = nil
sp2[3] = "b"
eq(next(sp2, 2), 3, "next after a nil first entry finds the third slot")

print("----------------- 11. Array constructor stays small")
local c = { 1, 2 }
c[3] = 3
eq(c[1], 1, "constructed first entry")
eq(c[2], 2, "constructed second entry")
eq(c[3], 3, "constructed array grows to three")

print("-----")
print("SUITE :", "SMALL_ARRAY")
print("PASS  :", passed)
print("FAIL  :", failed)
print("-----")

if failed ~= 0 then
    os.exit(1)
end
