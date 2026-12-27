-- Standalone KMP port for Lua 5.4 and LuaJIT 2.1.
local job = math.max(0, tonumber(arg and arg[1]) or 0)
local repeats = math.max(0, tonumber(arg and arg[2]) or 8)
local n = math.max(0, tonumber(arg and arg[3]) or 262144)

local m = 16 + (job % 33)
local pat = {}
local pstate = 1 + ((job * 104729 + 12345) % 1000002)
for j = 1, m do
  pstate = (pstate * 37 + 17) % 1000003
  pat[j] = 97 + (pstate % 4)
end

local text = {}
local state = 1 + ((job * 7919 + 777) % 1000002)
local i = 0
while i < n do
  local f = 0
  while f < 97 and i < n do
    state = (state * 37 + 17) % 1000003
    i = i + 1
    text[i] = 97 + (state % 4)
    f = f + 1
  end
  local j = 0
  while j < m and i < n do
    j = j + 1
    i = i + 1
    text[i] = pat[j]
  end
end

local text_chunks = {}
local unpack_fn = table.unpack or unpack
local chunk = 2048
local base = 1
while base <= n do
  local stop = base + chunk - 1
  if stop > n then
    stop = n
  end
  text_chunks[#text_chunks + 1] = string.char(unpack_fn(text, base, stop))
  base = stop + 1
end
local text_s = table.concat(text_chunks)
text = nil

local pi = {}
for idx = 1, m do
  pi[idx] = 0
end
local j = 0
for idx = 2, m do
  local c = pat[idx]
  while j > 0 and c ~= pat[j + 1] do
    j = pi[j]
  end
  if c == pat[j + 1] then
    j = j + 1
  end
  pi[idx] = j
end

local sbyte = string.byte

local function count_kmp(s, p, prefix, plen)
  local slen = #s
  if plen == 0 or plen > slen then
    return 0
  end
  local k = 0
  local hits = 0
  for x = 1, slen do
    local c = sbyte(s, x)
    while k > 0 and c ~= p[k + 1] do
      k = prefix[k]
    end
    if c == p[k + 1] then
      k = k + 1
    end
    if k == plen then
      hits = hits + 1
      k = prefix[k]
    end
  end
  return hits
end

local function search_kmp(s, p, prefix, plen)
  local slen = #s
  if plen == 0 or plen > slen then
    return -1
  end
  local k = 0
  for x = 1, slen do
    local c = sbyte(s, x)
    while k > 0 and c ~= p[k + 1] do
      k = prefix[k]
    end
    if c == p[k + 1] then
      k = k + 1
    end
    if k == plen then
      return x - plen
    end
  end
  return -1
end

local hits = 0
for _ = 1, repeats do
  hits = hits + count_kmp(text_s, pat, pi, m)
end
local first = search_kmp(text_s, pat, pi, m)
print(job .. " " .. hits .. " " .. first)
