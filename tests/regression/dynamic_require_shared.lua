-- Builds a --dynamic host that requires a --shared module directly, inside a loaded chunk, and with package.loadlib.
local dirsep = package.config:sub(1, 1)
if dirsep == "\\" then
    print("dynamic require shared: skipped on Windows")
    return
end

local clx = os.getenv("CLX") or "../build/clx"
local tmp = os.getenv("TMPDIR") or "/tmp"
local base = tmp .. "/clx_dyn_shared_test_" .. tostring(os.time())
local build_log = base .. "/build.log"
os.execute("rm -rf " .. base .. " && mkdir -p " .. base .. "/src")

local function write(path, text)
    local f = assert(io.open(path, "w"))
    f:write(text)
    f:close()
end

local function ran(r)
    return r == true or r == 0
end

local function read(path)
    local f = io.open(path, "r")
    if not f then
        return ""
    end
    local text = f:read("a") or ""
    f:close()
    return text
end

write(base .. "/src/dynmod.lua", "local M = {}\nfunction M.answer() return 42 end\nreturn M\n")
write(base .. "/main.lua", [[
package.cpath = "./?.so"
assert(require("dynmod").answer() == 42)
package.loaded.dynmod = nil
local chunk, err = load('return require("dynmod").answer()', "dyn-chunk", "t")
assert(chunk, err)
local loader = assert(package.loadlib("./dynmod.so", "luaopen_dynmod"))
assert(loader().answer() == 42)
print(chunk())
]])

local built_module = ran(os.execute(clx .. " " .. base .. "/src/dynmod.lua --shared -o " .. base .. "/dynmod.so > "
    .. build_log .. " 2>&1"))
local built_host = built_module
    and ran(os.execute(clx .. " " .. base .. "/main.lua --dynamic -o " .. base .. "/main >> " .. build_log .. " 2>&1"))
local run_ok = built_host and ran(os.execute("cd " .. base .. " && ./main > out.txt 2>&1"))

local out = read(base .. "/out.txt")
local log = read(build_log)
local result = "module=" .. tostring(built_module) .. " host=" .. tostring(built_host)
    .. " run=" .. tostring(run_ok) .. " out=" .. out
os.execute("rm -rf " .. base)

if run_ok and out:match("^42%s*\n?$") then
    print("dynamic require shared: ok")
else
    print("[FAIL] dynamic require shared: " .. result .. " build=" .. log)
end
