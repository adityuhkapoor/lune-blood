-- Multi-module require + dynamic luau.compile/load benchmark (showcases BLAKE3 bytecode cache)
local luau = require("@lune/luau")

local chunks = {}
for i = 1, 40 do
	chunks[i] = string.format([[
local M = {}
function M.eval(x: number): number
	local acc = %d
	for k = 1, 50 do
		acc += (x * k) %% 97
	end
	return acc
end
return M
]], i)
end

local sum = 0
for i = 1, #chunks do
	local bc = luau.compile(chunks[i])
	local mod = luau.load(bc, { debugName = "chunk_" .. tostring(i) })()
	sum += mod.eval(i)
end
assert(sum > 0)
