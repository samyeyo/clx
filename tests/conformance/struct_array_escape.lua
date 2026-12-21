-- Escaping-local fallback for struct-array promotion.
-- This file-scope local array has the promotion shape, but it is exported
-- through the global `exported_bodies`. The pass must reject promotion: a
-- native struct would not see writes made through the alias, so the element
-- reads below would go stale.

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

local function new_body(x, y, mass)
    return { x = x, y = y, mass = mass }
end

local bodies = {
    new_body(1.0, 2.0, 10.0),
    new_body(4.0, 5.0, 20.0),
}

exported_bodies = bodies

-- Writes through the global alias touch the real table only.
exported_bodies[1].x = 99.0
exported_bodies[2].mass = 25.0

local function read_body(bs, i)
    local b = bs[i]
    return b.x, b.y, b.mass
end

local function total_mass(bs)
    local sum = 0.0
    for i = 1, #bs do
        local b = bs[i]
        sum = sum + b.mass
    end
    return sum
end

local x1, y1, m1 = read_body(bodies, 1)
check("aliased write is visible", x1, 99.0)
check("untouched field", y1, 2.0)
check("untouched mass", m1, 10.0)

local x2, _, m2 = read_body(bodies, 2)
check("other aliased write is visible", m2, 25.0)
check("other element field", x2, 4.0)
check("total mass", total_mass(bodies), 35.0)
check("alias is the same table", exported_bodies == bodies, true)

print("-----")
print("SUITE : struct_array_escape")
print("PASS  : " .. passed)
print("FAIL  : " .. failed)
print("-----")
if failed > 0 then os.exit(1) end
