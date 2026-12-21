-- Filtered startup skips the string library when a script has no string syntax.
-- Runtime-created strings must still have the shared string metatable.
-- Keep this file free of string literals and field names so the string
-- library is skipped at startup unless getmetatable forces it to open.
if type(getmetatable(tostring(1))) ~= type({}) then
    error()
end
if type(getmetatable(type(1))) ~= type({}) then
    error()
end
