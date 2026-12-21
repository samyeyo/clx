-- Checks that require and package.loadlib reject a stock Lua C module.
local dirsep = package.config:sub(1, 1)
if dirsep == "\\" then
    print("stock module rejected: skipped on Windows")
    return
end

local cc = os.getenv("CC") or "cc"
local tmp = os.getenv("TMPDIR") or "/tmp"
local base = tmp .. "/clx_stock_module_test_" .. tostring(os.time())
os.execute("rm -rf " .. base .. " && mkdir -p " .. base)

local function write(path, text)
    local f = assert(io.open(path, "w"))
    f:write(text)
    f:close()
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

write(base .. "/stock.c", [[
typedef struct lua_State lua_State;
int luaopen_stock(lua_State *L) { (void)L; return 0; }
]])

local build = os.execute(cc .. " -shared -fPIC " .. base .. "/stock.c -o " .. base .. "/stock.so > "
    .. base .. "/build.log 2>&1")
local built = build == true or build == 0
local fail
if built then
    package.cpath = base .. "/?.so"

    local ok, err = pcall(require, "stock")
    if ok or not tostring(err):find("is not a valid clx shared library", 1, true) then
        fail = "require: ok=" .. tostring(ok) .. " err=" .. tostring(err)
    end

    local loader, load_err, where = package.loadlib(base .. "/stock.so", "luaopen_stock")
    if loader ~= nil or where ~= "init"
        or not tostring(load_err):find("is not a valid clx shared library", 1, true) then
        fail = fail or "loadlib: loader=" .. tostring(loader) .. " err=" .. tostring(load_err)
            .. " where=" .. tostring(where)
    end
else
    fail = "build failed"
end

local log = fail and read(base .. "/build.log") or ""
os.execute("rm -rf " .. base)

if fail then
    print("[FAIL] stock module rejected: " .. fail .. " build=" .. log)
else
    print("stock module rejected: ok")
end
