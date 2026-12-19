local ok = 0
local function check(name, cond)
  if not cond then error("FAIL " .. name) end
  ok = ok + 1
end

local C = {}
C.__index = C
function C:get() return "a" end
local o = setmetatable({}, C)
check("repeat-1", o:get() == "a")
check("repeat-2", o:get() == "a")
function C:get() return "b" end
check("replace", o:get() == "b")

C.get = nil
check("remove", o.get == nil)

C.get = function() return "class" end
o.get = function() return "own" end
check("shadow", o:get() == "own")
o.get = nil
check("unshadow", o:get() == "class")

local D = { __index = { get = function() return "d" end } }
setmetatable(o, D)
check("swap", o:get() == "d")
setmetatable(o, C)
check("swap-back", o:get() == "class")

local E = { __index = function(_, k) return function() return k .. "!" end end }
setmetatable(o, E)
check("func-index-1", o:get() == "get!")
check("func-index-2", o:get() == "get!")

local A = { __index = { m = function() return 1 end } }
local B = { __index = { m = function() return 2 end } }
local a, b = setmetatable({}, A), setmetatable({}, B)
for _ = 1, 100 do
  check("poly-a", a:m() == 1)
  check("poly-b", b:m() == 2)
end

local P1 = { __index = { m = function() return 1 end } }
local P2 = { __index = { m = function() return 2 end } }
local P3 = { __index = { m = function() return 3 end } }
local p1, p2, p3 = setmetatable({}, P1), setmetatable({}, P2), setmetatable({}, P3)
local three_sum = 0
for _ = 1, 100 do
  three_sum = three_sum + p1:m() + p2:m() + p3:m()
end
check("three-class-site", three_sum == 600)
P2.__index.m = function() return 20 end
check("three-class-update", p1:m() == 1 and p2:m() == 20 and p3:m() == 3)
for i = 1, 200 do
  local C1, C2, C3 = {}, {}, {}
  C1.__index = C1; C2.__index = C2; C3.__index = C3
  C1.m = function() return i end
  C2.m = function() return i + 1 end
  C3.m = function() return i + 2 end
  local q1 = setmetatable({}, C1)
  local q2 = setmetatable({}, C2)
  local q3 = setmetatable({}, C3)
  check("three-class-recycle", q1:m() == i and q2:m() == i + 1 and q3:m() == i + 2)
end

for i = 1, 2000 do
  local M = { __index = { stale = function() return i end } }
  local r = setmetatable({}, M)
  check("recycle-metatable", r:stale() == i)
end
collectgarbage("collect")
collectgarbage("collect")
local Fresh = {}
local fresh = setmetatable({}, Fresh)
check("recycle-no-stale-index", fresh.stale == nil)

for i = 1, 2000 do
  local K = {}
  K.__index = K
  K.f = function() return i end
  local r = setmetatable({}, K)
  check("recycle-class", r:f() == i)
end
collectgarbage("collect")
collectgarbage("collect")
local K2 = {}
K2.__index = K2
K2.f = function() return 42 end
local r2 = setmetatable({}, K2)
check("recycle-class-fresh", r2:f() == 42)

print("OK", ok)
