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

-- #44 body reproducer: constructor typing must not survive t = z reassignment
local t = { x = 42 }
local z = {}
t = z
assert_eq(t.x, nil, "reassigned table field read is nil")

-- reassignment to another typed table must re-read the new shape
local t2 = { x = 42 }
local w = { x = 7 }
t2 = w
assert_eq(t2.x, 7, "reassigned to another record reads new value")

-- reassignment before any field read
local t3 = { x = 42 }
local u = { y = "str" }
t3 = u
assert_eq(t3.x, nil, "reassigned before read: old field gone")
assert_eq(t3.y, "str", "reassigned before read: new field visible")

-- field still numeric-typed when the table is never reassigned
local t4 = { x = 3, y = 4 }
t4.x = t4.x + 1
assert_eq(t4.x, 4, "un-reassigned record keeps numeric typing")

-- cross-function contamination (issue #44 title / #45)
local function numeric_user(f)
    return f.fields * 2
end

local function table_user(r)
    return r.fields.name
end

local rec = { fields = { name = "ok" } }
assert_eq(table_user(rec), "ok", "table_user before numeric_user")
assert_eq(numeric_user({ fields = 21 }), 42, "numeric_user gets number")
assert_eq(table_user(rec), "ok", "table_user after numeric_user")

local function hinted_fields(records)
    local total = 0
    for i = 1, #records do
        local item = records[i]
        total = total + item.x * 2
    end
    return total
end
local first, second = { x = 2 }, { x = 7 }
assert_eq(hinted_fields({ first, second, first }), 22, "field hint follows different tables")
first.x = 11
for i = 1, 100 do first["key" .. i] = i end
assert_eq(hinted_fields({ first, second }), 36, "field hint after update and rehash")
first.x = nil
setmetatable(first, { __index = function(_, key)
    collectgarbage("collect")
    if key == "x" then return 13 end
end })
assert_eq(hinted_fields({ first, second }), 40, "deleted field invokes __index after cache hit")
setmetatable(first, { __index = { x = 17 } })
assert_eq(hinted_fields({ first }), 34, "field hint observes changed metatable")
first.x = 19
assert_eq(hinted_fields({ first }), 38, "field hint sees reinserted field")
local reuse_ok = true
for i = 1, 50 do
    local temporary = { x = i }
    if hinted_fields({ temporary }) ~= i * 2 then reuse_ok = false end
    if i % 10 == 0 then collectgarbage("collect") end
end
assert_eq(reuse_ok, true, "field hint on recycled tables")

local function long_hinted_fields(records)
    local total = 0
    for i = 1, #records do
        local item = records[i]
        total = total + item.long_field_name * 2
    end
    return total
end
local long_record = { long_field_name = 5 }
assert_eq(long_hinted_fields({ long_record }), 10, "long field hint first read")
long_record.long_field_name = 12
assert_eq(long_hinted_fields({ long_record }), 24, "long field hint after mutation")

print("-----")
print("SUITE :", "numeric field reassign")
print("PASS  :", passed)
print("FAIL  :", failed)
print("-----")
if failed > 0 then
    error("numeric_field_reassign: " .. failed .. " failure(s)")
end
