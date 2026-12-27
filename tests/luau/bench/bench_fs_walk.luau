-- Filesystem read/write/walk benchmark
local fs = require("@lune/fs")

local root = "/tmp/lune_blood_bench_fs"
if fs.isDir(root) then
	fs.removeDir(root)
end
fs.writeDir(root)

local payload = string.rep("0123456789abcdef", 64)
for i = 1, 200 do
	fs.writeFile(root .. "/f_" .. tostring(i) .. ".txt", payload)
end

local total = 0
for _ = 1, 5 do
	local entries = fs.readDir(root)
	for _, name in entries do
		local p = root .. "/" .. name
		if fs.isFile(p) then
			total += #fs.readFile(p)
		end
	end
end

fs.removeDir(root)
assert(total == 200 * 5 * #payload)
