-- Struct-array promotion: a file-scope local array of records built from one
-- constructor is compiled to a native C++ array of structs. The whole table
-- stays allocated, but element locals become direct struct pointers.
--
-- This test pins the semantics of the promoted path: element field reads and
-- writes, a second element local with the same name in one function, a
-- parameter alias across direct calls, multi-target field writes, and `#arr`.
-- Element indices are loop counters or literals, which the pass can prove
-- numeric.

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

local function new_body(x, y, z, mass)
    return { x = x, y = y, z = z, mass = mass }
end

local bodies = {
    new_body(1.0, 2.0, 3.0, 10.0),
    new_body(4.0, 5.0, 6.0, 20.0),
    new_body(-1.0, -2.0, -3.0, 30.0),
}

local function body_count(bs)
    return #bs
end

local function total_mass(bs)
    local sum = 0.0
    for i = 1, #bs do
        local b = bs[i]
        sum = sum + b.mass
    end
    return sum
end

local function read_first(bs)
    local b = bs[1]
    return b.x, b.y, b.z, b.mass
end

local function read_last(bs)
    local b = bs[3]
    return b.x, b.y, b.z, b.mass
end

local function push_all(bs, dx)
    for i = 1, #bs do
        local b = bs[i]
        b.x = b.x + dx
        b.y = b.y + dx + dx
    end
end

local function swap_all(bs)
    for i = 1, #bs do
        local b = bs[i]
        b.x, b.y = b.y, b.x
    end
end

local function sum_xy(bs)
    local sum = 0.0
    for i = 1, #bs do
        local b = bs[i]
        sum = sum + b.x
    end
    for i = 1, #bs do
        local b = bs[i]
        sum = sum + b.y
    end
    return sum
end

local function shift_x(bs, dx)
    for i = 1, #bs do
        local b = bs[i]
        b.x = b.x + dx
    end
end

-- Parameter alias: advance forwards the array to shift_x.
local function advance(bs, dx)
    shift_x(bs, dx)
end

check("array length", body_count(bodies), 3)
check("direct length", #bodies, 3)
check("initial mass sum", total_mass(bodies), 60.0)

push_all(bodies, 0.5)
local px, py = read_first(bodies)
check("field write x", px, 1.5)
check("field write y", py, 3.0)

swap_all(bodies)
local sx, sy = read_last(bodies)
check("multi-target write x", sx, -1.0)
check("multi-target write y", sy, -0.5)

advance(bodies, 2.0)
local x1, y1, z1, m1 = read_first(bodies)
check("alias call x", x1, 5.0)
check("alias call y", y1, 1.5)
check("untouched z", z1, 3.0)
check("untouched mass", m1, 10.0)

local x3, y3, z3 = read_last(bodies)
check("last element x", x3, 1.0)
check("last element y", y3, -0.5)
check("last element z", z3, -3.0)

check("sum of both loops", sum_xy(bodies), 19.5)
check("mass after writes", total_mass(bodies), 60.0)

print("-----")
print("SUITE : struct_array_promote")
print("PASS  : " .. passed)
print("FAIL  : " .. failed)
print("-----")
if failed > 0 then os.exit(1) end
