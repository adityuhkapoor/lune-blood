-- Comprehensive end-to-end integration test suite for lune-blood.
local fs = require("@lune/fs")
local process = require("@lune/process")
local serde = require("@lune/serde")
local datetime = require("@lune/datetime")
local task = require("@lune/task")
local luau = require("@lune/luau")
local stdio = require("@lune/stdio")
local regex = require("@lune/regex")
local net = require("@lune/net")
local roblox = require("@lune/roblox")

local passed = 0
local failed = 0

local function check(cond: boolean, name: string)
	if cond then
		passed += 1
	else
		failed += 1
		stdio.ewrite("FAIL: " .. name .. "\n")
	end
end

-- 1. require() resolution (relative, init.luau, .luaurc @alias)
local helperRel = require("./modules/helper")
local helperAlias = require("@mods/helper")
local nestedInit = require("./modules/nested")
check(helperRel.add(2, 3) == 5, "require relative")
check(helperAlias == helperRel, "require module cache identity across alias")
check(nestedInit.sum == 42 and nestedInit.kind == "nested-init", "require init.luau")

-- 2. @lune/fs
local tmpDir = "/tmp/lune_blood_integ_test_" .. tostring(math.floor(tick() * 1000))
fs.writeDir(tmpDir .. "/sub")
check(fs.isDir(tmpDir) and fs.isDir(tmpDir .. "/sub"), "fs.writeDir + isDir")
local filePath = tmpDir .. "/hello.txt"
fs.writeFile(filePath, "hello lune-blood\n")
check(fs.isFile(filePath), "fs.writeFile + isFile")
check(fs.readFile(filePath) == "hello lune-blood\n", "fs.readFile")
local entries = fs.readDir(tmpDir)
check(#entries == 2, "fs.readDir count")
fs.copy(filePath, tmpDir .. "/copy.txt")
check(fs.readFile(tmpDir .. "/copy.txt") == "hello lune-blood\n", "fs.copy")
fs.move(tmpDir .. "/copy.txt", tmpDir .. "/moved.txt")
check(fs.isFile(tmpDir .. "/moved.txt") and not fs.isFile(tmpDir .. "/copy.txt"), "fs.move")
local meta = fs.metadata(filePath)
check(meta.exists == true and meta.kind == "file" and meta.len == 17, "fs.metadata")
check(typeof(meta.modifiedAt) == "DateTime" and meta.modifiedAt.unixTimestamp > 1700000000, "fs.metadata modifiedAt DateTime")
check(meta.modifiedAt.unixTimestampMillis >= meta.modifiedAt.unixTimestamp * 1000, "fs.metadata modifiedAt millis")
check(typeof(meta.createdAt) == "DateTime" and typeof(meta.accessedAt) == "DateTime", "fs.metadata createdAt/accessedAt DateTime")
check(string.find(meta.modifiedAt:toIsoDate(), "T", 1, true) ~= nil, "fs.metadata modifiedAt toIsoDate")
fs.removeFile(filePath)
check(not fs.isFile(filePath), "fs.removeFile")
fs.removeDir(tmpDir)
check(not fs.isDir(tmpDir), "fs.removeDir")

-- 3. @lune/process
check(type(process.os) == "string" and #process.os > 0, "process.os")
check(type(process.arch) == "string" and #process.arch > 0, "process.arch")
check(process.endianness == "little" or process.endianness == "big", "process.endianness")
check(type(process.cwd) == "string" and #process.cwd > 0, "process.cwd")
check(type(process.env) == "table", "process.env")
local execRes = process.exec("echo", { "hello-exec" })
check(execRes.ok == true and execRes.code == 0 and string.find(execRes.stdout, "hello-exec", 1, true) ~= nil, "process.exec")

-- 4. @lune/serde
local obj = { name = "lune-blood", count = 7, tags = { "fast", "jit" }, ok = true }
local j = serde.encode("json", obj)
local jDec = serde.decode("json", j)
check(jDec.name == "lune-blood" and jDec.count == 7 and jDec.tags[2] == "jit" and jDec.ok == true, "serde json roundtrip")
local jPretty = serde.encode("json", obj, true)
check(string.find(jPretty, "\n") ~= nil, "serde json pretty")

-- A compact encoding must be stable across table histories and sort each
-- nested object. Escaping a key cannot change which value is looked up.
local expected = [[{"a":{"b":3,"z":4},"arr":[3,1,2],"e\u0000x":1,"zero":0}]]
local nested = { zero = 0, ["e\0x"] = 1, arr = { 3, 1, 2 }, a = { z = 4, b = 3 } }
check(serde.encode("json", nested) == expected, "serde JSON keys sorted before escaping")
local reordered = {}
for i = 1, 32 do reordered["discard" .. i] = i end
for i = 1, 32 do reordered["discard" .. i] = nil end
reordered.a, reordered.arr, reordered["e\0x"], reordered.zero = { b = 3, z = 4 }, { 3, 1, 2 }, 1, 0
check(serde.encode("json", reordered) == expected, "serde JSON independent of insertion history")
check(serde.encode("json", { z = "end", a = { 8, 1, 7 } }, true) == serde.encode("json", { a = { 8, 1, 7 }, z = "end" }, true), "serde pretty JSON stable")
check(serde.encode("json", { { b = 1, a = 2 }, { b = 3, a = 4 } }) == '[{"a":2,"b":1},{"a":4,"b":3}]', "serde array order unchanged")

local tomlStr = serde.encode("toml", { app = "demo", version = 2 })
local tomlDec = serde.decode("toml", tomlStr)
check(tomlDec.app == "demo" and tomlDec.version == 2, "serde toml roundtrip")

local yamlDec = serde.decode("yaml", "title: runtime\ncount: 99\nactive: true\n")
check(yamlDec.title == "runtime" and yamlDec.count == 99 and yamlDec.active == true, "serde yaml decode")

local sample = string.rep("benchmark compression text 0123456789 ", 20)
for _, fmt in { "gzip", "zlib", "zstd" } do
	local comp = serde.compress(fmt, sample)
	local decomp = serde.decompress(fmt, comp)
	check(decomp == sample and #comp < #sample, "serde compress/decompress " .. fmt)
end

check(serde.hash("sha256", "hello") == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824", "serde.hash sha256")
check(serde.hash("md5", "hello") == "5d41402abc4b2a76b9719d911017c592", "serde.hash md5")
check(#serde.hash("blake3", "hello") == 64, "serde.hash blake3")
check(#serde.hmac("sha256", "hello", "key") == 64, "serde.hmac sha256")

-- 5. @lune/datetime
local now = datetime.now()
check(now.unixTimestamp > 1700000000, "datetime.now")
local dt = datetime.fromIsoDate("2026-06-15T08:30:00Z")
check(string.sub(dt:toIsoDate(), 1, 19) == "2026-06-15T08:30:00", "datetime iso roundtrip")
local parts = dt:toUniversalTime()
check(parts.year == 2026 and parts.month == 6 and parts.day == 15 and parts.hour == 8 and parts.minute == 30, "datetime.toUniversalTime")
local dt2 = datetime.fromUniversalTime({ year = 2026, month = 6, day = 15, hour = 8, minute = 30, second = 0 })
check(dt == dt2, "datetime.fromUniversalTime + equality")
check(dt:formatUniversalTime("%Y/%m/%d") == "2026/06/15", "datetime.formatUniversalTime")

-- 6. @lune/luau
local bc = luau.compile("local x = ...; return x * 3 + 1")
local fn = luau.load(bc, { debugName = "dyn_test" })
check(fn(10) == 31, "luau.compile + luau.load")
local envFn = luau.load("return customVal + 5", { environment = { customVal = 37 }, injectGlobals = true })
check(envFn() == 42, "luau.load custom environment")

-- 7. @lune/stdio
check(stdio.format("a", 1, true) == "a 1 true", "stdio.format")
check(#stdio.color("green") > 0 and #stdio.style("bold") > 0, "stdio color/style")

-- 8. @lune/regex
local rx = regex.new("([a-z]+)-([0-9]+)")
check(rx:isMatch("item-42") and not rx:isMatch("ITEM"), "regex:isMatch")
local m = rx:find("prefix item-42 suffix")
check(m ~= nil and m.text == "item-42", "regex:find")
local caps = rx:captures("item-42")
check(caps ~= nil and caps:get(1).text == "item" and caps:get(2).text == "42", "regex:captures")
check(rx:replaceAll("a-1 b-2", "X") == "X X", "regex:replaceAll")

-- 9. @lune/net
local encUrl = net.urlEncode("hello world/test")
check(net.urlDecode(encUrl) == "hello world/test", "net urlEncode/urlDecode")
check(net.jsonDecode(net.jsonEncode({ k = 123 })).k == 123, "net jsonEncode/jsonDecode")

-- 10. @lune/roblox
local v1 = roblox.Vector3.new(3, 4, 0)
check(v1.Magnitude == 5 and typeof(v1) == "Vector3", "roblox.Vector3")
local v2 = roblox.Vector2.new(6, 8)
check(v2.Magnitude == 10 and typeof(v2) == "Vector2", "roblox.Vector2")
local cf = roblox.CFrame.new(10, 20, 30) * roblox.CFrame.Angles(0, math.pi / 2, 0)
local inv = cf:Inverse() * cf
check(inv:FuzzyEq(roblox.CFrame.identity, 1e-4), "roblox.CFrame inverse")
local col = roblox.Color3.fromRGB(255, 128, 0)
check(col:ToHex() == "ff8000", "roblox.Color3")
local u2 = roblox.UDim2.fromScale(0.5, 1) + roblox.UDim2.fromOffset(10, 20)
check(u2.X.Scale == 0.5 and u2.X.Offset == 10 and u2.Y.Offset == 20, "roblox.UDim2")
check(roblox.Enum.PartType.Ball.Name == "Ball", "roblox.Enum")

roblox.implementMethod("Part", "Volume", function(self)
	return self.Size.X * self.Size.Y * self.Size.Z
end)
local root = roblox.Instance.new("Folder")
root.Name = "Root"
local part = roblox.Instance.new("Part", root)
part.Name = "Block"
part.Size = roblox.Vector3.new(2, 3, 4)
part:SetAttribute("hp", 100)
part:AddTag("solid")
check(root:FindFirstChild("Block") == part and part:IsA("BasePart"), "roblox.Instance hierarchy + IsA")
check(part:Volume() == 24, "roblox.implementMethod")
check(part:GetAttribute("hp") == 100 and part:HasTag("solid"), "roblox attributes & tags")
local xml = roblox.serializeModel({ root }, true)
local restored = roblox.deserializeModel(xml)
check(#restored == 1 and restored[1].Name == "Root" and restored[1]:FindFirstChild("Block") ~= nil, "roblox XML model roundtrip")

-- 11. @lune/task (spawn, defer, delay, wait, cancel)
local order = {}
local cancelledRan = false
local cThread = task.delay(0.05, function()
	cancelledRan = true
end)
task.cancel(cThread)

task.defer(function()
	table.insert(order, "defer")
end)
task.spawn(function()
	table.insert(order, "spawn-start")
	task.wait(0.01)
	table.insert(order, "spawn-after-wait")
end)
table.insert(order, "main")
task.wait(0.03)

check(order[1] == "spawn-start", "task.spawn runs immediately")
check(order[2] == "main", "main continues after task.wait yield")
check(order[3] == "defer", "task.defer runs before timed wait resumes")
check(order[4] == "spawn-after-wait", "task.wait resumes spawned coroutine")
check(cancelledRan == false, "task.cancel prevents delayed task")

-- 12. Parity: writable _G, loadstring, luau.load env metatable, Color3 f32 precision, fs symlinks
_G.__lb_parity_test = 123
check(_G.__lb_parity_test == 123, "_G is writable")
_G.__lb_parity_test = nil

local lsFn, lsErr = loadstring("return 40 + 2", "@ls_ok")
check(type(lsFn) == "function" and lsErr == nil and lsFn() == 42, "global loadstring compiles and runs")
local badFn, badErr = loadstring("return (", "@ls_bad")
check(badFn == nil and type(badErr) == "string", "global loadstring returns nil, err on syntax error")
check(type(collectgarbage("count")) == "number" and collectgarbage("count") > 0, "global collectgarbage('count') returns heap KB")

local mtEnv = setmetatable({ custom = 7 }, { __index = getfenv(1) })
local envFn = luau.load("local t = {}; table.insert(t, custom); return t[1]", {
	debugName = "env_mt",
	environment = mtEnv,
	injectGlobals = false,
})
check(envFn() == 7, "luau.load with injectGlobals=false preserves environment metatable")

local c3 = roblox.Color3.fromRGB(10, 120, 240)
local c3buf = buffer.create(12)
buffer.writef32(c3buf, 0, c3.R)
buffer.writef32(c3buf, 4, c3.G)
buffer.writef32(c3buf, 8, c3.B)
check(c3.R == buffer.readf32(c3buf, 0) and c3.G == buffer.readf32(c3buf, 4) and c3.B == buffer.readf32(c3buf, 8), "Color3 stores exact f32 components")

local v3 = roblox.Vector3.new(0.1, 0.2, 0.3)
local v2 = roblox.Vector2.new(0.1, 0.2)
buffer.writef32(c3buf, 0, v3.X)
buffer.writef32(c3buf, 4, v3.Y)
buffer.writef32(c3buf, 8, v3.Z)
check(v3.X == buffer.readf32(c3buf, 0) and v3.Y == buffer.readf32(c3buf, 4) and v3.Z == buffer.readf32(c3buf, 8), "Vector3 stores exact f32 components")
check(v2.X == buffer.readf32(c3buf, 0) and v2.Y == buffer.readf32(c3buf, 4), "Vector2 stores exact f32 components")

local pcDir = "/tmp/lune_blood_pcall_req_" .. tostring(math.floor(os.clock() * 1000000))
fs.writeDir(pcDir)
fs.writeFile(pcDir .. "/leaf.luau", "return 99")
fs.writeFile(pcDir .. "/mid.luau", 'local ok, v = pcall(require, "./leaf"); return if ok then v else -1')
local okPc, pcVal = pcall(require, pcDir .. "/mid")
check(okPc and pcVal == 99, "pcall(require, './...') resolves relative to calling Luau module")
fs.removeDir(pcDir)

if process.os ~= "windows" then
	local symRoot = "/tmp/lune_blood_symlink_test_" .. tostring(math.floor(os.clock() * 1000000))
	fs.writeDir(symRoot .. "/real_dir")
	fs.writeFile(symRoot .. "/real_dir/a.txt", "ok")
	process.exec("ln", { "-s", symRoot .. "/real_dir", symRoot .. "/link_dir" })
	process.exec("ln", { "-s", symRoot .. "/real_dir/a.txt", symRoot .. "/link_file" })
	check(fs.isDir(symRoot .. "/link_dir") == true, "fs.isDir follows symlinks to dirs")
	check(fs.isFile(symRoot .. "/link_file") == true, "fs.isFile follows symlinks to files")
	fs.removeDir(symRoot)
end

-- process.cwd trailing separator
local sep = if process.os == "windows" then "\\" else "/"
check(string.sub(process.cwd, -1) == sep or (process.os == "windows" and string.sub(process.cwd, -1) == "/"), "process.cwd ends with path separator")

-- Instance:Destroy() locks Parent
do
	local holder = roblox.Instance.new("Folder")
	local part = roblox.Instance.new("Part")
	part.Name = "TempPart"
	part.Parent = holder
	part:Destroy()
	local okReparent, errReparent = pcall(function()
		part.Parent = holder
	end)
	check(not okReparent and string.find(tostring(errReparent), "The Parent property of TempPart is locked", 1, true) ~= nil, "destroyed Instance throws on reparent")
	local okNil = pcall(function()
		part.Parent = nil
	end)
	check(okNil, "destroyed Instance allows setting Parent = nil")
end

-- Light inheritance for SpotLight, PointLight, SurfaceLight
do
	for _, cls in { "SpotLight", "PointLight", "SurfaceLight" } do
		local holder = roblox.Instance.new("Part")
		local light = roblox.Instance.new(cls)
		light.Parent = holder
		check(light:IsA("Light"), cls .. ":IsA('Light')")
		check(light.Enabled == true and light.Brightness == 1 and light.Color.R == 1, cls .. " defaults")
		check(holder:FindFirstChildWhichIsA("Light") == light, "FindFirstChildWhichIsA('Light') finds " .. cls)
	end
end

-- getReflectionDatabase() terminates cleanly at Instance and populates TextBox properties
do
	local db = roblox.getReflectionDatabase()
	check(db:GetClass("Instance").Superclass == nil, "reflection Instance has nil Superclass")
	local seen = {}
	local cur = db:GetClass("TextBox")
	local steps = 0
	while cur and steps < 20 do
		steps += 1
		for k in cur.Properties do
			seen[k] = true
		end
		cur = if cur.Superclass then db:GetClass(cur.Superclass) else nil
	end
	check(cur == nil and seen.Name and seen.Visible and seen.Text and seen.PlaceholderText and seen.ClearTextOnFocus, "reflection TextBox ancestry terminates with valid props")
	check(not seen.ClearTextOnFocusLost, "reflection TextBox omits invalid ClearTextOnFocusLost")
end

-- CFrame:Lerp quaternion SLERP accuracy (including near-180-degree rotation)
do
	local a = roblox.CFrame.Angles(0.1, 0.2, 0.3)
	local b = roblox.CFrame.Angles(0.1, 0.2 + math.pi - 0.001, 0.3)
	local mid = a:Lerp(b, 0.5)
	local rel1 = a:Inverse() * mid
	local rel2 = mid:Inverse() * b
	local _, ang1 = rel1:ToAxisAngle()
	local _, ang2 = rel2:ToAxisAngle()
	check(math.abs(ang1 - ang2) < 1e-4, "CFrame:Lerp near-pi splits rotation evenly")
	local _, exactAng = (roblox.CFrame.Angles(0, math.pi, 0)):ToAxisAngle()
	check(math.abs(exactAng - math.pi) < 1e-5, "CFrame:ToAxisAngle handles exact pi")
end

-- zstd compression level honors high levels and round-trips
do
	local sampleLines = {}
	for i = 1, 120 do
		local a = (i * 37) % 97
		local b = (i * 53 + 11) % 89
		table.insert(sampleLines, string.format('["item_%02d_%02d"] = { a = %d, b = %d, c = %d, tag = "grp_%d" },', a, b, i * 13 % 251, i * 29 % 241, (a + b) % 7, i % 11))
	end
	local sample = table.concat(sampleLines, "\n")
	local cLow = serde.compress("zstd", sample, 1)
	local cHigh = serde.compress("zstd", sample, 19)
	check(serde.decompress("zstd", cLow) == sample, "zstd level 1 round-trips")
	check(serde.decompress("zstd", cHigh) == sample, "zstd level 19 round-trips")
	check(#cHigh < #cLow, "zstd level 19 compresses tighter than level 1")
end

-- Part.Size serializes with lowercase wire property name "size"
do
	local dm = roblox.Instance.new("DataModel")
	local ws = dm:GetService("Workspace")
	local p = roblox.Instance.new("Part")
	p.Size = roblox.Vector3.new(3, 4, 5)
	p.Parent = ws
	local bin = roblox.serializePlace(dm)
	check(string.find(bin, "\4\0\0\0size\x0E", 1, true) ~= nil or (function()
		local pos = 33
		while pos + 16 <= #bin do
			local kind, clen, ulen, _, start = string.unpack("<c4I4I4I4", bin, pos)
			if kind == "END\0" then break end
			local body = string.sub(bin, start, start + (if clen > 0 then clen else ulen) - 1)
			if clen > 0 then
				body = serde.decompress(if string.sub(body, 1, 4) == "\x28\xb5\x2f\xfd" then "zstd" else "lz4", body)
			end
			if kind == "PROP" and string.find(body, "\4\0\0\0size\x0E", 1, true) ~= nil then
				return true
			end
			pos = start + (if clen > 0 then clen else ulen)
		end
		return false
	end)(), "binary PROP chunk writes BasePart.Size as lowercase 'size'")
end

print(string.format("lune-blood integration tests: %d passed, %d failed", passed, failed))
if failed > 0 then
	process.exit(1)
end
