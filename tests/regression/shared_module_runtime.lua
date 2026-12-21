-- Builds a module with --shared and loads it with require at run time.
local dirsep = package.config:sub(1, 1)
if dirsep == "\\" then
    print("shared module runtime: skipped on Windows")
    return
end

local clx = os.getenv("CLX") or "../build/clx"
local tmp = os.getenv("TMPDIR") or "/tmp"
local base = tmp .. "/clx_shared_test_" .. tostring(os.time())
os.execute("rm -rf " .. base .. " && mkdir -p " .. base)

local function write(path, text)
    local f = assert(io.open(path, "w"))
    f:write(text)
    f:close()
end

local function ran(r)
    return r == true or r == 0
end

write(base .. "/mathx.lua", "local M = {}\nfunction M.answer(x) return x * 2 end\nreturn M\n")
write(base .. "/main.lua", "local m = require(\"mathx\")\nprint(m.answer(21))\n")

local built_module = ran(os.execute(clx .. " " .. base .. "/mathx.lua --shared -o " .. base .. "/mathx.so"))
local built_main = built_module
    and ran(os.execute(clx .. " " .. base .. "/main.lua -o " .. base .. "/main"))
local run_ok = built_main and ran(os.execute("cd " .. base .. " && ./main > out.txt 2>&1"))

local out = ""
local f = io.open(base .. "/out.txt", "r")
if f then
    out = f:read("a") or ""
    f:close()
end
os.execute("rm -rf " .. base)

if run_ok and out:match("^42%s*\n?$") then
    print("shared module runtime: ok")
else
    print("[FAIL] shared module runtime: module=" .. tostring(built_module)
        .. " main=" .. tostring(built_main) .. " run=" .. tostring(run_ok) .. " out=" .. out)
end
