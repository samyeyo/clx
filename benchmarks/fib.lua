local function fib(n)
    if n < 2 then 
        return n 
    end
    return fib(n - 1) + fib(n - 2)
end

print("Calculating Fibonacci(36)...")
local res = fib(36)
print("Result: " .. tostring(res))