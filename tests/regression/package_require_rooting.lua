-- Regression test: require must keep package.loaded and package.searchers alive across Lua calls.

local passed, failed = 0, 0
local function check(name, cond)
    if cond then
        passed = passed + 1
        print("[OK]   " .. name)
    else
        failed = failed + 1
        print("[FAIL] " .. name)
    end
end

local original_searchers = package.searchers
local calls = 0
package.searchers = {
    function(name)
        calls = calls + 1
        package.searchers = {}
        collectgarbage("collect")
        collectgarbage("collect")
        for i = 1, 1000 do
            local t = { i, i + 1, i + 2 }
        end
        return nil
    end,
    function(name)
        calls = calls + 1
        return function()
            return 12345
        end
    end,
}

local mod = require("__clx_require_searcher_swap__")
check("require keeps iterating rooted searchers", calls == 2)
check("loader from swapped searchers table runs", mod == 12345)
package.searchers = original_searchers

package.preload["__clx_require_loaded_swap__"] = function()
    package.loaded = {}
    collectgarbage("collect")
    collectgarbage("collect")
    for i = 1, 1000 do
        local t = { i, i + 1 }
    end
    return 99
end

local loaded_mod = require("__clx_require_loaded_swap__")
check("require keeps its loaded table alive across collection", loaded_mod == 99)

print(string.format("pass=%d fail=%d", passed, failed))
if failed > 0 then
    os.exit(1)
end
