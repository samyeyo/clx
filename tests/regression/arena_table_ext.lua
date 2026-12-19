-- Regression test: arena-allocated tables initialize every LTableExt field before use.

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

local function arena_probe(k)
    local t = {
        alpha = 1,
        beta = 2,
        gamma = 3,
        delta = 4,
        x = 10,
        y = 20,
        z = 30,
        [k] = 40,
    }
    return t.alpha + t.beta + t.gamma + t.delta + t.x + t.y + t.z + t[k]
end

local total = 0
local all_ok = true
for i = 1, 200 do
    local sum = arena_probe("dynamic_" .. i)
    if sum ~= 110 then
        all_ok = false
    end
    total = total + sum
end

check("arena table hash fields work", all_ok)
check("arena table results are stable", total == 22000)

print(string.format("pass=%d fail=%d", passed, failed))
if failed > 0 then
    os.exit(1)
end
