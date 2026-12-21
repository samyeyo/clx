-- Regression: a numeric for-loop variable proves an argument numeric only
-- inside its own block scope. An outer local with the same name in the same
-- function must stay risky when the loop does not overlap the call.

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

local function call_after_loop(t)
    local v = t
    do
        local sum = 0
        for v = 1, 3 do
            sum = sum + v
        end
    end
    return add_one(v)
end

local value = setmetatable({}, { __add = function(a, b) return 99 end })
eq(call_after_loop(value), 99, "outer local after non-overlapping loop")

print("-----\nSUITE :\tNUMERIC_PARAM_BLOCK_SCOPE\nPASS  :\t" .. passed .. "\nFAIL  :\t" .. failed .. "\n-----")
if failed > 0 then os.exit(1) end
