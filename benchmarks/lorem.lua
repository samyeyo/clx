-- Lorem ipsum pattern matching benchmark.
-- Exercises Lua character classes, bracket classes, gmatch, gsub and find
-- over a 2 MB Lorem Ipsum text file.

local f, err = io.open("lorem.txt", "r")
if not f then error(err) end
local text = f:read("*a")
f:close()

local checksum = 0

local words, letters = 0, 0
for w in text:gmatch("%a+") do
    words = words + 1
    letters = letters + #w
end
checksum = checksum + words + letters

local lower_words, lower_letters = 0, 0
for w in text:gmatch("[a-z]+") do
    lower_words = lower_words + 1
    lower_letters = lower_letters + #w
end
checksum = checksum + lower_words + lower_letters

local tokens, token_chars = 0, 0
for tok in text:gmatch("[^%s]+") do
    tokens = tokens + 1
    token_chars = token_chars + #tok
end
checksum = checksum + tokens + token_chars

local caps = 0
for c in text:gmatch("[A-Z]") do
    caps = caps + 1
    checksum = checksum + string.byte(c)
end

local punct = 0
for c in text:gmatch("[^%w%s]") do
    punct = punct + 1
    checksum = checksum + string.byte(c)
end

local quoted = 0
for c in text:gmatch("[\"\\]") do
    quoted = quoted + 1
    checksum = checksum + string.byte(c)
end

local numbers, digits = 0, 0
for d in text:gmatch("%d+") do
    numbers = numbers + 1
    digits = digits + #d
end
checksum = checksum + numbers + digits

local lines, line_chars = 0, 0
for line in text:gmatch("[^\n]+") do
    lines = lines + 1
    line_chars = line_chars + #line
end
checksum = checksum + lines + line_chars

local normalized, nws = text:gsub("%s+", " ")
checksum = checksum + nws + #normalized

local stripped, ns = text:gsub("[^%a ]", "")
checksum = checksum + ns + #stripped

local lorem = 0
local init = 1
while true do
    local s, e = string.find(text, "lorem", init, true)
    if not s then break end
    lorem = lorem + 1
    init = e + 1
end
checksum = checksum + lorem

print(string.format(
    "words=%d lower=%d tokens=%d caps=%d punct=%d quoted=%d numbers=%d lines=%d lorem=%d checksum=%d",
    words, lower_words, tokens, caps, punct, quoted, numbers, lines, lorem, checksum))
