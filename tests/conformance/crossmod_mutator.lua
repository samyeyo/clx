-- Cross-module mutator for the escaped-record-field regression test.
local function mutate()
    shared_escape.x = "abc"
end
return { mutate = mutate }
