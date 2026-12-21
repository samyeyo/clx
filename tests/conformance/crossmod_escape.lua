-- Escaped record table: a global alias lets another module replace the field with a string.
local v = { x = 1 }
shared_escape = v
require("crossmod_mutator").mutate()
return { value = v.x }
