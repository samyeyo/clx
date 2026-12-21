-- Single-TU source-order check: a read before a root-level global write must not see the value.
local function peek()
    return ORDER_ONLY
end

local before = peek()
ORDER_ONLY = 42
local after = peek()
return { before = before, after = after }
