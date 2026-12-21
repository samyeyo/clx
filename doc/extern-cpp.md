# Inline C++ with `extern`

`extern [[ ... ]]` inserts a C++ block into the generated translation unit and
registers the functions it defines. It is a clx extension, not part of Lua 5.5.

```lua
extern [[
#include <cmath>

static clx::MultiValue cxx_hypot(clx::LState* L, const clx::LValue* args, size_t count)
{
    double x = clx::check_number(L, count > 0 ? args[0] : clx::LValue());
    double y = clx::check_number(L, count > 1 ? args[1] : clx::LValue());
    return clx::LValue(std::sqrt(x * x + y * y));
}
]]

print(cxx_hypot(3, 4)) -- 5.0
```

The argument is one string. A long-bracket string keeps the C++ text unchanged;
escape sequences need a normal Lua string.

## Automatic registration

clx scans the block for top-level function definitions. Every function that
follows the clx signature is registered by name:

```cpp
clx::MultiValue name(clx::LState* L, const clx::LValue* args, size_t count)
clx::LValue name(clx::LState* L, const clx::LValue* args, size_t count)
```

A function with any other return type stays an ordinary C++ helper and is not
registered.

A global `extern` statement registers each name in `_ENV` when the module opens,
so the script calls it like any global function. Add `local` before `extern` to
bind the functions as locals instead:

```lua
do
    local extern [[
static clx::MultiValue cxx_mul(clx::LState* L, const clx::LValue* args, size_t count)
{
    double a = clx::check_number(L, count > 0 ? args[0] : clx::LValue());
    double b = clx::check_number(L, count > 1 ? args[1] : clx::LValue());
    return clx::LValue(a * b);
}
]]

    print(cxx_mul(6, 7)) -- 42.0
end

print(cxx_mul) -- nil: the local binding ended with the block
```

`local extern` does not write to `_ENV`. The names are ordinary Lua locals: they
follow block scope, shadowing, and upvalue capture. A local `extern` can appear
in any block or function. A global `extern` must be at file scope.

## Replacing `extern`

`extern` is a builtin global function name, not a keyword. A script can replace
it like any other global. After the definition, later `extern` calls are normal
Lua calls:

```lua
extern = function(source)
    return "replacement: " .. source
end

print(extern [[ not C++ ]]) -- replacement:  not C++
```

`function extern(...)`, `_G.extern = ...`, and `_ENV.extern = ...` also replace
the builtin. A local `extern` shadows it in that scope. An extern block written
before the replacement still compiles as C++; calls after the replacement use
the new function.

## The scan

The scanner is line based. It watches brace depth, so it only accepts functions
at top level of the block. It reads the identifier before the first `(` and
accepts the definition when a `{` follows the closing `)` on the same line or on
the next non-empty line. `#include`, `#pragma`, comments, `using`, types, and
variables are left alone.

Keep each parameter list on one line so the scanner can see the closing `)`.

## Where the code goes

Every block is written at file scope, after `<clx.h>` and before the generated
module body. A block can contain `#include` directives, `#pragma` lines, types,
constants, and functions. It can use the clx C++ API directly. No include or link
option is added. C++ diagnostics use `#line` directives, so an error in the block
points at the matching Lua line.

`extern` is a statement. The parser removes it, so it has no runtime cost of its
own. The code is compiled once with the program.

## Limits

- Functions must be defined at file scope of the block, not in a namespace, a
  class, or a function body. Nested definitions are not registered.
- Do not put a clx-signature function in a template or define overloads. The
  scanner sees the name, and the generated code cannot choose the function.
- The scanner ignores declarations, `extern "C"` blocks, and lambdas.
- Preprocessor conditionals are not evaluated. A function inside `#if 0` is
  still registered and fails to compile.
- Two blocks cannot define the same C++ function name, even in different Lua
  scopes, because all blocks are emitted at file scope.
- The block belongs to the compiled program. Runtime-loaded chunks (`load`,
  `loadfile`, `dofile`, and `require` of a `.lua` file) do not see it.
- Each source file has its own blocks. A module compiled from another file does
  not share them.
- For a third-party library, pass its link flags to clx as usual. Headers the
  compiler can reach need no new option.

## Example

`examples/calendar/calendar.lua` is a complete program. It defines native
functions with the C++20 `<chrono>` calendar and calls them from Lua.
