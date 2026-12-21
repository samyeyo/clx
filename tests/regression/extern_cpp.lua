--  regression: extern blocks scan their C++ functions and bind them automatically
extern [==[
#include <cmath>

//------------------ a commented-out signature must not be registered
/*
static clx::MultiValue cxx_ghost(clx::LState* L, const clx::LValue* args, size_t count)
{
    return clx::LValue();
}
*/

//------------------ cxx_square: ordinary helper, not registered because it has no clx return type
static double cxx_square(double x)
{
    return x * x;
}

//------------------ cxx_hypot: C++ implementation registered into _ENV by the extern scanner
static clx::MultiValue cxx_hypot(clx::LState* L, const clx::LValue* args, size_t count)
{
    double x = clx::check_number(L, count > 0 ? args[0] : clx::LValue());
    double y = clx::check_number(L, count > 1 ? args[1] : clx::LValue());
    return clx::LValue(std::sqrt(cxx_square(x) + cxx_square(y)));
}
]==]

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

print("----------------- extern blocks")

assert_eq(cxx_hypot(3, 4), 5, "global extern registers a top-level function")
assert_eq(math.type(cxx_hypot(6, 8)), "float", "C++ double return keeps the float subtype")
assert_eq(_G.cxx_hypot, cxx_hypot, "global extern writes into _ENV")
assert_eq(cxx_square, nil, "an ordinary C++ helper is not registered")

do
    local extern [==[
//------------------ cxx_mul: local extern binds this function as a Lua local
static clx::MultiValue cxx_mul(clx::LState* L, const clx::LValue* args, size_t count)
{
    double a = clx::check_number(L, count > 0 ? args[0] : clx::LValue());
    double b = clx::check_number(L, count > 1 ? args[1] : clx::LValue());
    return clx::LValue(a * b);
}
]==]

    assert_eq(cxx_mul(6, 7), 42, "local extern binds the function as a local")
    assert_eq(_G.cxx_mul, nil, "local extern does not write into _ENV")

    local function times(a, b)
        return cxx_mul(a, b)
    end

    assert_eq(times(3, 5), 15, "local extern is captured as an upvalue")
end

assert_eq(cxx_mul, nil, "local extern ends with its scope")

do
    local extern = function(code)
        return "local:" .. code
    end
    assert_eq(extern [[c]], "local:c", "local extern shadows the builtin")
end

extern = function(code)
    return "assign:" .. code
end

assert_eq(extern [[a]], "assign:a", "assignment overwrites the builtin")

function extern(code)
    return "fn:" .. code
end

assert_eq(extern [[b]], "fn:b", "function extern overwrites the builtin")

_G.extern = function(code)
    return "G:" .. code
end

assert_eq(extern [[c]], "G:c", "_G.extern assignment overwrites the builtin")

print("-----")
print("SUITE : extern blocks")
print("PASS  :", passed)
print("FAIL  :", failed)
print("-----")

if failed > 0 then
    os.exit(1)
end
