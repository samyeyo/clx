-- Regression test: io must reject foreign userdata and line iterators must keep their file alive.

local passed, failed = 0, 0
local function check(name, cond)
    if cond then
        passed = passed + 1
        print("[OK]   " .. name)
    else
        failed = failed + 1
        print("[FAIL] " .. name)
    end
end

local _, foreign = utf8.codes("abc")
check("foreign userdata is not a file", io.type(foreign) == nil)

local ok_close, close_err = pcall(io.close, foreign)
check("io.close rejects foreign userdata", ok_close == false and tostring(close_err):find("FILE* expected", 1, true) ~= nil)

local ok_input, input_err = pcall(io.input, foreign)
check("io.input rejects foreign userdata", ok_input == false and tostring(input_err):find("FILE* expected", 1, true) ~= nil)

local ok_read, read_err = pcall(getmetatable(io.stdout).read, foreign)
check("file method rejects foreign receiver", ok_read == false and tostring(read_err):find("FILE* expected", 1, true) ~= nil)

local path = os.tmpname()
do
    local f = assert(io.open(path, "w"))
    f:write("alpha\nbeta\n")
    f:close()
end

local it = io.lines(path)
collectgarbage("collect")
collectgarbage("collect")
local first = it()
collectgarbage("collect")
collectgarbage("collect")
local second = it()
check("io.lines remains readable after GC", first == "alpha" and second == "beta")
local eof = it()
check("io.lines ends at EOF", eof == nil)
local ok_after, after_err = pcall(it)
check("io.lines reports a closed file after EOF", ok_after == false and tostring(after_err):find("file is already closed", 1, true) ~= nil)

local fh = assert(io.open(path, "r"))
local fit = fh:lines()
fh = nil
collectgarbage("collect")
collectgarbage("collect")
check("file:lines remains readable after GC", fit() == "alpha")
os.remove(path)

print(string.format("pass=%d fail=%d", passed, failed))
if failed > 0 then
    os.exit(1)
end
