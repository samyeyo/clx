-- Regression: pass_numeric_params must treat a numeric for-loop variable as
-- proven numeric only inside its own function. A local with the same name in
-- another function must stay risky, so arithmetic on it can still call a
-- metamethod.

local passed = 0
local failed = 0

local function eq(actual, expected, name)
    if actual == expected then
        passed = passed + 1
        print("[OK]   " .. name)
    else
        failed = failed + 1
        print("[FAIL] " .. name .. " | expected " .. tostring(expected) .. ", got " .. tostring(actual))
    end
end

local function add_one(v)
    return v + 1
end

local function other_function()
    local sum = 0
    for v = 1, 3 do
        sum = sum + v
    end
    return sum
end

local function call_with_local(t)
    local v = t
    return add_one(v)
end

local function shadowed_parameter(N)
    local delta = 2.0 / N
    local count = 0
    for i = 0, N - 1 do
        count = count + 1
    end
    return delta, count
end

local function shadowed_local()
    local N = 4
    return N * 2
end

N = N or 1200
local delta, count = shadowed_parameter(10)
eq(delta, 0.2, "parameter shadows global in arithmetic")
eq(count, 10, "parameter shadows global in loop bound")
eq(shadowed_local(), 8, "local shadows global in arithmetic")

other_function()
local value = setmetatable({}, { __add = function(a, b) return 99 end })
eq(call_with_local(value), 99, "local shadowed by loop variable")

print("-----\nSUITE :\tNUMERIC_PARAM_LOOP_SHADOW\nPASS  :\t" .. passed .. "\nFAIL  :\t" .. failed .. "\n-----")
if failed > 0 then os.exit(1) end
