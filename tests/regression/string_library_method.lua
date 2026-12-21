-- The filtered startup must open the string library for a string method call.
-- This file avoids the string global and metatable helpers, so only field
-- access detection can open the library.
local s = tostring(42)
assert(s:upper() == "42")
