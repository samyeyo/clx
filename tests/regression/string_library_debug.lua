-- The filtered startup must open the string library when debug is referenced.
assert(type(debug.getmetatable(tostring(1))) == "table")
