--  regression: `_G.extern = ...` replaces the builtin before any extern block
local seen = nil
_G.extern = function(source)
    seen = source
end

extern [[not C++]]

if seen ~= "not C++" then
    print("[FAIL] _G.extern assignment replaces the builtin")
    os.exit(1)
end

print("[OK]   _G.extern assignment replaces the builtin")
