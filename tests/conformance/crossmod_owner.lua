-- Exported table with a numeric field: a foreign metatable must still intercept writes.
local t = { x = 1 }
shared_t = t
require("crossmod_mutator_meta").setup()
t.x = 5
return { raw = rawget(t, "x") }
