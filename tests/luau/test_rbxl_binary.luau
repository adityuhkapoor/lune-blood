-- End-to-end binary .rbxl/.rbxm deserialization + @lune/roblox property parity test.
local process = require("@lune/process")
local roblox = require("@lune/roblox")
local serde = require("@lune/serde")
local stdio = require("@lune/stdio")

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

-- 1. BasePart default properties and CFrame/Position synchronization
local mp = roblox.Instance.new("MeshPart")
check(mp:IsA("BasePart") and mp:IsA("PVInstance") and mp:IsA("Instance"), "MeshPart IsA chain")
check(mp.Color ~= nil and mp.BrickColor ~= nil and mp.Material ~= nil, "MeshPart visual defaults")
check(mp.Size.X == 4 and math.abs(mp.Size.Y - 1.2) < 1e-5 and mp.Size.Z == 2, "reflected MeshPart dimensions")
check(roblox.Instance.new("TrussPart").Size.X == 2 and roblox.Instance.new("CornerWedgePart").Size.Y == 2, "cubic defaults")
check(mp.CanCollide == true and mp.CanTouch == true and mp.CanQuery == true and mp.CastShadow == true, "MeshPart physics defaults")
check(mp.Massless == false and mp.Locked == false and mp.Reflectance == 0 and mp.RootPriority == 0, "MeshPart extra defaults")
check(mp.PivotOffset ~= nil and mp.MeshId == "" and mp.TextureID == "", "MeshPart mesh defaults")

local part = roblox.Instance.new("Part")
check(part.Shape == roblox.Enum.PartType.Block, "Part default Shape")
part.CFrame = roblox.CFrame.new(10, 20, 30) * roblox.CFrame.Angles(0, math.pi / 2, 0)
check(part.Position.X == 10 and part.Position.Y == 20 and part.Position.Z == 30, "unset Position derives from CFrame")
part.Position = roblox.Vector3.new(1, 2, 3)
check(part.Position.X == 1 and part.Position.Y == 2 and part.Position.Z == 3, "explicit Position stored")
check(part.CFrame.X == 10 and part.CFrame.Y == 20 and part.CFrame.Z == 30, "Position write does not mutate CFrame (Lune parity)")
check(math.abs(part.CFrame._r02 - 1) < 1e-4, "CFrame rotation preserved")
part.CFrame = roblox.CFrame.new(4, 5, 6)
check(part.Position.X == 1 and part.Position.Y == 2 and part.Position.Z == 3, "CFrame write does not overwrite explicit Position (Lune parity)")

local lv = roblox.Instance.new("LinearVelocity")
lv.MaxForce = 500
check(lv.MaxForce == 500, "LinearVelocity.MaxForce accepts number")
check(not pcall(function() lv.MaxForce = {} end), "LinearVelocity.MaxForce rejects table")
check(not pcall(function() lv.Force = roblox.Vector3.zero end), "LinearVelocity rejects Force")
check(not pcall(function() lv.AngularVelocity = roblox.Vector3.zero end), "LinearVelocity rejects AngularVelocity")

-- 2. Model, Script, GuiObject, and *Value defaults
local mdl = roblox.Instance.new("Model")
check(mdl.WorldPivot ~= nil and mdl.PrimaryPart == nil, "Model defaults")
local ms = roblox.Instance.new("ModuleScript")
check(ms.Source == "" and ms.Disabled == false and ms.Enabled == true, "ModuleScript defaults")
local lbl = roblox.Instance.new("TextLabel")
check(lbl:IsA("GuiObject") and lbl.Visible == true and lbl.ZIndex == 1 and lbl.Text == "", "TextLabel defaults")
check(lbl.Size ~= nil and lbl.Position ~= nil and lbl.AnchorPoint ~= nil and lbl.BackgroundColor3 ~= nil, "GuiObject layout defaults")
check(roblox.Instance.new("StringValue").Value == "", "StringValue default")
check(roblox.Instance.new("NumberValue").Value == 0, "NumberValue default")
check(roblox.Instance.new("IntValue").Value == 0, "IntValue default")
check(roblox.Instance.new("BoolValue").Value == false, "BoolValue default")
check(roblox.Instance.new("Color3Value").Value ~= nil, "Color3Value default")
check(roblox.Instance.new("Vector3Value").Value ~= nil, "Vector3Value default")
check(roblox.Instance.new("CFrameValue").Value ~= nil, "CFrameValue default")

-- 3. Ancestor lookup, GetPropertyChangedSignal, GetService
local dm = roblox.Instance.new("DataModel")
local rs = dm:GetService("ReplicatedStorage")
check(rs.Name == "ReplicatedStorage" and rs.ClassName == "ReplicatedStorage", "GetService creates named service")
local sub = roblox.Instance.new("Folder", rs)
sub.Name = "Sub"
local child = roblox.Instance.new("Part", sub)
child.Name = "Target"
check(child:FindFirstAncestorOfClass("ReplicatedStorage") == rs, "FindFirstAncestorOfClass")
check(child:FindFirstAncestorWhichIsA("ServiceProvider") == dm, "FindFirstAncestorWhichIsA")
local conn = child:GetPropertyChangedSignal("Size"):Connect(function() end)
check(conn.Connected == true, "GetPropertyChangedSignal Connect")
conn:Disconnect()
check(conn.Connected == false, "GetPropertyChangedSignal Disconnect")

-- 4. Build synthetic binary .rbxl containing Folder, ModuleScript, Part with ZSTD + raw chunks
local function interleaveU32(vals: { number }): string
	local n = #vals
	local out = table.create(n * 4)
	for b = 0, 3 do
		local shift = (3 - b) * 8
		for i = 1, n do
			out[#out + 1] = string.char(bit32.band(bit32.rshift(vals[i], shift), 0xFF))
		end
	end
	return table.concat(out)
end

local function zigzag(v: number): number
	if v >= 0 then
		return v * 2
	else
		return (-v) * 2 - 1
	end
end

local function rotF32(v: number): number
	local u = string.unpack("<I4", string.pack("<f", v))
	return bit32.bor(bit32.lshift(u, 1), bit32.rshift(u, 31))
end

local function chunk(tag: string, payload: string, useZstd: boolean?): string
	if useZstd then
		local comp = serde.compress("zstd", payload)
		return tag .. string.pack("<I4I4I4", #comp, #payload, 0) .. comp
	end
	return tag .. string.pack("<I4I4I4", 0, #payload, 0) .. payload
end

local function propStr(cid: number, name: string, vals: { string }, typeId: number?): string
	local parts = { string.pack("<I4I4", cid, #name) .. name .. string.char(typeId or 0x01) }
	for _, s in ipairs(vals) do
		parts[#parts + 1] = string.pack("<I4", #s) .. s
	end
	return table.concat(parts)
end

local function lz4LiteralOnly(s: string): string
	-- Valid LZ4 block encoding purely as literals (handles length >= 15).
	local ll = #s
	if ll < 15 then
		return string.char(bit32.lshift(ll, 4)) .. s
	end
	local hdr = { string.char(0xF0) }
	local rem = ll - 15
	while rem >= 255 do
		hdr[#hdr + 1] = string.char(255)
		rem -= 255
	end
	hdr[#hdr + 1] = string.char(rem)
	hdr[#hdr + 1] = s
	return table.concat(hdr)
end

local function chunkLz4(tag: string, payload: string): string
	local comp = lz4LiteralOnly(payload)
	return tag .. string.pack("<I4I4I4", #comp, #payload, 0) .. comp
end

-- Build attribute blob: { greeting = "hi", power = 42.5, active = true, offset = Vector3(1, 2, 3) }
local attrBlob = string.pack("<I4", 4)
	.. string.pack("<I4", 8) .. "greeting" .. string.char(0x02) .. string.pack("<I4", 2) .. "hi"
	.. string.pack("<I4", 5) .. "power" .. string.char(0x06) .. string.pack("<d", 42.5)
	.. string.pack("<I4", 6) .. "active" .. string.char(0x03) .. string.char(1)
	.. string.pack("<I4", 6) .. "offset" .. string.char(0x11) .. string.pack("<fff", 1, 2, 3)

local srcCode = "return { answer = 42 }"
-- Integral-valued numbers still have a specific representation on disk.
-- Use synthetic unknown fields so this cannot pass by matching a property name.
local function propNumber(name, tag, value)
	return chunk("PROP", string.pack("<I4I4", 2, #name) .. name .. string.char(tag) .. value, false)
end
local float32 = interleaveU32({ rotF32(14) })
local float64 = string.pack("<d", -21)
local futureId = interleaveU32({ 3500000055 })
local rbxl = "<roblox!\x89\xff\x0d\x0a\x1a\x0a"
	.. string.pack("<I2i4i4I8", 0, 3, 3, 0)
	.. chunk("INST", string.pack("<I4I4", 0, 17) .. "ReplicatedStorage" .. string.char(1) .. string.pack("<I4", 1) .. interleaveU32({ zigzag(0) }), true)
	.. chunkLz4("INST", string.pack("<I4I4", 1, 12) .. "ModuleScript" .. string.char(0) .. string.pack("<I4", 1) .. interleaveU32({ zigzag(1) }))
	.. chunk("INST", string.pack("<I4I4", 2, 4) .. "Part" .. string.char(0) .. string.pack("<I4", 1) .. interleaveU32({ zigzag(2) }), false)
	.. chunk("PROP", propStr(0, "Name", { "ReplicatedStorage" }), true)
	.. chunk("PROP", propStr(1, "Name", { "Config" }), false)
	.. chunkLz4("PROP", propStr(1, "Source", { srcCode }))
	.. chunk("PROP", propStr(2, "Name", { "Floor" }), false)
	.. chunk("PROP", string.pack("<I4I4", 2, 4) .. "Size" .. string.char(0x0E) .. interleaveU32({ rotF32(10) }) .. interleaveU32({ rotF32(1) }) .. interleaveU32({ rotF32(12) }), true)
	.. chunk("PROP", string.pack("<I4I4", 2, 6) .. "CFrame" .. string.char(0x10) .. string.char(0x02) .. interleaveU32({ rotF32(5) }) .. interleaveU32({ rotF32(6) }) .. interleaveU32({ rotF32(7) }), false)
	.. chunk("PROP", string.pack("<I4I4", 2, 11) .. "Color3uint8" .. string.char(0x1A) .. string.char(255, 0, 128), false)
	.. propNumber("FixtureSingle", 0x04, float32)
	.. propNumber("FixtureDouble", 0x05, float64)
	.. propNumber("FixtureEnum", 0x12, futureId)
	.. propNumber("Material", 0x12, interleaveU32({ 1568 }))
	.. chunk("PROP", propStr(2, "Tags", { "solid\0ground" }), false)
	.. chunk("PROP", propStr(2, "AttributesSerialize", { attrBlob }), false)
	.. chunk("PRNT", string.char(0) .. string.pack("<I4", 3) .. interleaveU32({ zigzag(0), zigzag(1), zigzag(1) }) .. interleaveU32({ zigzag(-1), zigzag(1), zigzag(0) }), true)
	.. "END\0" .. string.pack("<I4I4I4", 0, 0, 0)

-- Deserialize as Place
local place = roblox.deserializePlace(rbxl)
check(place.ClassName == "DataModel", "deserializePlace returns DataModel")
local pRs = place:GetService("ReplicatedStorage")
local cfg = pRs:FindFirstChild("Config")
local flr = pRs:FindFirstChild("Floor")
check(cfg ~= nil and cfg.ClassName == "ModuleScript" and cfg.Source == srcCode, "binary ModuleScript.Source")
check(flr ~= nil and flr.ClassName == "Part", "binary Part hierarchy")
check(flr.Material == roblox.Enum.Material.Glass, "resolve material ID to the matching EnumItem")
check(roblox.Enum.Material.Plastic.Value == 256 and roblox.Enum.Material.Metal.Value == 1088, "stable material IDs")
check(flr.FixtureSingle == 14 and flr.FixtureDouble == -21 and flr.FixtureEnum == 3500000055, "typed numbers read")
-- A second read alone cannot detect changes in the on-disk type. Inspect
-- the exact property record, including chunks over the compression threshold.
local function hasProp(blob, name, tag, value)
	local expected = string.pack("<I4", #name) .. name .. string.char(tag) .. value
	local pos = 33
	while pos + 15 <= #blob do
		local kind, compressed, size, _, start = string.unpack("<c4I4I4I4", blob, pos)
		pos = start + (if compressed > 0 then compressed else size)
		if kind == "PROP" then
			local payload = string.sub(blob, start, pos - 1)
			if compressed > 0 then payload = serde.decompress("zstd", payload) end
			if string.sub(payload, 5) == expected then return true end
		end
	end
	return false
end
local floorBlob = roblox.serializeModel({ flr:Clone() })
check(hasProp(floorBlob, "Material", 0x12, interleaveU32({ 1568 })), "material token preserved")
check(hasProp(floorBlob, "FixtureSingle", 0x04, float32), "whole f32 preserved on clone")
check(hasProp(floorBlob, "FixtureDouble", 0x05, float64), "whole f64 preserved on clone")
check(hasProp(floorBlob, "FixtureEnum", 0x12, futureId), "unknown token preserved on clone")
local lighting = roblox.Instance.new("Lighting")
lighting.ClockTime = 14
check(hasProp(roblox.serializeModel({ lighting }), "ClockTime", 0x04, float32), "whole Lighting.ClockTime written as f32")

check(flr.Size.X == 10 and flr.Size.Y == 1 and flr.Size.Z == 12, "binary Vector3 Size")
check(flr.CFrame.X == 5 and flr.CFrame.Y == 6 and flr.CFrame.Z == 7, "binary CFrame position")
check(flr.Position.X == 5 and flr.Position.Y == 6 and flr.Position.Z == 7, "binary CFrame synced Position")
check(math.abs(flr.Color.R - 1) < 1e-3 and flr.Color.G == 0 and math.abs(flr.Color.B - 128 / 255) < 1e-3, "binary Color3uint8 -> Color")
check(flr:HasTag("solid") and flr:HasTag("ground") and #flr:GetTags() == 2, "binary Tags")
check(flr:GetAttribute("greeting") == "hi", "binary string attribute")
check(flr:GetAttribute("power") == 42.5, "binary number attribute")
check(flr:GetAttribute("active") == true, "binary bool attribute")
local offAttr = flr:GetAttribute("offset")
check(offAttr ~= nil and offAttr.X == 1 and offAttr.Y == 2 and offAttr.Z == 3, "binary Vector3 attribute")

-- Deserialize as Model
local roots = roblox.deserializeModel(rbxl)
check(#roots == 1 and roots[1].Name == "ReplicatedStorage", "deserializeModel returns root array")
check(#roots[1]:GetDescendants() == 2, "deserializeModel descendants count")
check(roots[1]:FindFirstChild("Config", true).Source == srcCode, "deserializeModel ModuleScript.Source")

-- 5. Native binary serializePlace & serializeModel roundtrip
local serDm = roblox.Instance.new("DataModel")
local serRs = serDm:GetService("ReplicatedStorage")
local serFolder = roblox.Instance.new("Folder", serRs)
serFolder.Name = "Assets"
local serMod = roblox.Instance.new("ModuleScript", serFolder)
serMod.Name = "Data"
serMod.Source = "return { ok = true, items = {1, 2, 3} }"
local serModel = roblox.Instance.new("Model", serFolder)
serModel.Name = "HeroRig"
local serPart = roblox.Instance.new("Part", serModel)
serPart.Name = "RootPart"
serPart.Size = roblox.Vector3.new(4, 5, 6)
serPart.CFrame = roblox.CFrame.new(12, 34, 56) * roblox.CFrame.Angles(0, math.pi / 4, 0)
serPart.Color = roblox.Color3.fromRGB(10, 120, 240)
serPart.Anchored = true
serPart.Transparency = 0.25
serPart.RootPriority = 3
serPart.Material = roblox.Enum.Material.Metal
serPart:SetAttribute("surface", roblox.Enum.Material.Ice)
serPart:AddTag("rig")
serPart:AddTag("primary")
serPart:SetAttribute("label", "unit")
serPart:SetAttribute("score", 99.5)
serPart:SetAttribute("enabled", true)
serPart:SetAttribute("offset", roblox.Vector3.new(7, 8, 9))
serPart:SetAttribute("tint", roblox.Color3.fromRGB(255, 128, 0))
serPart:SetAttribute("range", roblox.NumberRange.new(1, 10))
serPart:SetAttribute("pad", roblox.UDim2.new(0.5, 12, 1, -4))
serModel.PrimaryPart = serPart
local serObjVal = roblox.Instance.new("ObjectValue", serFolder)
serObjVal.Name = "TargetRef"
serObjVal.Value = serPart

local binPlace = roblox.serializePlace(serDm)
check(string.sub(binPlace, 1, 8) == "<roblox!", "serializePlace emits binary header")
local rtPlace = roblox.deserializePlace(binPlace)
local rtRs = rtPlace:GetService("ReplicatedStorage")
local rtMod = rtRs:FindFirstChild("Data", true)
local rtModel = rtRs:FindFirstChild("HeroRig", true)
local rtPart = rtRs:FindFirstChild("RootPart", true)
local rtObj = rtRs:FindFirstChild("TargetRef", true)
check(rtMod ~= nil and rtMod.Source == serMod.Source, "roundtrip ModuleScript.Source")
check(rtPart ~= nil and rtPart.Size.X == 4 and rtPart.Size.Y == 5 and rtPart.Size.Z == 6, "roundtrip Vector3 Size")
check(rtPart.CFrame.X == 12 and rtPart.CFrame.Y == 34 and rtPart.CFrame.Z == 56, "roundtrip CFrame position")
check(math.abs(rtPart.CFrame._r02 - serPart.CFrame._r02) < 1e-4, "roundtrip CFrame rotation")
check(rtPart.Position.X == 12 and rtPart.Position.Y == 34 and rtPart.Position.Z == 56, "roundtrip Position sync")
check(math.abs(rtPart.Color.R - 10 / 255) < 1e-2 and math.abs(rtPart.Color.G - 120 / 255) < 1e-2 and math.abs(rtPart.Color.B - 240 / 255) < 1e-2, "roundtrip Color3uint8")
check(rtPart.Anchored == true and rtPart.Transparency == 0.25 and rtPart.RootPriority == 3, "roundtrip bool/f32/i32")
check(rtPart.Material == roblox.Enum.Material.Metal, "roundtrip Material")
check(rtPart:GetAttribute("surface") == roblox.Enum.Material.Ice, "roundtrip material attribute")
check(rtModel ~= nil and rtModel.PrimaryPart == rtPart, "roundtrip Model.PrimaryPart Ref")
check(rtObj ~= nil and rtObj.Value == rtPart, "roundtrip ObjectValue.Value Ref")
check(rtPart:HasTag("rig") and rtPart:HasTag("primary") and #rtPart:GetTags() == 2, "roundtrip Tags")
check(rtPart:GetAttribute("label") == "unit", "roundtrip string attr")
check(rtPart:GetAttribute("score") == 99.5, "roundtrip number attr")
check(rtPart:GetAttribute("enabled") == true, "roundtrip bool attr")
local rtOff = rtPart:GetAttribute("offset")
check(rtOff ~= nil and rtOff.X == 7 and rtOff.Y == 8 and rtOff.Z == 9, "roundtrip Vector3 attr")
local rtTint = rtPart:GetAttribute("tint")
check(rtTint ~= nil and math.abs(rtTint.R - 1) < 1e-3 and math.abs(rtTint.G - 128 / 255) < 1e-3, "roundtrip Color3 attr")
local rtRange = rtPart:GetAttribute("range")
check(rtRange ~= nil and rtRange.Min == 1 and rtRange.Max == 10, "roundtrip NumberRange attr")
local rtPad = rtPart:GetAttribute("pad")
check(rtPad ~= nil and rtPad.X.Scale == 0.5 and rtPad.X.Offset == 12 and rtPad.Y.Scale == 1 and rtPad.Y.Offset == -4, "roundtrip UDim2 attr")

local binModel = roblox.serializeModel({ serFolder })
check(string.sub(binModel, 1, 8) == "<roblox!", "serializeModel emits binary header")
local rtRoots = roblox.deserializeModel(binModel)
check(#rtRoots == 1 and rtRoots[1].Name == "Assets", "serializeModel root")
check(rtRoots[1]:FindFirstChild("Data", true).Source == serMod.Source, "serializeModel ModuleScript.Source")
check(rtRoots[1]:FindFirstChild("RootPart", true).Color ~= nil, "serializeModel Part.Color")

-- Content columns interleave discriminators, but only URI slots consume
-- strings and only object slots consume a delta in the reference stream.
do
	local seq = interleaveU32({ zigzag(0), zigzag(1), zigzag(1), zigzag(1), zigzag(1) })
	local uri = "rbxasset://test/fixture.mesh"
	local content = interleaveU32({ zigzag(0), zigzag(1), zigzag(2), zigzag(2), zigzag(1) })
		.. string.pack("<I4s4s4I4", 2, uri, "", 2)
		.. interleaveU32({ zigzag(4), zigzag(-3) }) .. string.pack("<I4", 0)
	local mixed = string.sub(rbxl, 1, 14) .. string.pack("<I2i4i4I8", 0, 1, 5, 0)
		.. chunk("INST", string.pack("<I4s4BI4", 0, "MeshPart", 0, 5) .. seq)
		.. chunk("PROP", propStr(0, "Name", { "A", "B", "C", "D", "E" }))
		.. chunk("PROP", string.pack("<I4s4B", 0, "MeshContent", 0x22) .. content)
		.. chunk("PRNT", string.pack("<BI4", 0, 5) .. seq .. interleaveU32({ zigzag(-1), 0, 0, 0, 0 }))
		.. "END\0" .. string.pack("<I4I4I4", 0, 0, 0)
	local fresh = roblox.Instance.new("MeshPart")
	fresh.MeshContent = uri
	local single = interleaveU32({ zigzag(1) }) .. string.pack("<I4s4I4I4", 1, uri, 0, 0)
	local freshSaved = roblox.serializeModel({ fresh })
	check(hasProp(freshSaved, "MeshContent", 0x22, single), "new mesh URI is a Content property")
	local function hasPropName(blob, name)
		local needle = string.pack("<I4", #name) .. name
		local pos = 33
		while pos + 15 <= #blob do
			local kind, compressed, size, _, start = string.unpack("<c4I4I4I4", blob, pos)
			pos = start + (if compressed > 0 then compressed else size)
			if kind == "PROP" then
				local payload = string.sub(blob, start, pos - 1)
				if compressed > 0 then payload = serde.decompress("zstd", payload) end
				if string.sub(payload, 5, 4 + #needle) == needle then return true end
			end
		end
		return false
	end
	check(not hasPropName(freshSaved, "MeshId"), "MeshContent omits conflicting MeshId on fresh MeshPart")
	local parts = roblox.deserializeModel(mixed)
	check(#parts == 5 and parts[2].MeshContent == uri, "content URI decoded")
	check(parts[2].MeshId == uri and parts[1].MeshId == "" and parts[3].MeshId == "", "MeshId synced from deserialized MeshContent")
	check(parts[3].MeshContent == parts[5] and parts[4].MeshContent == parts[2], "content object deltas decoded")
	local saved = roblox.serializeModel(parts)
	check(hasProp(saved, "MeshContent", 0x22, content), "content None, URI, object and empty URI retain their wire types")
	check(not hasPropName(saved, "MeshId"), "roundtripped MeshContent omits conflicting MeshId")
	local again = roblox.deserializeModel(saved)
	check(#again == 5 and again[3].MeshContent == again[5] and again[4].MeshContent == again[2], "content objects remapped after save")
	parts[1].MeshContent = uri
	parts[2].MeshContent = parts[4]
	local changed = roblox.deserializeModel(roblox.serializeModel(parts))
	check(changed[1].MeshContent == uri and changed[2].MeshContent == changed[4], "content reassigned to a different kind")

	-- MeshPart TextureContent / TextureID parity and no-conflict roundtrip
	local texUri = "rbxassetid://987654321"
	local texContent = interleaveU32({ zigzag(1), zigzag(0) })
		.. string.pack("<I4s4I4I4", 1, texUri, 0, 0)
	local meshContent2 = interleaveU32({ zigzag(1), zigzag(1) })
		.. string.pack("<I4s4s4I4I4", 2, uri, "rbxassetid://111", 0, 0)
	local mpSeq = interleaveU32({ zigzag(0), zigzag(1) })
	local mpPlace = string.sub(rbxl, 1, 14) .. string.pack("<I2i4i4I8", 0, 1, 2, 0)
		.. chunk("INST", string.pack("<I4s4BI4", 0, "MeshPart", 0, 2) .. mpSeq)
		.. chunk("PROP", propStr(0, "Name", { "TexPart", "BarePart" }))
		.. chunk("PROP", string.pack("<I4s4B", 0, "MeshContent", 0x22) .. meshContent2)
		.. chunk("PROP", string.pack("<I4s4B", 0, "TextureContent", 0x22) .. texContent)
		.. chunk("PRNT", string.pack("<BI4", 0, 2) .. mpSeq .. interleaveU32({ zigzag(-1), 0 }))
		.. "END\0" .. string.pack("<I4I4I4", 0, 0, 0)
	local mpRoots = roblox.deserializeModel(mpPlace)
	check(mpRoots[1].MeshId == uri and mpRoots[1].TextureID == texUri, "MeshId and TextureID synced from Content")
	check(mpRoots[2].TextureID == "", "TextureID empty when TextureContent is None")
	local mpSaved = roblox.serializeModel(mpRoots)
	check(hasProp(mpSaved, "MeshContent", 0x22, meshContent2), "MeshContent preserved without conflict")
	check(hasProp(mpSaved, "TextureContent", 0x22, texContent), "TextureContent preserved without conflict")
	check(not hasPropName(mpSaved, "MeshId") and not hasPropName(mpSaved, "TextureID"), "neither MeshId nor TextureID emitted alongside Content")

	-- Updating legacy MeshId/TextureID on a deserialized MeshPart updates *Content
	mpRoots[1].MeshId = "rbxassetid://222"
	mpRoots[2].MeshId = ""
	local mutatedSaved = roblox.serializeModel(mpRoots)
	local mutatedExpected = interleaveU32({ zigzag(1), zigzag(0) })
		.. string.pack("<I4s4I4I4", 1, "rbxassetid://222", 0, 0)
	check(hasProp(mutatedSaved, "MeshContent", 0x22, mutatedExpected), "MeshId write updates/clears MeshContent")
	check(not hasPropName(mutatedSaved, "MeshId"), "MeshId write does not emit conflicting MeshId")

	-- Input containing both MeshId and MeshContent emits only MeshContent
	local conflictInput = string.sub(rbxl, 1, 14) .. string.pack("<I2i4i4I8", 0, 1, 2, 0)
		.. chunk("INST", string.pack("<I4s4BI4", 0, "MeshPart", 0, 2) .. mpSeq)
		.. chunk("PROP", propStr(0, "Name", { "TexPart", "BarePart" }))
		.. chunk("PROP", propStr(0, "MeshId", { "rbxassetid://stale", "" }))
		.. chunk("PROP", string.pack("<I4s4B", 0, "MeshContent", 0x22) .. meshContent2)
		.. chunk("PROP", propStr(0, "TextureID", { "rbxassetid://stale_tex", "" }))
		.. chunk("PROP", string.pack("<I4s4B", 0, "TextureContent", 0x22) .. texContent)
		.. chunk("PRNT", string.pack("<BI4", 0, 2) .. mpSeq .. interleaveU32({ zigzag(-1), 0 }))
		.. "END\0" .. string.pack("<I4I4I4", 0, 0, 0)
	local conflictSaved = roblox.serializeModel(roblox.deserializeModel(conflictInput))
	check(hasProp(conflictSaved, "MeshContent", 0x22, meshContent2), "conflicting input keeps MeshContent")
	check(hasProp(conflictSaved, "TextureContent", 0x22, texContent), "conflicting input keeps TextureContent")
	check(not hasPropName(conflictSaved, "MeshId") and not hasPropName(conflictSaved, "TextureID"), "conflicting input drops legacy MeshId/TextureID")

	-- Mixed class: deserialized MeshContent + fresh MeshPart with MeshId set
	local extraFresh = roblox.Instance.new("MeshPart")
	extraFresh.Name = "LegacyFresh"
	extraFresh.MeshId = "rbxassetid://333"
	local blankFresh = roblox.Instance.new("MeshPart")
	blankFresh.Name = "BlankFresh"
	local mixedRoots = roblox.deserializeModel(mpPlace)
	table.insert(mixedRoots, extraFresh)
	table.insert(mixedRoots, blankFresh)
	local mixedSaved = roblox.serializeModel(mixedRoots)
	local mixedExpected = interleaveU32({ zigzag(1), zigzag(1), zigzag(1), zigzag(0) })
		.. string.pack("<I4s4s4s4I4I4", 3, uri, "rbxassetid://111", "rbxassetid://333", 0, 0)
	check(hasProp(mixedSaved, "MeshContent", 0x22, mixedExpected), "mixed MeshPart class promotes non-empty MeshId into MeshContent")
	check(not hasPropName(mixedSaved, "MeshId"), "mixed MeshPart class omits MeshId")

	-- Standalone legacy MeshPart using only MeshId keeps MeshId
	local legacyOnly = roblox.Instance.new("MeshPart")
	legacyOnly.MeshId = "rbxassetid://444"
	local legacySaved = roblox.serializeModel({ legacyOnly })
	check(hasPropName(legacySaved, "MeshId") and not hasPropName(legacySaved, "MeshContent"), "standalone MeshId-only MeshPart emits MeshId")
end

print(string.format("rbxl binary tests: %d passed, %d failed", passed, failed))
if failed > 0 then
	process.exit(1)
end
