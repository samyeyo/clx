-- Cross-module and global-sharing regression tests.
local passed = 0
local failed = 0

local function check(name, actual, expected)
    if actual == expected then
        passed = passed + 1
        print("[OK]   " .. name)
    else
        failed = failed + 1
        print("[FAIL] " .. name .. " | expected " .. tostring(expected) .. ", got " .. tostring(actual))
    end
end

local escaped = require("crossmod_escape")
check("escaped field read sees cross-module string mutation", escaped.value, "abc")

local meta = require("crossmod_owner")
check("foreign metatable intercepts owner field write", meta.raw, nil)
check("foreign metatable __newindex ran", crossmod_intercepted, true)

local const = require("crossmod_const")
CONST_X = 99
ORDER_X = 123
check("cross-module write overrides module global constant", const.get_const(), 99)
check("source-order read before root assignment is nil", const.before_order, nil)
check("source-order read after root assignment sees value", const.order_after, 7)
check("cross-module write overrides module order global", const.get_order(), 123)

local ord = require("crossmod_order")
check("single-TU pre-assignment read stays nil", ord.before, nil)
check("single-TU post-assignment read sees value", ord.after, 42)

print("-----\nSUITE : crossmod\nPASS  : " .. passed .. "\nFAIL  : " .. failed .. "\n-----")
if failed > 0 then os.exit(1) end
