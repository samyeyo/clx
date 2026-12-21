-- Regression test: GC must not rewind the shared MultiValue overflow heap while live values exist.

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

local function many()
    return 10, 20, 30, 40, 50, 60, 70, 80
end

local t = setmetatable({}, {
    __newindex = function(self, key, value)
        rawset(self, key, value)
        if key == "a" then
            collectgarbage("collect")
            collectgarbage("collect")
            local function spam()
                return 101, 102, 103, 104, 105, 106, 107, 108, 109
            end
            local a, b, c, d, e, f, g, h, i = spam()
            assert(a == 101 and i == 109)
        end
    end,
})

t.a, t.b, t.c, t.d, t.e, t.f, t.g, t.h = many()

check("start of overflow return survives GC", t.a == 10 and t.b == 20 and t.c == 30 and t.d == 40)
check("overflow slots survive GC", t.e == 50 and t.f == 60 and t.g == 70 and t.h == 80)

print(string.format("pass=%d fail=%d", passed, failed))
if failed > 0 then
    os.exit(1)
end
