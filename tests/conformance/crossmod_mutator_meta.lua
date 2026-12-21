-- Cross-module metatable installer for the direct-write regression test.
local function setup()
    shared_t.x = nil
    setmetatable(shared_t, {
        __newindex = function(tbl, key, value)
            crossmod_intercepted = true
        end
    })
end
return { setup = setup }
