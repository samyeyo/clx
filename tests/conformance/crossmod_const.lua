-- Module globals written by another input file and source-order reads around a root write.
local function get_const()
    return CONST_X
end

local function get_order()
    return ORDER_X
end

local function peek_order()
    return ORDER_X
end

local before_order = peek_order()
ORDER_X = 7
CONST_X = 5
return {
    get_const = get_const,
    get_order = get_order,
    before_order = before_order,
    order_after = ORDER_X,
}
