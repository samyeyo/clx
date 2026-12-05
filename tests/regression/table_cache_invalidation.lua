local passed = 0
local failed = 0

local function assert_eq(actual, expected, name)
    if actual == expected then
        passed = passed + 1
        print("[OK]   ", name)
    else
        failed = failed + 1
        print("[FAIL] ", name, "| Expected:", expected, "Got:", actual)
    end
end

local index_calls = 0
local function counting_index()
    index_calls = index_calls + 1
    return "missing"
end

local t = { x = 1, y = 2 }
assert_eq(t.x, 1, "live field read")
t.x = nil
setmetatable(t, { __index = counting_index })
index_calls = 0
assert_eq(t.x, "missing", "deleted field first read uses __index")
assert_eq(t.x, "missing", "deleted field second read uses __index")
assert_eq(t.x, "missing", "deleted field third read uses __index")
assert_eq(index_calls, 3, "deleted field invokes __index on every read")
assert_eq(t.y, 2, "sibling field still reads its value")

t.x = 10
assert_eq(t.x, 10, "reinserted field shadows __index")
assert_eq(index_calls, 3, "live field does not invoke __index")
t.x = nil
assert_eq(t.x, "missing", "deleted again after reinsert")
assert_eq(index_calls, 4, "deleted key is not served from a stale slot")

setmetatable(t, { __index = { x = "table-index" } })
assert_eq(t.x, "table-index", "deleted field with table __index")
assert_eq(t.x, "table-index", "deleted field with table __index repeated")

setmetatable(t, nil)
assert_eq(t.x, nil, "deleted field without metatable")

local function fresh_target()
    local f = {}
    for i = 1, 40 do f["k" .. i] = i end
    for i = 1, 40 do local _ = f["k" .. i] end
    for i = 1, 40 do f["k" .. i] = nil end
    return f
end

local spread = fresh_target()
setmetatable(spread, { __index = counting_index })
index_calls = 0
for i = 1, 40 do
    assert_eq(spread["k" .. i], "missing", "deleted key " .. i .. " uses __index")
end
assert_eq(index_calls, 40, "every deleted key reaches __index")

for i = 1, 40 do spread["n" .. i] = i end
index_calls = 0
for i = 1, 40 do
    assert_eq(spread["k" .. i], "missing", "deleted key after slot reuse " .. i)
end
assert_eq(index_calls, 40, "reused slots do not serve deleted keys")

local migrated = {}
migrated[1000] = "far"
assert_eq(migrated[1000], "far", "hash-part integer key before migration")
for i = 1, 1000 do migrated[i] = i end
assert_eq(migrated[1000], 1000, "integer key moved into the array part")
assert_eq(migrated[500], 500, "array part value after migration")
migrated[1000] = nil
setmetatable(migrated, { __index = counting_index })
index_calls = 0
assert_eq(migrated[1000], "missing", "deleted migrated key uses __index")
assert_eq(index_calls, 1, "deleted migrated key reaches __index once")

local numeric = {}
numeric[1000000000] = "big"
assert_eq(numeric[1000000000], "big", "large integer key")
assert_eq(numeric[1000000000.0], "big", "large float key sees integer slot")
assert_eq(numeric[1000000000.0], "big", "large float key repeated")
numeric[1000000000.0] = "replaced"
assert_eq(numeric[1000000000], "replaced", "cross-type numeric update visible")

local raw = { a = 1 }
raw.a = nil
assert_eq(rawget(raw, "a"), nil, "rawget bypasses __index")

local weak = setmetatable({}, { __mode = "v", __index = counting_index })
do
    local temporary = {}
    weak.a = temporary
end
assert_eq(weak.a ~= nil, true, "weak value visible before collection")
collectgarbage("collect")
index_calls = 0
assert_eq(weak.a, "missing", "collected weak value uses __index")
assert_eq(index_calls, 1, "collected weak value reaches __index once")

print("-----")
print("SUITE :", "table cache invalidation")
print("PASS  :", passed)
print("FAIL  :", failed)
print("-----")
if failed > 0 then
    error("table_cache_invalidation: " .. failed .. " failure(s)")
end
