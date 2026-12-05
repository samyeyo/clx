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

local function make_objects(n)
    local t = {}
    for i = 1, n do t[i] = { value = i } end
    return t
end

local objects = make_objects(300)

local function grab(a, b, c)
    collectgarbage("collect")
    collectgarbage("collect")
    return a, b, c
end

local function grab_two(a, b)
    collectgarbage("collect")
    return a, b
end

local plain_ok = true
for i = 1, 300 do
    local obj = objects[i]
    local r1, r2, r3 = grab(obj, "literal", i)
    if r1 ~= obj or r2 ~= "literal" or r3 ~= i then plain_ok = false end
end
assert_eq(plain_ok, true, "plain arguments survive collection in callee")

local table_ok = true
for i = 1, 300 do
    local obj = objects[i]
    local r1, r2 = grab_two(obj, { i })
    if r1 ~= obj or r2[1] ~= i then table_ok = false end
end
assert_eq(table_ok, true, "argument survives a later allocating argument")

local nested_ok = true
for i = 1, 300 do
    local obj = objects[i]
    local r1, r2 = grab_two(obj, grab_two(obj))
    if r1 ~= obj or r2 ~= obj then nested_ok = false end
end
assert_eq(nested_ok, true, "argument survives a later call argument")

local holder = {}
function holder:grab(a, b, c)
    collectgarbage("collect")
    return a, b, c
end
local method_ok = true
for i = 1, 300 do
    local obj = objects[i]
    local r1, r2, r3 = holder:grab(obj, "m", i)
    if r1 ~= obj or r2 ~= "m" or r3 ~= i then method_ok = false end
end
assert_eq(method_ok, true, "method arguments survive collection")

local function forward(a, b, c)
    return grab(a, b, c)
end

local return_ok = true
for i = 1, 300 do
    local obj = objects[i]
    local r1, r2, r3 = forward(obj, "ret", i)
    if r1 ~= obj or r2 ~= "ret" or r3 ~= i then return_ok = false end
end
assert_eq(return_ok, true, "return-position call arguments survive collection")

local indexed = {}
for i = 1, 200 do indexed["k" .. i] = { i } end
local visited = 0
local values_ok = true
for k, v in pairs(indexed) do
    collectgarbage("collect")
    if v[1] == nil then values_ok = false end
    visited = visited + 1
end
assert_eq(visited, 200, "generic for visits every entry across collections")
assert_eq(values_ok, true, "generic for values stay alive across collections")

local tail = 0
for i, v in ipairs(objects) do
    collectgarbage("collect")
    tail = tail + v.value
end
assert_eq(tail, 45150, "ipairs values stay alive across collections")

print("-----")
print("SUITE :", "call argument rooting")
print("PASS  :", passed)
print("FAIL  :", failed)
print("-----")
if failed > 0 then
    error("call_arg_rooting: " .. failed .. " failure(s)")
end
