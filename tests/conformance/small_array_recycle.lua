-- A recycled table must start with no array storage. A stale array hint let a direct
-- t[i] = v write skip the __newindex metamethod on the next life of the table.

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

-- churn: make short-lived tables that end in the inline two-slot buffer, plus some
-- that grow to a heap array, then force them onto the table free list
local function churn(n)
    for i = 1, n do
        local g = {}
        g[1] = i
        g[2] = i + 1
        if i % 4 == 0 then
            g[3] = i + 2
        end
    end
    collectgarbage("collect")
    collectgarbage("collect")
end

print("----------------- 1. Recycled table calls __newindex")
local bad_round = 0
local hits = 0
for round = 1, 50 do
    churn(40)
    local t = setmetatable({}, { __newindex = function(_, _, _) hits = hits + 1 end })
    local before = hits
    t[1] = round
    t[2] = round
    if hits ~= before + 2 or rawget(t, 1) ~= nil or rawget(t, 2) ~= nil then
        bad_round = round
    end
end
eq(bad_round, 0, "first array writes on a recycled table call __newindex")
eq(hits, 100, "every recycled table called __newindex twice")

print("----------------- 2. Recycled table stores through __newindex")
local store_bad = 0
for round = 1, 20 do
    churn(20)
    local t = setmetatable({}, { __newindex = function(tt, k, v) rawset(tt, k, v) end })
    t[1] = round
    if rawget(t, 1) ~= round then
        store_bad = round
    end
end
eq(store_bad, 0, "__newindex can rawset into a recycled table")

print("----------------- 3. Recycled table without a metatable")
local value_bad = 0
for round = 1, 50 do
    churn(40)
    local w = {}
    w[1] = round
    w[2] = round + 1
    if w[1] ~= round or w[2] ~= round + 1 or #w ~= 2 or w[3] ~= nil then
        value_bad = round
    end
end
eq(value_bad, 0, "recycled table starts empty and takes new values")

print("----------------- 4. Recycled table sees no old keys")
local stale_bad = 0
for round = 1, 20 do
    churn(20)
    local w = {}
    if next(w) ~= nil or #w ~= 0 then
        stale_bad = round
    end
end
eq(stale_bad, 0, "recycled table has no stale keys")

print("----")
print("SUITE :", "SMALL_ARRAY_RECYCLE")
print("PASS  :", passed)
print("FAIL  :", failed)
print("----")

if failed ~= 0 then
    os.exit(1)
end
