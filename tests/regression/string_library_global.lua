-- The filtered startup must open the string library when the string global is used.
local m = string
assert(m.upper("abc") == "ABC")
