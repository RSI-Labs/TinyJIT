-- PLB nsieve algorithm implemented in Lua 5.4 / LuaJIT.
-- Run with: lua bench/nsieve.lua 10
--           luajit bench/nsieve.lua 10

local function nsieve(n)
  local flags = {}
  local count = 0
  for i = 2, n - 1 do
    if not flags[i] then
      count = count + 1
      for j = i + i, n - 1, i do
        flags[j] = true
      end
    end
  end
  print(string.format("Primes up to %8d %8d", n, count))
end

local n = tonumber(arg and arg[1]) or 4
for i = 0, 2 do
  nsieve(10000 * (1 << (n - i)))
end
