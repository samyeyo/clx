-- Regression test: the short-string intern cache must not keep stale pointers
-- across a full GC sweep. Exercise inline strings, pooled strings up to 32
-- bytes, cache collisions, and table lookups after several collections.

local pass, fail = 0, 0
local function check(ok, name)
    if ok then
        pass = pass + 1
    else
        fail = fail + 1
        print("[FAIL] " .. name)
    end
end

local base = string.rep("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz+-", 2)
local base_len = #base

local function slice(len, variant)
    local span = base_len - len + 1
    local start = 1 + ((len * 5 + variant * 11) % span)
    return string.sub(base, start, start + len - 1)
end

local live = { seed = 0 }
for len = 7, 32 do
    for v = 0, 11 do
        local s = slice(len, v)
        if v % 3 == 0 then
            live[s] = len
        end
    end
end

local small = { seed = 0 }
for len = 0, 6 do
    for v = 0, 3 do
        small[slice(len, v)] = len
    end
end

local before = collectgarbage("stats").strings
collectgarbage("collect")
local after = collectgarbage("stats").strings
check(type(before) == "number" and type(after) == "number", "stats expose string counts")
check(after < before, "full GC reclaims unreferenced short strings")

for len = 7, 32 do
    for v = 0, 11 do
        if v % 3 == 0 then
            local s = slice(len, v)
            check(live[s] == len, string.format("live length-%d string survives GC (variant %d)", len, v))
        end
    end
end
for len = 0,6 do
    for v = 0,3 do
        local s = slice(len, v)
        check(small[s] == len, string.format("inline length-%d string survives GC (variant %d)", len, v))
    end
end

for round = 1, 4 do
    -- Churn the direct-mapped cache with short strings that become unreachable.
    for j = 1, 600 do
        local len = 7 + (j % 26)
        local span = base_len - len + 1
        local start = 1 + ((j * 17 + round * 23) % span)
        local tmp = string.sub(base, start, start + len - 1)
        if #tmp ~= len then
            check(false, "temporary substring length in round " .. round)
        end
    end

    collectgarbage("collect")

    for len = 7, 32 do
        for v = 0, 11 do
            if v % 3 == 0 then
                local s = slice(len, v)
                check(live[s] == len, string.format("post-GC lookup length %d (round %d)", len, round))
                check(s == slice(len, v), string.format("post-GC equality length %d (round %d)", len, round))
            end
        end
    end
    for len = 0,6 do
        for v = 0,3 do
            local s = slice(len, v)
            check(small[s] == len, string.format("post-GC inline lookup length %d (round %d)", len, round))
        end
    end
end

print(string.format("pass=%d fail=%d", pass, fail))
if fail > 0 then
    error("REGRESSION: short-string cache GC test failed")
end
