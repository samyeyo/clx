-- Arithmetic on a value passed as a function parameter must dispatch to the metamethod.
-- Regression: pass_numeric_params marked a parameter numeric because it appeared as an
-- arithmetic operand, so the body lowered it to a double at entry (clx::coerce_number) and
-- emitted clx::add_exact. A table argument then raised "attempt to perform arithmetic on a
-- table value" or produced a wrong result instead of calling __add / __sub / ...

local passed = 0
local failed = 0

local function assert_eq(actual, expected, name)
    if actual == expected then
        passed = passed + 1
        print("[OK]   ", name)
    else
        failed = failed + 1
        print("[FAIL] ", name, "| Expected:", expected, "Got:", actual)
    end
end

local function print_summary(domain)
    print("-----")
    print("SUITE :", domain)
    print("PASS  :", passed)
    print("FAIL  :", failed)
    print("-----")
end

print("----------------- arithmetic on parameters dispatches metamethods")

local mt = {
    __add = function(a, b) return "add" end,
    __sub = function(a, b) return "sub" end,
    __mul = function(a, b) return "mul" end,
    __div = function(a, b) return "div" end,
    __mod = function(a, b) return "mod" end,
    __idiv = function(a, b) return "idiv" end,
    __pow = function(a, b) return "pow" end,
}

local ax = setmetatable({ v = 2 }, mt)
local bx = setmetatable({ v = 3 }, mt)

-- 1. anonymous closure passed as an argument
local function call2(body, x, y) return body(x, y) end
assert_eq(call2(function(p, q) return p + q end, ax, bx), "add", "anonymous closure, +")
assert_eq(call2(function(p, q) return p * q end, ax, bx), "mul", "anonymous closure, *")

-- 2. named function used as a value
local function plus(p, q) return p + q end
assert_eq(call2(plus, ax, bx), "add", "named function as value, +")

-- 3. function assigned to a local, called directly with a table local
local direct = function(p, q) return p - q end
assert_eq(direct(ax, bx), "sub", "local function value, -")

-- 4. local function declared with the function statement
local function minus(p, q) return p - q end
assert_eq(minus(ax, bx), "sub", "local function statement, -")

-- 5. every arithmetic operator through a parameter
assert_eq(call2(function(p, q) return p / q end, ax, bx), "div", "operator /")
assert_eq(call2(function(p, q) return p % q end, ax, bx), "mod", "operator %")
assert_eq(call2(function(p, q) return p // q end, ax, bx), "idiv", "operator //")
assert_eq(call2(function(p, q) return p ^ q end, ax, bx), "pow", "operator ^")

-- 6. a table built by setmetatable passed to a named function
local function user_of_table(t) return t + t end
local made = setmetatable({}, mt)
assert_eq(user_of_table(made), "add", "setmetatable local, +")

-- 7. the metamethod result itself flows back out (not just the dispatch)
local mt_num = { __add = function(a, b) return 7 end }
local n1 = setmetatable({}, mt_num)
local n2 = setmetatable({}, mt_num)
local function sum(p, q) return p + q end
assert_eq(sum(n1, n2), 7, "metamethod return value")

-- 8. plain numbers still take the fast path and stay exact
local function addn(a, b) return a + b end
assert_eq(addn(2, 3), 5, "integer params")
assert_eq(addn(2.5, 0.25), 2.75, "float params")
assert_eq(addn(1, 2.5), 3.5, "mixed int and float params")
local function muln(a, b) return a * b end
assert_eq(muln(3, 4), 12, "integer multiply")
assert_eq(muln(2, 0.5), 1.0, "float multiply")

-- 9. numeric strings keep stock coercion
assert_eq(addn("2", "3"), 5, "numeric string coercion")

-- 10. a missing metamethod still raises the stock error text
local ok, err = pcall(function() return call2(function(p, q) return p + q end, {}, {}) end)
assert_eq(ok, false, "missing metamethod raises")
assert_eq(err:find("attempt to perform arithmetic on a table value") ~= nil, true, "stock error text")

-- 11. modulo by zero on integers still raises, now through the boxed path
local ok2 = pcall(function() return call2(function(p, q) return p % q end, 1, 0) end)
assert_eq(ok2, false, "integer modulo by zero raises")

-- 12. a table returned by another function, passed straight to the call
local function make_box() return setmetatable({}, mt) end
local function add2(p, q) return p + q end
assert_eq(add2(make_box(), make_box()), "add", "table from a function call")

-- 13. a table returned by another function, held in a local first
local made_box = make_box()
local function sub2(p, q) return p - q end
assert_eq(sub2(made_box, made_box), "sub", "table from a function call, stored")

-- 14. a branch that returns either a table or a number
local function maybe_box(flag)
    if flag then return setmetatable({}, mt) end
    return 1
end
local flagged = maybe_box(true)
local function inc(p) return p + 1 end
assert_eq(inc(flagged), "add", "table from a branch")

-- 15. a forwarding chain returns the table unchanged
local function ident(v) return v end
local function forward(v) return ident(v) end
local function mul2(p) return p * 2 end
assert_eq(mul2(forward(setmetatable({}, mt))), "mul", "table through a forwarding chain")

-- 16. a global factory returns the table
function global_box() return setmetatable({}, mt) end
local function sub3(p) return p - 1 end
assert_eq(sub3(global_box()), "sub", "table from a global function")

-- 17. a closure returns a table it captured
local function box_cell()
    local cell = setmetatable({}, mt)
    return function() return cell end
end
local get_cell = box_cell()
local function inc3(p) return p + 1 end
assert_eq(inc3(get_cell()), "add", "table from a closure")

-- 18. numbers that flow through calls still give the right result
assert_eq(add2(2, 3), 5, "numbers through a call")
assert_eq(add2(inc(1), 3), 5, "number result of another function")
assert_eq(mul2(forward(4)), 8, "numbers through a forwarding chain")

-- 19. an identity result stored in a local, then passed on
local id_box = ident(make_box())
local function inc4(p) return p + 1 end
assert_eq(inc4(id_box), "add", "identity result stored in a local")
local id_num = ident(41)
assert_eq(inc4(id_num), 42, "identity result, number")

-- 20. a numeric parameter named v in one function must not make another function's v numeric
local function twice_v(v) return v * 2 end
assert_eq(twice_v(3), 6, "numeric parameter named v")
local function plus_one_v(v) return v + 1 end
local vbox = ident(setmetatable({}, mt))
assert_eq(plus_one_v(vbox), "add", "same parameter name, table value")

print_summary("METAMETHOD_PARAMS")

if failed > 0 then
    error("metamethod_params: " .. failed .. " failed")
end
