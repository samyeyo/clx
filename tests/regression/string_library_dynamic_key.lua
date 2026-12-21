-- The filtered startup must open the string library for a computed field key.
-- The recursive helper keeps the key a runtime value, so only dynamic-key
-- detection can open the library.
local function field(obj, key, depth)
    if depth > 0 then
        return field(obj, key, depth - 1)
    end
    return obj[key]
end
local s = tostring(42)
local upper = field(s, "upper", 1)
assert(upper(s) == "42")
