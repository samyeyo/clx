-- Regression test: a recycled coroutine must resize its stack when a later coroutine asks for a larger one.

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

local small = coroutine.create(function()
    return 1
end)
local ok_small = coroutine.resume(small)
small = nil
check("small coroutine completes", ok_small == true)
collectgarbage("collect")
collectgarbage("collect")

local function recurse(n)
    if n <= 0 then
        return 0
    end
    local a, b, c, d, e, f, g, h = n, n + 1, n + 2, n + 3, n + 4, n + 5, n + 6, n + 7
    local r = recurse(n - 1)
    if a + b + c + d + e + f + g + h == 8 * n + 28 then
        return r + 1
    end
    return r
end

local big = coroutine.create(function()
    return recurse(6000)
end, 8 * 1024 * 1024)

local ok, result = coroutine.resume(big)
check("large stack coroutine resumes", ok == true)
check("deep recursion uses the new stack", result == 6000)

print(string.format("pass=%d fail=%d", passed, failed))
if failed > 0 then
    os.exit(1)
end
