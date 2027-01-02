#include "roblox_types.h"
#include "lua.h"
#include "lualib.h"
#include "luacode.h"
#include <cmath>
#include <cstring>
#include <string>

// Full @lune/roblox module implementation bootstrapped cleanly inside Luau
// with native-speed Luau CodeGen JIT compilation (so Vector3/CFrame/Instance
// math & methods compile straight to native ARM64/x86-64 machine code!).
static const char* kRobloxModuleSource = R"LUAU(
local _deserializeBinary, _serializeBinary, _deserializeXml, _rawtype, _registerMt = ...
local roblox = {}

-- ---------------------------------------------------------------------------
-- Custom reflection registry (implementMethod / implementProperty)
-- ---------------------------------------------------------------------------
local customMethods: { [string]: { [string]: (...any) -> ...any } } = {}
local customProps: { [string]: { [string]: { get: (any) -> any, set: ((any, any) -> ())? } } } = {}

local function classAncestry(className: string): { string }
	local chain = { className }
	if className == "Part" or className == "MeshPart" or className == "WedgePart" or className == "TrussPart" or className == "CornerWedgePart" or className == "Seat" or className == "VehicleSeat" or className == "SpawnLocation" then
		table.insert(chain, "BasePart")
		table.insert(chain, "PVInstance")
	elseif className == "Model" or className == "WorldModel" then
		table.insert(chain, "PVInstance")
	elseif className == "Script" or className == "LocalScript" or className == "ModuleScript" then
		table.insert(chain, "LuaSourceContainer")
	elseif className == "Frame" or className == "TextLabel" or className == "TextButton" or className == "TextBox" or className == "ImageLabel" or className == "ImageButton" or className == "ScrollingFrame" or className == "CanvasGroup" then
		table.insert(chain, "GuiObject")
		table.insert(chain, "GuiBase2d")
	elseif className == "ScreenGui" or className == "SurfaceGui" or className == "BillboardGui" then
		table.insert(chain, "LayerCollector")
		table.insert(chain, "GuiBase2d")
	elseif className == "StringValue" or className == "NumberValue" or className == "IntValue" or className == "BoolValue" or className == "ObjectValue" or className == "Color3Value" or className == "Vector3Value" or className == "CFrameValue" then
		table.insert(chain, "ValueBase")
	elseif className == "SpotLight" or className == "PointLight" or className == "SurfaceLight" then
		table.insert(chain, "Light")
	elseif className == "DataModel" then
		table.insert(chain, "ServiceProvider")
	end
	if className ~= "Instance" then
		table.insert(chain, "Instance")
	end
	return chain
end

local function isBasePartClass(className: string): boolean
	return className == "Part"
		or className == "MeshPart"
		or className == "WedgePart"
		or className == "CornerWedgePart"
		or className == "TrussPart"
		or className == "Seat"
		or className == "VehicleSeat"
		or className == "SpawnLocation"
end

local function isGuiObjectClass(className: string): boolean
	return className == "Frame"
		or className == "TextLabel"
		or className == "TextButton"
		or className == "TextBox"
		or className == "ImageLabel"
		or className == "ImageButton"
		or className == "ScrollingFrame"
		or className == "CanvasGroup"
end

function roblox.implementMethod(className: string, methodName: string, callback: (...any) -> ...any)
	local bucket = customMethods[className]
	if not bucket then
		bucket = {}
		customMethods[className] = bucket
	end
	bucket[methodName] = callback
end

function roblox.implementProperty(className: string, propName: string, getter: (any) -> any, setter: ((any, any) -> ())?)
	local bucket = customProps[className]
	if not bucket then
		bucket = {}
		customProps[className] = bucket
	end
	bucket[propName] = { get = getter, set = setter }
end

-- ---------------------------------------------------------------------------
local _f32buf = buffer.create(4)
local function f32(n: number): number
	buffer.writef32(_f32buf, 0, n)
	return buffer.readf32(_f32buf, 0)
end

-- Vector2
-- ---------------------------------------------------------------------------
local Vector2MT = {}
Vector2MT.__type = "Vector2"

local function newVector2(x: number?, y: number?)
	return setmetatable({ X = f32(x or 0), Y = f32(y or 0) }, Vector2MT)
end

Vector2MT.__index = function(self, k)
	if k == "Magnitude" then
		return math.sqrt(self.X * self.X + self.Y * self.Y)
	elseif k == "Unit" then
		local m = math.sqrt(self.X * self.X + self.Y * self.Y)
		if m == 0 then return newVector2(0, 0) end
		return newVector2(self.X / m, self.Y / m)
	elseif k == "Dot" then
		return function(a, b) return a.X * b.X + a.Y * b.Y end
	elseif k == "Cross" then
		return function(a, b) return a.X * b.Y - a.Y * b.X end
	elseif k == "Lerp" then
		return function(a, b, t) return newVector2(a.X + (b.X - a.X) * t, a.Y + (b.Y - a.Y) * t) end
	elseif k == "FuzzyEq" then
		return function(a, b, eps)
			local e = eps or 1e-5
			return math.abs(a.X - b.X) <= e and math.abs(a.Y - b.Y) <= e
		end
	elseif k == "Abs" then
		return function(a) return newVector2(math.abs(a.X), math.abs(a.Y)) end
	elseif k == "Floor" then
		return function(a) return newVector2(math.floor(a.X), math.floor(a.Y)) end
	elseif k == "Ceil" then
		return function(a) return newVector2(math.ceil(a.X), math.ceil(a.Y)) end
	elseif k == "Min" then
		return function(a, b) return newVector2(math.min(a.X, b.X), math.min(a.Y, b.Y)) end
	elseif k == "Max" then
		return function(a, b) return newVector2(math.max(a.X, b.X), math.max(a.Y, b.Y)) end
	end
	return nil
end
Vector2MT.__add = function(a, b) return newVector2(a.X + b.X, a.Y + b.Y) end
Vector2MT.__sub = function(a, b) return newVector2(a.X - b.X, a.Y - b.Y) end
Vector2MT.__unm = function(a) return newVector2(-a.X, -a.Y) end
Vector2MT.__mul = function(a, b)
	if type(a) == "number" then return newVector2(a * b.X, a * b.Y) end
	if type(b) == "number" then return newVector2(a.X * b, a.Y * b) end
	return newVector2(a.X * b.X, a.Y * b.Y)
end
Vector2MT.__div = function(a, b)
	if type(b) == "number" then return newVector2(a.X / b, a.Y / b) end
	return newVector2(a.X / b.X, a.Y / b.Y)
end
Vector2MT.__eq = function(a, b)
	return getmetatable(a) == Vector2MT and getmetatable(b) == Vector2MT and a.X == b.X and a.Y == b.Y
end
Vector2MT.__tostring = function(a) return string.format("%g, %g", a.X, a.Y) end

roblox.Vector2 = {
	new = newVector2,
	zero = newVector2(0, 0),
	one = newVector2(1, 1),
	xAxis = newVector2(1, 0),
	yAxis = newVector2(0, 1),
}

-- ---------------------------------------------------------------------------
-- Vector3
-- ---------------------------------------------------------------------------
local Vector3MT = {}
Vector3MT.__type = "Vector3"

local function newVector3(x: number?, y: number?, z: number?)
	return setmetatable({ X = f32(x or 0), Y = f32(y or 0), Z = f32(z or 0) }, Vector3MT)
end

Vector3MT.__index = function(self, k)
	if k == "Magnitude" then
		return math.sqrt(self.X * self.X + self.Y * self.Y + self.Z * self.Z)
	elseif k == "Unit" then
		local m = math.sqrt(self.X * self.X + self.Y * self.Y + self.Z * self.Z)
		if m == 0 then return newVector3(0, 0, 0) end
		return newVector3(self.X / m, self.Y / m, self.Z / m)
	elseif k == "Dot" then
		return function(a, b) return a.X * b.X + a.Y * b.Y + a.Z * b.Z end
	elseif k == "Cross" then
		return function(a, b)
			return newVector3(
				a.Y * b.Z - a.Z * b.Y,
				a.Z * b.X - a.X * b.Z,
				a.X * b.Y - a.Y * b.X
			)
		end
	elseif k == "Lerp" then
		return function(a, b, t)
			return newVector3(a.X + (b.X - a.X) * t, a.Y + (b.Y - a.Y) * t, a.Z + (b.Z - a.Z) * t)
		end
	elseif k == "FuzzyEq" then
		return function(a, b, eps)
			local e = eps or 1e-5
			return math.abs(a.X - b.X) <= e and math.abs(a.Y - b.Y) <= e and math.abs(a.Z - b.Z) <= e
		end
	elseif k == "Abs" then
		return function(a) return newVector3(math.abs(a.X), math.abs(a.Y), math.abs(a.Z)) end
	elseif k == "Floor" then
		return function(a) return newVector3(math.floor(a.X), math.floor(a.Y), math.floor(a.Z)) end
	elseif k == "Ceil" then
		return function(a) return newVector3(math.ceil(a.X), math.ceil(a.Y), math.ceil(a.Z)) end
	elseif k == "Sign" then
		return function(a) return newVector3(math.sign(a.X), math.sign(a.Y), math.sign(a.Z)) end
	elseif k == "Min" then
		return function(a, b) return newVector3(math.min(a.X, b.X), math.min(a.Y, b.Y), math.min(a.Z, b.Z)) end
	elseif k == "Max" then
		return function(a, b) return newVector3(math.max(a.X, b.X), math.max(a.Y, b.Y), math.max(a.Z, b.Z)) end
	elseif k == "Angle" then
		return function(a, b, axis)
			local d = math.clamp(a.Unit:Dot(b.Unit), -1, 1)
			local ang = math.acos(d)
			if axis then
				if a:Cross(b):Dot(axis) < 0 then ang = -ang end
			end
			return ang
		end
	end
	return nil
end
Vector3MT.__add = function(a, b) return newVector3(a.X + b.X, a.Y + b.Y, a.Z + b.Z) end
Vector3MT.__sub = function(a, b) return newVector3(a.X - b.X, a.Y - b.Y, a.Z - b.Z) end
Vector3MT.__unm = function(a) return newVector3(-a.X, -a.Y, -a.Z) end
Vector3MT.__mul = function(a, b)
	if type(a) == "number" then return newVector3(a * b.X, a * b.Y, a * b.Z) end
	if type(b) == "number" then return newVector3(a.X * b, a.Y * b, a.Z * b) end
	return newVector3(a.X * b.X, a.Y * b.Y, a.Z * b.Z)
end
Vector3MT.__div = function(a, b)
	if type(b) == "number" then return newVector3(a.X / b, a.Y / b, a.Z / b) end
	return newVector3(a.X / b.X, a.Y / b.Y, a.Z / b.Z)
end
Vector3MT.__eq = function(a, b)
	return getmetatable(a) == Vector3MT and getmetatable(b) == Vector3MT and a.X == b.X and a.Y == b.Y and a.Z == b.Z
end
Vector3MT.__tostring = function(a) return string.format("%g, %g, %g", a.X, a.Y, a.Z) end

roblox.Vector3 = {
	new = newVector3,
	zero = newVector3(0, 0, 0),
	one = newVector3(1, 1, 1),
	xAxis = newVector3(1, 0, 0),
	yAxis = newVector3(0, 1, 0),
	zAxis = newVector3(0, 0, 1),
}

-- ---------------------------------------------------------------------------
-- CFrame (full 3x4 affine matrix, Euler angles, lookAt, Lerp, Inverse, ToObjectSpace)
-- ---------------------------------------------------------------------------
local CFrameMT = {}
CFrameMT.__type = "CFrame"

local function mkCFrame(x, y, z, r00, r01, r02, r10, r11, r12, r20, r21, r22)
	return setmetatable({
		X = x, Y = y, Z = z,
		_r00 = r00, _r01 = r01, _r02 = r02,
		_r10 = r10, _r11 = r11, _r12 = r12,
		_r20 = r20, _r21 = r21, _r22 = r22,
	}, CFrameMT)
end

local function cfMulCF(a, b)
	return mkCFrame(
		a._r00 * b.X + a._r01 * b.Y + a._r02 * b.Z + a.X,
		a._r10 * b.X + a._r11 * b.Y + a._r12 * b.Z + a.Y,
		a._r20 * b.X + a._r21 * b.Y + a._r22 * b.Z + a.Z,
		a._r00 * b._r00 + a._r01 * b._r10 + a._r02 * b._r20,
		a._r00 * b._r01 + a._r01 * b._r11 + a._r02 * b._r21,
		a._r00 * b._r02 + a._r01 * b._r12 + a._r02 * b._r22,
		a._r10 * b._r00 + a._r11 * b._r10 + a._r12 * b._r20,
		a._r10 * b._r01 + a._r11 * b._r11 + a._r12 * b._r21,
		a._r10 * b._r02 + a._r11 * b._r12 + a._r12 * b._r22,
		a._r20 * b._r00 + a._r21 * b._r10 + a._r22 * b._r20,
		a._r20 * b._r01 + a._r21 * b._r11 + a._r22 * b._r21,
		a._r20 * b._r02 + a._r21 * b._r12 + a._r22 * b._r22
	)
end

local function cfInverse(a)
	local x = -(a._r00 * a.X + a._r10 * a.Y + a._r20 * a.Z)
	local y = -(a._r01 * a.X + a._r11 * a.Y + a._r21 * a.Z)
	local z = -(a._r02 * a.X + a._r12 * a.Y + a._r22 * a.Z)
	return mkCFrame(x, y, z, a._r00, a._r10, a._r20, a._r01, a._r11, a._r21, a._r02, a._r12, a._r22)
end

local function cfFromAxisAngle(axis, angle)
	local u = axis.Unit
	local c, s = math.cos(angle), math.sin(angle)
	local t = 1 - c
	local x, y, z = u.X, u.Y, u.Z
	return mkCFrame(
		0, 0, 0,
		t * x * x + c,     t * x * y - z * s, t * x * z + y * s,
		t * x * y + z * s, t * y * y + c,     t * y * z - x * s,
		t * x * z - y * s, t * y * z + x * s, t * z * z + c
	)
end

local function cfAnglesXYZ(rx, ry, rz)
	local cx, sx = math.cos(rx), math.sin(rx)
	local cy, sy = math.cos(ry), math.sin(ry)
	local cz, sz = math.cos(rz), math.sin(rz)
	return mkCFrame(
		0, 0, 0,
		cy * cz, -cy * sz, sy,
		sx * sy * cz + cx * sz, -sx * sy * sz + cx * cz, -sx * cy,
		-cx * sy * cz + sx * sz, cx * sy * sz + sx * cz, cx * cy
	)
end

local function cfAnglesYXZ(rx, ry, rz)
	local cx, sx = math.cos(rx), math.sin(rx)
	local cy, sy = math.cos(ry), math.sin(ry)
	local cz, sz = math.cos(rz), math.sin(rz)
	return mkCFrame(
		0, 0, 0,
		cy * cz + sy * sx * sz, -cy * sz + sy * sx * cz, sy * cx,
		cx * sz, cx * cz, -sx,
		-sy * cz + cy * sx * sz, sy * sz + cy * sx * cz, cy * cx
	)
end

local function cfLookAt(at, lookAt, up)
	local upVec = up or newVector3(0, 1, 0)
	local diff = lookAt - at
	if diff.Magnitude < 1e-6 then
		return mkCFrame(at.X, at.Y, at.Z, 1, 0, 0, 0, 1, 0, 0, 0, 1)
	end
	local zAxis = (-diff).Unit
	local xAxis = upVec:Cross(zAxis)
	if xAxis.Magnitude < 1e-6 then
		xAxis = newVector3(1, 0, 0)
	else
		xAxis = xAxis.Unit
	end
	local yAxis = zAxis:Cross(xAxis).Unit
	return mkCFrame(
		at.X, at.Y, at.Z,
		xAxis.X, yAxis.X, zAxis.X,
		xAxis.Y, yAxis.Y, zAxis.Y,
		xAxis.Z, yAxis.Z, zAxis.Z
	)
end

local function cfToQuat(a)
	local m00, m01, m02 = a._r00, a._r01, a._r02
	local m10, m11, m12 = a._r10, a._r11, a._r12
	local m20, m21, m22 = a._r20, a._r21, a._r22
	local tr = m00 + m11 + m22
	local qw, qx, qy, qz
	if tr > 0 then
		local s = math.sqrt(tr + 1.0) * 2
		qw = 0.25 * s
		qx = (m21 - m12) / s
		qy = (m02 - m20) / s
		qz = (m10 - m01) / s
	elseif m00 > m11 and m00 > m22 then
		local s = math.sqrt(1.0 + m00 - m11 - m22) * 2
		qw = (m21 - m12) / s
		qx = 0.25 * s
		qy = (m01 + m10) / s
		qz = (m02 + m20) / s
	elseif m11 > m22 then
		local s = math.sqrt(1.0 + m11 - m00 - m22) * 2
		qw = (m02 - m20) / s
		qx = (m01 + m10) / s
		qy = 0.25 * s
		qz = (m12 + m21) / s
	else
		local s = math.sqrt(1.0 + m22 - m00 - m11) * 2
		qw = (m10 - m01) / s
		qx = (m02 + m20) / s
		qy = (m12 + m21) / s
		qz = 0.25 * s
	end
	local mag = math.sqrt(qx * qx + qy * qy + qz * qz + qw * qw)
	if mag > 0 then
		qx, qy, qz, qw = qx / mag, qy / mag, qz / mag, qw / mag
	end
	return qx, qy, qz, qw
end

local function cfFromQuat(x, y, z, qx, qy, qz, qw)
	local mag = math.sqrt(qx * qx + qy * qy + qz * qz + qw * qw)
	if mag > 0 then qx, qy, qz, qw = qx / mag, qy / mag, qz / mag, qw / mag end
	return mkCFrame(
		x, y, z,
		1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw),     2 * (qx * qz + qy * qw),
		2 * (qx * qy + qz * qw),     1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw),
		2 * (qx * qz - qy * qw),     2 * (qy * qz + qx * qw),     1 - 2 * (qx * qx + qy * qy)
	)
end

local function cfNew(...)
	local n = select("#", ...)
	if n == 0 then
		return mkCFrame(0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1)
	elseif n == 1 then
		local v = ...
		return mkCFrame(v.X, v.Y, v.Z, 1, 0, 0, 0, 1, 0, 0, 0, 1)
	elseif n == 2 then
		local pos, target = ...
		return cfLookAt(pos, target, newVector3(0, 1, 0))
	elseif n == 3 then
		local x, y, z = ...
		return mkCFrame(x, y, z, 1, 0, 0, 0, 1, 0, 0, 0, 1)
	elseif n == 7 then
		local x, y, z, qx, qy, qz, qw = ...
		local mag = math.sqrt(qx * qx + qy * qy + qz * qz + qw * qw)
		if mag > 0 then qx, qy, qz, qw = qx / mag, qy / mag, qz / mag, qw / mag end
		return mkCFrame(
			x, y, z,
			1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw),     2 * (qx * qz + qy * qw),
			2 * (qx * qy + qz * qw),     1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw),
			2 * (qx * qz - qy * qw),     2 * (qy * qz + qx * qw),     1 - 2 * (qx * qx + qy * qy)
		)
	else
		return mkCFrame(...)
	end
end

CFrameMT.__index = function(self, k)
	if k == "Position" or k == "p" then
		return newVector3(self.X, self.Y, self.Z)
	elseif k == "Rotation" then
		return mkCFrame(0, 0, 0, self._r00, self._r01, self._r02, self._r10, self._r11, self._r12, self._r20, self._r21, self._r22)
	elseif k == "LookVector" then
		return newVector3(-self._r02, -self._r12, -self._r22)
	elseif k == "RightVector" or k == "XVector" then
		return newVector3(self._r00, self._r10, self._r20)
	elseif k == "UpVector" or k == "YVector" then
		return newVector3(self._r01, self._r11, self._r21)
	elseif k == "ZVector" then
		return newVector3(self._r02, self._r12, self._r22)
	elseif k == "Inverse" then
		return cfInverse
	elseif k == "GetComponents" or k == "components" then
		return function(a)
			return a.X, a.Y, a.Z, a._r00, a._r01, a._r02, a._r10, a._r11, a._r12, a._r20, a._r21, a._r22
		end
	elseif k == "ToWorldSpace" then
		return function(a, b) return cfMulCF(a, b) end
	elseif k == "ToObjectSpace" then
		return function(a, b) return cfMulCF(cfInverse(a), b) end
	elseif k == "PointToWorldSpace" then
		return function(a, v)
			return newVector3(
				a._r00 * v.X + a._r01 * v.Y + a._r02 * v.Z + a.X,
				a._r10 * v.X + a._r11 * v.Y + a._r12 * v.Z + a.Y,
				a._r20 * v.X + a._r21 * v.Y + a._r22 * v.Z + a.Z
			)
		end
	elseif k == "PointToObjectSpace" then
		return function(a, v)
			local dx, dy, dz = v.X - a.X, v.Y - a.Y, v.Z - a.Z
			return newVector3(
				a._r00 * dx + a._r10 * dy + a._r20 * dz,
				a._r01 * dx + a._r11 * dy + a._r21 * dz,
				a._r02 * dx + a._r12 * dy + a._r22 * dz
			)
		end
	elseif k == "VectorToWorldSpace" then
		return function(a, v)
			return newVector3(
				a._r00 * v.X + a._r01 * v.Y + a._r02 * v.Z,
				a._r10 * v.X + a._r11 * v.Y + a._r12 * v.Z,
				a._r20 * v.X + a._r21 * v.Y + a._r22 * v.Z
			)
		end
	elseif k == "VectorToObjectSpace" then
		return function(a, v)
			return newVector3(
				a._r00 * v.X + a._r10 * v.Y + a._r20 * v.Z,
				a._r01 * v.X + a._r11 * v.Y + a._r21 * v.Z,
				a._r02 * v.X + a._r12 * v.Y + a._r22 * v.Z
			)
		end
	elseif k == "ToEulerAnglesXYZ" then
		return function(a)
			local ry = math.asin(math.clamp(a._r02, -1, 1))
			local rx = math.atan2(-a._r12, a._r22)
			local rz = math.atan2(-a._r01, a._r00)
			return rx, ry, rz
		end
	elseif k == "ToEulerAnglesYXZ" or k == "ToOrientation" then
		return function(a)
			local rx = math.asin(math.clamp(-a._r12, -1, 1))
			local ry = math.atan2(a._r02, a._r22)
			local rz = math.atan2(a._r10, a._r11)
			return rx, ry, rz
		end
	elseif k == "ToAxisAngle" then
		return function(a)
			local qx, qy, qz, qw = cfToQuat(a)
			if qw < 0 then qx, qy, qz, qw = -qx, -qy, -qz, -qw end
			local sinHalf = math.sqrt(qx * qx + qy * qy + qz * qz)
			if sinHalf < 1e-8 then return newVector3(1, 0, 0), 0 end
			return newVector3(qx / sinHalf, qy / sinHalf, qz / sinHalf), 2 * math.atan2(sinHalf, qw)
		end
	elseif k == "Lerp" then
		return function(a, b, alpha)
			local ax, ay, az, aw = cfToQuat(a)
			local bx, by, bz, bw = cfToQuat(b)
			local dot = ax * bx + ay * by + az * bz + aw * bw
			if dot < 0 then
				bx, by, bz, bw = -bx, -by, -bz, -bw
				dot = -dot
			end
			local qx, qy, qz, qw
			if dot > 0.999995 then
				qx = ax + (bx - ax) * alpha
				qy = ay + (by - ay) * alpha
				qz = az + (bz - az) * alpha
				qw = aw + (bw - aw) * alpha
			else
				local theta0 = math.acos(math.clamp(dot, -1, 1))
				local theta = theta0 * alpha
				local sin0 = math.sin(theta0)
				local s0 = math.cos(theta) - dot * math.sin(theta) / sin0
				local s1 = math.sin(theta) / sin0
				qx = s0 * ax + s1 * bx
				qy = s0 * ay + s1 * by
				qz = s0 * az + s1 * bz
				qw = s0 * aw + s1 * bw
			end
			return cfFromQuat(
				a.X + (b.X - a.X) * alpha,
				a.Y + (b.Y - a.Y) * alpha,
				a.Z + (b.Z - a.Z) * alpha,
				qx, qy, qz, qw
			)
		end
	elseif k == "FuzzyEq" then
		return function(a, b, eps)
			local e = eps or 1e-5
			return math.abs(a.X - b.X) <= e and math.abs(a.Y - b.Y) <= e and math.abs(a.Z - b.Z) <= e
				and math.abs(a._r00 - b._r00) <= e and math.abs(a._r11 - b._r11) <= e and math.abs(a._r22 - b._r22) <= e
		end
	end
	return nil
end
CFrameMT.__mul = function(a, b)
	if getmetatable(b) == Vector3MT then
		return a:PointToWorldSpace(b)
	end
	return cfMulCF(a, b)
end
CFrameMT.__add = function(a, v)
	return mkCFrame(a.X + v.X, a.Y + v.Y, a.Z + v.Z, a._r00, a._r01, a._r02, a._r10, a._r11, a._r12, a._r20, a._r21, a._r22)
end
CFrameMT.__sub = function(a, v)
	return mkCFrame(a.X - v.X, a.Y - v.Y, a.Z - v.Z, a._r00, a._r01, a._r02, a._r10, a._r11, a._r12, a._r20, a._r21, a._r22)
end
CFrameMT.__eq = function(a, b)
	return getmetatable(a) == CFrameMT and getmetatable(b) == CFrameMT
		and a.X == b.X and a.Y == b.Y and a.Z == b.Z
		and a._r00 == b._r00 and a._r01 == b._r01 and a._r02 == b._r02
		and a._r10 == b._r10 and a._r11 == b._r11 and a._r12 == b._r12
		and a._r20 == b._r20 and a._r21 == b._r21 and a._r22 == b._r22
end
CFrameMT.__tostring = function(a)
	return string.format("%g, %g, %g, %g, %g, %g, %g, %g, %g, %g, %g, %g",
		a.X, a.Y, a.Z, a._r00, a._r01, a._r02, a._r10, a._r11, a._r12, a._r20, a._r21, a._r22)
end

roblox.CFrame = {
	new = cfNew,
	identity = mkCFrame(0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1),
	Angles = cfAnglesXYZ,
	fromEulerAnglesXYZ = cfAnglesXYZ,
	fromEulerAnglesYXZ = cfAnglesYXZ,
	fromOrientation = cfAnglesYXZ,
	fromAxisAngle = cfFromAxisAngle,
	lookAt = cfLookAt,
	lookAlong = function(at, dir, up) return cfLookAt(at, at + dir, up) end,
	fromMatrix = function(pos, vx, vy, vz)
		local z = vz or vx:Cross(vy).Unit
		return mkCFrame(pos.X, pos.Y, pos.Z, vx.X, vy.X, z.X, vx.Y, vy.Y, z.Y, vx.Z, vy.Z, z.Z)
	end,
}

-- ---------------------------------------------------------------------------
-- Color3
-- ---------------------------------------------------------------------------
local Color3MT = {}
Color3MT.__type = "Color3"

local function newColor3(r: number?, g: number?, b: number?)
	return setmetatable({ R = f32(r or 0), G = f32(g or 0), B = f32(b or 0) }, Color3MT)
end

Color3MT.__index = function(self, k)
	if k == "Lerp" then
		return function(a, b, t) return newColor3(a.R + (b.R - a.R) * t, a.G + (b.G - a.G) * t, a.B + (b.B - a.B) * t) end
	elseif k == "ToHex" then
		return function(a)
			return string.format("%02x%02x%02x",
				math.floor(math.clamp(a.R, 0, 1) * 255 + 0.5),
				math.floor(math.clamp(a.G, 0, 1) * 255 + 0.5),
				math.floor(math.clamp(a.B, 0, 1) * 255 + 0.5))
		end
	elseif k == "ToHSV" then
		return function(a)
			local maxc = math.max(a.R, a.G, a.B)
			local minc = math.min(a.R, a.G, a.B)
			local d = maxc - minc
			local h = 0
			if d > 0 then
				if maxc == a.R then h = ((a.G - a.B) / d) % 6
				elseif maxc == a.G then h = (a.B - a.R) / d + 2
				else h = (a.R - a.G) / d + 4 end
				h = h / 6
			end
			local s = if maxc == 0 then 0 else d / maxc
			return h, s, maxc
		end
	end
	return nil
end
Color3MT.__eq = function(a, b)
	return getmetatable(a) == Color3MT and getmetatable(b) == Color3MT and a.R == b.R and a.G == b.G and a.B == b.B
end
Color3MT.__tostring = function(a) return string.format("%g, %g, %g", a.R, a.G, a.B) end

roblox.Color3 = {
	new = newColor3,
	fromRGB = function(r, g, b) return newColor3((r or 0) / 255, (g or 0) / 255, (b or 0) / 255) end,
	fromHex = function(hex: string)
		local s = string.gsub(hex, "^#", "")
		local r = tonumber(string.sub(s, 1, 2), 16) or 0
		local g = tonumber(string.sub(s, 3, 4), 16) or 0
		local b = tonumber(string.sub(s, 5, 6), 16) or 0
		return newColor3(r / 255, g / 255, b / 255)
	end,
	fromHSV = function(h, s, v)
		local i = math.floor(h * 6)
		local f = h * 6 - i
		local p, q, t = v * (1 - s), v * (1 - f * s), v * (1 - (1 - f) * s)
		local m = i % 6
		if m == 0 then return newColor3(v, t, p)
		elseif m == 1 then return newColor3(q, v, p)
		elseif m == 2 then return newColor3(p, v, t)
		elseif m == 3 then return newColor3(p, q, v)
		elseif m == 4 then return newColor3(t, p, v)
		else return newColor3(v, p, q) end
	end,
}

-- ---------------------------------------------------------------------------
-- UDim & UDim2
-- ---------------------------------------------------------------------------
local UDimMT = { __type = "UDim" }
local function newUDim(scale: number?, offset: number?)
	return setmetatable({ Scale = scale or 0, Offset = offset or 0 }, UDimMT)
end
UDimMT.__add = function(a, b) return newUDim(a.Scale + b.Scale, a.Offset + b.Offset) end
UDimMT.__sub = function(a, b) return newUDim(a.Scale - b.Scale, a.Offset - b.Offset) end
UDimMT.__eq = function(a, b) return getmetatable(a) == UDimMT and getmetatable(b) == UDimMT and a.Scale == b.Scale and a.Offset == b.Offset end
UDimMT.__tostring = function(a) return string.format("%g, %g", a.Scale, a.Offset) end
roblox.UDim = { new = newUDim }

local UDim2MT = { __type = "UDim2" }
local function newUDim2(a, b, c, d)
	if _rawtype(a) == "table" and getmetatable(a) == UDimMT then
		return setmetatable({ X = a, Y = b or newUDim(0, 0) }, UDim2MT)
	end
	return setmetatable({ X = newUDim(a or 0, b or 0), Y = newUDim(c or 0, d or 0) }, UDim2MT)
end
UDim2MT.__index = function(self, k)
	if k == "Width" then return self.X
	elseif k == "Height" then return self.Y
	elseif k == "Lerp" then
		return function(a, b, t)
			return newUDim2(
				a.X.Scale + (b.X.Scale - a.X.Scale) * t,
				a.X.Offset + (b.X.Offset - a.X.Offset) * t,
				a.Y.Scale + (b.Y.Scale - a.Y.Scale) * t,
				a.Y.Offset + (b.Y.Offset - a.Y.Offset) * t
			)
		end
	end
	return nil
end
UDim2MT.__add = function(a, b) return newUDim2(a.X + b.X, a.Y + b.Y) end
UDim2MT.__sub = function(a, b) return newUDim2(a.X - b.X, a.Y - b.Y) end
UDim2MT.__eq = function(a, b) return getmetatable(a) == UDim2MT and getmetatable(b) == UDim2MT and a.X == b.X and a.Y == b.Y end
UDim2MT.__tostring = function(a) return string.format("{%s}, {%s}", tostring(a.X), tostring(a.Y)) end
roblox.UDim2 = {
	new = newUDim2,
	fromScale = function(x, y) return newUDim2(x or 0, 0, y or 0, 0) end,
	fromOffset = function(x, y) return newUDim2(0, x or 0, 0, y or 0) end,
}

-- ---------------------------------------------------------------------------
-- NumberRange, NumberSequence, ColorSequence, Font, Rect, Ray, Region3, BrickColor, PhysicalProperties, RaycastParams
-- ---------------------------------------------------------------------------
local NumberRangeMT = { __type = "NumberRange" }
roblox.NumberRange = {
	new = function(a, b) return setmetatable({ Min = a, Max = b or a }, NumberRangeMT) end,
}

local NSKMT = { __type = "NumberSequenceKeypoint" }
roblox.NumberSequenceKeypoint = {
	new = function(t, v, env) return setmetatable({ Time = t, Value = v, Envelope = env or 0 }, NSKMT) end,
}
local NSMT = { __type = "NumberSequence" }
roblox.NumberSequence = {
	new = function(a, b)
		if _rawtype(a) == "table" then return setmetatable({ Keypoints = a }, NSMT) end
		return setmetatable({
			Keypoints = {
				roblox.NumberSequenceKeypoint.new(0, a, 0),
				roblox.NumberSequenceKeypoint.new(1, b or a, 0),
			},
		}, NSMT)
	end,
}

local CSKMT = { __type = "ColorSequenceKeypoint" }
roblox.ColorSequenceKeypoint = {
	new = function(t, c) return setmetatable({ Time = t, Value = c }, CSKMT) end,
}
local CSMT = { __type = "ColorSequence" }
roblox.ColorSequence = {
	new = function(a, b)
		if _rawtype(a) == "table" and getmetatable(a) ~= Color3MT then
			return setmetatable({ Keypoints = a }, CSMT)
		end
		return setmetatable({
			Keypoints = {
				roblox.ColorSequenceKeypoint.new(0, a),
				roblox.ColorSequenceKeypoint.new(1, b or a),
			},
		}, CSMT)
	end,
}

local FontMT = { __type = "Font" }
roblox.Font = {
	new = function(family, weight, style)
		return setmetatable({ Family = family, Weight = weight, Style = style, Bold = false }, FontMT)
	end,
	fromName = function(name, weight, style)
		return setmetatable({ Family = "rbxasset://fonts/families/" .. tostring(name) .. ".json", Weight = weight, Style = style, Bold = false }, FontMT)
	end,
	fromEnum = function(enumItem)
		return setmetatable({ Family = "rbxasset://fonts/families/" .. tostring(enumItem.Name or enumItem) .. ".json" }, FontMT)
	end,
}

local RectMT = { __type = "Rect" }
roblox.Rect = {
	new = function(a, b, c, d)
		if _rawtype(a) == "table" then
			return setmetatable({ Min = a, Max = b, Width = b.X - a.X, Height = b.Y - a.Y }, RectMT)
		end
		local mn, mx = newVector2(a, b), newVector2(c, d)
		return setmetatable({ Min = mn, Max = mx, Width = c - a, Height = d - b }, RectMT)
	end,
}

local RayMT = { __type = "Ray" }
roblox.Ray = {
	new = function(origin, direction)
		return setmetatable({ Origin = origin, Direction = direction, Unit = setmetatable({ Origin = origin, Direction = direction.Unit }, RayMT) }, RayMT)
	end,
}

local Region3MT = { __type = "Region3" }
roblox.Region3 = {
	new = function(mn, mx)
		local sz = mx - mn
		local center = (mn + mx) * 0.5
		return setmetatable({ CFrame = cfNew(center), Size = sz }, Region3MT)
	end,
}

local BrickColorMT = { __type = "BrickColor" }
roblox.BrickColor = {
	new = function(val)
		return setmetatable({ Name = tostring(val), Number = tonumber(val) or 194, Color = newColor3(0.64, 0.64, 0.65) }, BrickColorMT)
	end,
	White = function() if _registerMt then
	for _, mt in ipairs({
		Vector2MT, Vector3MT, CFrameMT, Color3MT,
		UDimMT, UDim2MT, NumberRangeMT, NSKMT, NSMT, CSKMT, CSMT,
		FontMT, RectMT, RayMT, Region3MT, BrickColorMT, PhysPropsMT, RaycastParamsMT,
		EnumItemMT, EnumTypeMT, EnumsMT, InstanceMT,
	}) do
		_registerMt(mt)
	end
end

return roblox.BrickColor.new("White") end,
	Black = function() if _registerMt then
	for _, mt in ipairs({
		Vector2MT, Vector3MT, CFrameMT, Color3MT,
		UDimMT, UDim2MT, NumberRangeMT, NSKMT, NSMT, CSKMT, CSMT,
		FontMT, RectMT, RayMT, Region3MT, BrickColorMT, PhysPropsMT, RaycastParamsMT,
		EnumItemMT, EnumTypeMT, EnumsMT, InstanceMT,
	}) do
		_registerMt(mt)
	end
end

return roblox.BrickColor.new("Black") end,
}

local PhysPropsMT = { __type = "PhysicalProperties" }
roblox.PhysicalProperties = {
	new = function(d, f, e, fw, ew)
		return setmetatable({ Density = d or 0.7, Friction = f or 0.3, Elasticity = e or 0.5, FrictionWeight = fw or 1, ElasticityWeight = ew or 1 }, PhysPropsMT)
	end,
}

local RaycastParamsMT = { __type = "RaycastParams" }
roblox.RaycastParams = {
	new = function()
		return setmetatable({
			FilterDescendantsInstances = {},
			FilterType = nil,
			IgnoreWater = false,
			CollisionGroup = "Default",
			RespectCanCollide = false,
		}, RaycastParamsMT)
	end,
}

-- ---------------------------------------------------------------------------
-- Enum (dynamic reflection-compatible Enum/EnumItem tree)
-- ---------------------------------------------------------------------------
local EnumItemMT = {
	__type = "EnumItem",
	__tostring = function(self) return "Enum." .. self.EnumType.Name .. "." .. self.Name end,
	__eq = function(a, b)
		return getmetatable(a) == getmetatable(b) and a.EnumType == b.EnumType and a.Name == b.Name
	end,
}
local enumCache: { [string]: any } = {}
local EnumTypeMT = {
	__type = "Enum",
	__index = function(self, itemName)
		if itemName == "GetEnumItems" then
			return function(t)
				local out = {}
				for _, v in pairs(rawget(t, "_items")) do table.insert(out, v) end
				return out
			end
		end
		local items = rawget(self, "_items")
		local existing = items[itemName]
		if existing then return existing end
		local idx = rawget(self, "_next")
		rawset(self, "_next", idx + 1)
		local item = setmetatable({ Name = itemName, Value = idx, EnumType = self }, EnumItemMT)
		items[itemName] = item
		return item
	end,
	__tostring = function(self) return "Enum." .. self.Name end,
}
local EnumsMT = {
	__type = "Enums",
	__index = function(_, enumName)
		if enumName == "GetEnums" then
			return function()
				local out = {}
				for _, v in pairs(enumCache) do table.insert(out, v) end
				return out
			end
		end
		local e = enumCache[enumName]
		if not e then
			e = setmetatable({ Name = enumName, _items = {}, _next = 0 }, EnumTypeMT)
			enumCache[enumName] = e
		end
		return e
	end,
}
roblox.Enum = setmetatable({}, EnumsMT)

-- Serialized enums use assigned IDs, independent of the order in which
-- names are accessed. Index the same objects in both directions.
local materialById = {}
do
	local material = roblox.Enum.Material
	local known = {
		Plastic = 256, SmoothPlastic = 272, Neon = 288,
		Wood = 512, WoodPlanks = 528, Marble = 784,
		Basalt = 788, Slate = 800, CrackedLava = 804,
		Concrete = 816, Limestone = 820, Granite = 832,
		Pavement = 836, Brick = 848, Pebble = 864,
		Cobblestone = 880, Rock = 896, Sandstone = 912,
		CorrodedMetal = 1040, DiamondPlate = 1056, Foil = 1072,
		Metal = 1088, Grass = 1280, LeafyGrass = 1284,
		Sand = 1296, Fabric = 1312, Snow = 1328,
		Mud = 1344, Ground = 1360, Asphalt = 1376,
		Salt = 1392, Ice = 1536, Glacier = 1552,
		Glass = 1568, ForceField = 1584, Air = 1792,
		Water = 2048, Cardboard = 2304, Carpet = 2305,
		CeramicTiles = 2306, ClayRoofTiles = 2307, RoofShingles = 2308,
		Leather = 2309, Plaster = 2310, Rubber = 2311,
	}
	for name, id in pairs(known) do
		local item = material[name]
		item.Value = id
		materialById[id] = item
	end
	local partType = roblox.Enum.PartType
	for name, id in pairs({ Ball = 0, Block = 1, Cylinder = 2, Wedge = 3, CornerWedge = 4 }) do
		partType[name].Value = id
	end
end

-- ---------------------------------------------------------------------------
-- Instance (full tree hierarchy, attributes, tags, Clone, FindFirstChild*, etc.)
-- ---------------------------------------------------------------------------
local InstanceMT = {}
InstanceMT.__type = "Instance"

local function setParent(child, newParent)
	if rawget(child, "_destroyed") then
		if newParent ~= nil then
			local newName = if _rawtype(newParent) == "table" then tostring(rawget(newParent, "_name") or "Instance") else tostring(newParent)
			error(string.format("The Parent property of %s is locked, current parent: NULL, new parent %s", tostring(rawget(child, "_name")), newName), 2)
		end
		return
	end
	local old = rawget(child, "_parent")
	if old == newParent then return end
	if old then
		local siblings = rawget(old, "_children")
		for i = 1, #siblings do
			if siblings[i] == child then
				table.remove(siblings, i)
				break
			end
		end
	end
	rawset(child, "_parent", newParent)
	if newParent then
		table.insert(rawget(newParent, "_children"), child)
	end
end

local newInstance

local InstanceMethods = {}
function InstanceMethods:GetChildren()
	local ch = rawget(self, "_children")
	local out = table.create(#ch)
	for i = 1, #ch do out[i] = ch[i] end
	return out
end
function InstanceMethods:GetDescendants()
	local out = {}
	local function walk(node)
		for _, c in ipairs(rawget(node, "_children")) do
			table.insert(out, c)
			walk(c)
		end
	end
	walk(self)
	return out
end
function InstanceMethods:FindFirstChild(name: string, recursive: boolean?)
	for _, c in ipairs(rawget(self, "_children")) do
		if rawget(c, "_name") == name then return c end
		if recursive then
			local hit = c:FindFirstChild(name, true)
			if hit then return hit end
		end
	end
	return nil
end
function InstanceMethods:FindFirstChildOfClass(cls: string)
	for _, c in ipairs(rawget(self, "_children")) do
		if rawget(c, "_className") == cls then return c end
	end
	return nil
end
function InstanceMethods:FindFirstChildWhichIsA(cls: string, recursive: boolean?)
	for _, c in ipairs(rawget(self, "_children")) do
		if c:IsA(cls) then return c end
		if recursive then
			local hit = c:FindFirstChildWhichIsA(cls, true)
			if hit then return hit end
		end
	end
	return nil
end
function InstanceMethods:FindFirstAncestor(name: string)
	local p = rawget(self, "_parent")
	while p do
		if rawget(p, "_name") == name then return p end
		p = rawget(p, "_parent")
	end
	return nil
end
function InstanceMethods:FindFirstAncestorOfClass(cls: string)
	local p = rawget(self, "_parent")
	while p do
		if rawget(p, "_className") == cls then return p end
		p = rawget(p, "_parent")
	end
	return nil
end
function InstanceMethods:FindFirstAncestorWhichIsA(cls: string)
	local p = rawget(self, "_parent")
	while p do
		if p:IsA(cls) then return p end
		p = rawget(p, "_parent")
	end
	return nil
end
function InstanceMethods:GetPropertyChangedSignal(_prop: string)
	local function mkConn()
		return {
			Connected = true,
			Disconnect = function(c) c.Connected = false end,
		}
	end
	return {
		Connect = function() return mkConn() end,
		Once = function() return mkConn() end,
		Wait = function() end,
	}
end
function InstanceMethods:IsA(cls: string)
	for _, c in ipairs(classAncestry(rawget(self, "_className"))) do
		if c == cls then return true end
	end
	return false
end
function InstanceMethods:IsDescendantOf(anc)
	local p = rawget(self, "_parent")
	while p do
		if p == anc then return true end
		p = rawget(p, "_parent")
	end
	return false
end
function InstanceMethods:IsAncestorOf(desc)
	return desc:IsDescendantOf(self)
end
function InstanceMethods:GetFullName()
	local parts = {}
	local cur = self
	while cur do
		if rawget(cur, "_className") == "DataModel" and cur ~= self then
			break
		end
		table.insert(parts, 1, rawget(cur, "_name"))
		cur = rawget(cur, "_parent")
	end
	return table.concat(parts, ".")
end
function InstanceMethods:Destroy()
	setParent(self, nil)
	rawset(self, "_destroyed", true)
	local ch = rawget(self, "_children")
	for i = #ch, 1, -1 do
		ch[i]:Destroy()
	end
end
function InstanceMethods:ClearAllChildren()
	local ch = rawget(self, "_children")
	for i = #ch, 1, -1 do
		ch[i]:Destroy()
	end
end
function InstanceMethods:Clone()
	local copy = newInstance(rawget(self, "_className"))
	rawset(copy, "_name", rawget(self, "_name"))
	local wire = rawget(self, "_wireTypes")
	if wire then rawset(copy, "_wireTypes", table.clone(wire)) end
	for k, v in pairs(rawget(self, "_props")) do
		rawget(copy, "_props")[k] = v
	end
	for k, v in pairs(rawget(self, "_attrs")) do
		rawget(copy, "_attrs")[k] = v
	end
	for k, v in pairs(rawget(self, "_tags")) do
		rawget(copy, "_tags")[k] = v
	end
	for _, c in ipairs(rawget(self, "_children")) do
		local cc = c:Clone()
		setParent(cc, copy)
	end
	return copy
end
function InstanceMethods:GetAttribute(k: string) return rawget(self, "_attrs")[k] end
function InstanceMethods:SetAttribute(k: string, v: any) rawget(self, "_attrs")[k] = v end
function InstanceMethods:GetAttributes()
	local out = {}
	for k, v in pairs(rawget(self, "_attrs")) do out[k] = v end
	return out
end
function InstanceMethods:AddTag(t: string) rawget(self, "_tags")[t] = true end
function InstanceMethods:RemoveTag(t: string) rawget(self, "_tags")[t] = nil end
function InstanceMethods:HasTag(t: string) return rawget(self, "_tags")[t] == true end
function InstanceMethods:GetTags()
	local out = {}
	for k in pairs(rawget(self, "_tags")) do table.insert(out, k) end
	return out
end
function InstanceMethods:GetService(svcName: string)
	local existing = self:FindFirstChildOfClass(svcName) or self:FindFirstChild(svcName)
	if existing then return existing end
	local svc = newInstance(svcName)
	rawset(svc, "_name", svcName)
	setParent(svc, self)
	return svc
end
function InstanceMethods:WaitForChild(name: string)
	return self:FindFirstChild(name)
end

InstanceMT.__index = function(self, k)
	if k == "Name" then return rawget(self, "_name")
	elseif k == "ClassName" then return rawget(self, "_className")
	elseif k == "Parent" then return rawget(self, "_parent")
	end
	local cls = rawget(self, "_className")
	local chain = classAncestry(cls)
	for _, c in ipairs(chain) do
		local pm = customProps[c]
		if pm and pm[k] then return pm[k].get(self) end
		local mm = customMethods[c]
		if mm and mm[k] then return mm[k] end
	end
	local m = InstanceMethods[k]
	if m then return m end
	local props = rawget(self, "_props")
	local p = props[k]
	if p ~= nil then return p end
	if k == "Position" and isBasePartClass(cls) then
		local cf = props.CFrame
		if _rawtype(cf) == "table" and getmetatable(cf) == CFrameMT then
			return newVector3(cf.X, cf.Y, cf.Z)
		end
	end
	for _, child in ipairs(rawget(self, "_children")) do
		if rawget(child, "_name") == k then return child end
	end
	return nil
end

local function checkValueType(cls: string, prop: string, v: any, expected: string)
	if expected == "number" or expected == "boolean" or expected == "string" then
		if type(v) ~= expected then
			error(string.format("Invalid value for %s.%s: expected %s, got %s", cls, prop, expected, type(v)), 3)
		end
	elseif expected == "Vector3" then
		if _rawtype(v) ~= "table" or getmetatable(v) ~= Vector3MT then
			error(string.format("Invalid value for %s.%s: expected Vector3", cls, prop), 3)
		end
	elseif expected == "Vector2" then
		if _rawtype(v) ~= "table" or getmetatable(v) ~= Vector2MT then
			error(string.format("Invalid value for %s.%s: expected Vector2", cls, prop), 3)
		end
	end
end

local constraintPropTypes: { [string]: { [string]: string } } = {
	LinearVelocity = {
		MaxForce = "number",
		Enabled = "boolean",
		VectorVelocity = "Vector3",
		PlaneVelocity = "Vector2",
		PrimaryTangentAxis = "Vector3",
		SecondaryTangentAxis = "Vector3",
		Force = "forbidden",
		AngularVelocity = "forbidden",
		MaxTorque = "forbidden",
	},
	VectorForce = {
		Force = "Vector3",
		Enabled = "boolean",
		ApplyAtCenterOfMass = "boolean",
		VectorVelocity = "forbidden",
		PlaneVelocity = "forbidden",
		AngularVelocity = "forbidden",
		MaxForce = "forbidden",
		MaxTorque = "forbidden",
	},
	AngularVelocity = {
		AngularVelocity = "Vector3",
		MaxTorque = "number",
		Enabled = "boolean",
		VectorVelocity = "forbidden",
		PlaneVelocity = "forbidden",
		Force = "forbidden",
		MaxForce = "forbidden",
	},
}

InstanceMT.__newindex = function(self, k, v)
	if k == "Name" then
		rawset(self, "_name", tostring(v))
		return
	elseif k == "Parent" then
		setParent(self, v)
		return
	end
	local cls = rawget(self, "_className")
	local chain = classAncestry(cls)
	for _, c in ipairs(chain) do
		local pm = customProps[c]
		if pm and pm[k] and pm[k].set then
			pm[k].set(self, v)
			return
		end
	end
	local cspec = constraintPropTypes[cls]
	if cspec then
		local expected = cspec[k]
		if expected == "forbidden" then
			error(string.format("%s is not a valid member of %s", tostring(k), cls), 2)
		elseif expected ~= nil then
			checkValueType(cls, tostring(k), v, expected)
		end
	end
	local props = rawget(self, "_props")
	if cls == "MeshPart" then
		if k == "MeshId" or k == "TextureID" then
			local contentKey = if k == "MeshId" then "MeshContent" else "TextureContent"
			props[k] = v
			if props[contentKey] ~= nil then
				props[contentKey] = v
				local wire = rawget(self, "_wireTypes")
				if wire then wire[contentKey] = nil end
			end
			return
		elseif k == "MeshContent" or k == "TextureContent" then
			local legacyKey = if k == "MeshContent" then "MeshId" else "TextureID"
			props[k] = v
			props[legacyKey] = if _rawtype(v) == "string" then v else ""
			local wire = rawget(self, "_wireTypes")
			if wire then wire[k] = nil end
			return
		end
	end
	props[k] = v
end

InstanceMT.__tostring = function(self) return rawget(self, "_name") end

newInstance = function(className: string, parent: any?)
	local inst = setmetatable({
		_className = className,
		_name = className,
		_parent = nil,
		_children = {},
		_props = {},
		_attrs = {},
		_tags = {},
	}, InstanceMT)
	local props = rawget(inst, "_props")
	if isBasePartClass(className) then
		props.CFrame = roblox.CFrame.identity
		-- Mesh parts in a place can omit size altogether. Match the reflected
		-- defaults so a save does not change their geometry.
		if className == "TrussPart" or className == "CornerWedgePart" then
			props.Size = newVector3(2, 2, 2)
		else
			props.Size = newVector3(4, 1.2, 2)
		end
		props.Orientation = newVector3(0, 0, 0)
		props.Color = roblox.Color3.fromRGB(163, 162, 165)
		props.BrickColor = roblox.BrickColor.new(194)
		props.Material = roblox.Enum.Material.Plastic
		props.Anchored = false
		props.CanCollide = true
		props.CanTouch = true
		props.CanQuery = true
		props.CastShadow = true
		props.Massless = false
		props.Locked = false
		props.Transparency = 0
		props.Reflectance = 0
		props.RootPriority = 0
		props.PivotOffset = roblox.CFrame.identity
		if className == "Part" then
			props.Shape = roblox.Enum.PartType.Block
		elseif className == "MeshPart" then
			props.MeshId = ""
			props.TextureID = ""
		end
	elseif className == "Model" then
		props.PrimaryPart = nil
		props.WorldPivot = roblox.CFrame.identity
	elseif className == "Script" or className == "LocalScript" or className == "ModuleScript" then
		props.Source = ""
		props.Disabled = false
		props.Enabled = true
	elseif isGuiObjectClass(className) then
		props.Size = newUDim2(0, 0, 0, 0)
		props.Position = newUDim2(0, 0, 0, 0)
		props.AnchorPoint = newVector2(0, 0)
		props.BackgroundColor3 = roblox.Color3.fromRGB(163, 162, 165)
		props.BackgroundTransparency = 0
		props.BorderSizePixel = 1
		props.Visible = true
		props.ZIndex = 1
		props.LayoutOrder = 0
		if className == "TextLabel" or className == "TextButton" or className == "TextBox" then
			props.Text = ""
		end
	elseif className == "StringValue" then
		props.Value = ""
	elseif className == "NumberValue" or className == "IntValue" then
		props.Value = 0
	elseif className == "BoolValue" then
		props.Value = false
	elseif className == "ObjectValue" then
		props.Value = nil
	elseif className == "Color3Value" then
		props.Value = newColor3(0, 0, 0)
	elseif className == "Vector3Value" then
		props.Value = newVector3(0, 0, 0)
	elseif className == "CFrameValue" then
		props.Value = roblox.CFrame.identity
	elseif className == "SpotLight" or className == "PointLight" or className == "SurfaceLight" then
		props.Enabled = true
		props.Brightness = 1
		props.Color = newColor3(1, 1, 1)
		props.Range = if className == "PointLight" then 8 else 16
		props.Shadows = false
		if className == "SpotLight" or className == "SurfaceLight" then
			props.Angle = 90
			props.Face = roblox.Enum.NormalId.Front
		end
	end
	if parent then setParent(inst, parent) end
	return inst
end

roblox.Instance = { new = newInstance }

-- ---------------------------------------------------------------------------
-- typeof & Reflection Database & XML (.rbxlx / .rbxmx) serialize/deserialize
-- ---------------------------------------------------------------------------
function roblox.typeof(v: any): string
	local mt = getmetatable(v)
	if _rawtype(mt) == "table" and _rawtype(mt.__type) == "string" then
		return mt.__type
	end
	return _rawtype(v)
end

local reflectionClasses = {
	Instance = {
		Name = "Instance",
		Superclass = nil,
		Properties = {
			Archivable = {}, Capabilities = {}, ClassName = {}, Name = {}, Parent = {},
			Sandboxed = {}, UniqueId = {},
		},
		Tags = {},
	},
	GuiBase = { Name = "GuiBase", Superclass = "Instance", Properties = {}, Tags = {} },
	GuiBase2d = {
		Name = "GuiBase2d",
		Superclass = "GuiBase",
		Properties = {
			AbsolutePosition = {}, AbsoluteRotation = {}, AbsoluteSize = {}, AutoLocalize = {},
			RootLocalizationTable = {}, SelectionBehaviorDown = {}, SelectionBehaviorLeft = {},
			SelectionBehaviorRight = {}, SelectionBehaviorUp = {}, SelectionGroup = {},
		},
		Tags = {},
	},
	GuiObject = {
		Name = "GuiObject",
		Superclass = "GuiBase2d",
		Properties = {
			Active = {}, AnchorPoint = {}, AutomaticSize = {}, BackgroundColor3 = {},
			BackgroundTransparency = {}, BorderColor3 = {}, BorderMode = {}, BorderSizePixel = {},
			ClipsDescendants = {}, Draggable = {}, InputSink = {}, Interactable = {},
			LayoutOrder = {}, NextSelectionDown = {}, NextSelectionLeft = {},
			NextSelectionRight = {}, NextSelectionUp = {}, Position = {}, Rotation = {},
			Selectable = {}, SelectionImageObject = {}, SelectionOrder = {}, Size = {},
			SizeConstraint = {}, Transparency = {}, Visible = {}, ZIndex = {},
		},
		Tags = {},
	},
	TextBox = {
		Name = "TextBox",
		Superclass = "GuiObject",
		Properties = {
			ClearTextOnFocus = {}, ContentText = {}, CursorPosition = {}, Font = {},
			FontFace = {}, LineHeight = {}, LocalizationMatchIdentifier = {},
			LocalizationMatchedSourceText = {}, MaxVisibleGraphemes = {}, MultiLine = {},
			OpenTypeFeatures = {}, OpenTypeFeaturesError = {}, PlaceholderColor3 = {},
			PlaceholderText = {}, RichText = {}, SelectionStart = {}, ShowNativeInput = {},
			Text = {}, TextBounds = {}, TextColor3 = {}, TextDirection = {}, TextEditable = {},
			TextFits = {}, TextScaled = {}, TextSize = {}, TextStrokeColor3 = {},
			TextStrokeTransparency = {}, TextTransparency = {}, TextTruncate = {},
			TextWrapped = {}, TextXAlignment = {}, TextYAlignment = {},
		},
		Tags = {},
	},
	TextLabel = {
		Name = "TextLabel",
		Superclass = "GuiObject",
		Properties = {
			ContentText = {}, Font = {}, FontFace = {}, LineHeight = {},
			MaxVisibleGraphemes = {}, OpenTypeFeatures = {}, OpenTypeFeaturesError = {},
			RichText = {}, Text = {}, TextBounds = {}, TextColor3 = {}, TextDirection = {},
			TextFits = {}, TextScaled = {}, TextSize = {}, TextStrokeColor3 = {},
			TextStrokeTransparency = {}, TextTransparency = {}, TextTruncate = {},
			TextWrapped = {}, TextXAlignment = {}, TextYAlignment = {},
		},
		Tags = {},
	},
	TextButton = {
		Name = "TextButton",
		Superclass = "GuiObject",
		Properties = {
			AutoButtonColor = {}, ContentText = {}, Font = {}, FontFace = {}, LineHeight = {},
			MaxVisibleGraphemes = {}, Modal = {}, OpenTypeFeatures = {},
			OpenTypeFeaturesError = {}, RichText = {}, Selected = {}, Style = {}, Text = {},
			TextBounds = {}, TextColor3 = {}, TextDirection = {}, TextFits = {},
			TextScaled = {}, TextSize = {}, TextStrokeColor3 = {}, TextStrokeTransparency = {},
			TextTransparency = {}, TextTruncate = {}, TextWrapped = {}, TextXAlignment = {},
			TextYAlignment = {},
		},
		Tags = {},
	},
	Frame = {
		Name = "Frame",
		Superclass = "GuiObject",
		Properties = { Style = {} },
		Tags = {},
	},
}

function roblox.getReflectionDatabase()
	return {
		Version = "1.0",
		GetClassNames = function()
			return {
				"Instance", "DataModel", "Workspace", "Folder", "Model", "Part", "MeshPart",
				"Script", "LocalScript", "ModuleScript", "GuiBase", "GuiBase2d", "GuiObject",
				"Frame", "TextLabel", "TextButton", "TextBox",
			}
		end,
		GetClass = function(_, name)
			local known = reflectionClasses[name]
			if known then return known end
			if name == "Instance" then
				return reflectionClasses.Instance
			end
			return { Name = name, Superclass = "Instance", Properties = {}, Tags = {} }
		end,
		GetEnumNames = function() return {} end,
	}
end

local function xmlEscape(s: string): string
	s = string.gsub(s, "&", "&amp;")
	s = string.gsub(s, "<", "&lt;")
	s = string.gsub(s, ">", "&gt;")
	return s
end

local function serializeItemXml(inst, buf)
	table.insert(buf, '<Item class="' .. xmlEscape(inst.ClassName) .. '"><Properties>')
	table.insert(buf, '<string name="Name">' .. xmlEscape(inst.Name) .. '</string>')
	for k, v in pairs(rawget(inst, "_props")) do
		if type(v) == "string" then
			table.insert(buf, '<string name="' .. xmlEscape(k) .. '">' .. xmlEscape(v) .. '</string>')
		elseif type(v) == "boolean" then
			table.insert(buf, '<bool name="' .. xmlEscape(k) .. '">' .. (if v then "true" else "false") .. '</bool>')
		elseif type(v) == "number" then
			table.insert(buf, '<float name="' .. xmlEscape(k) .. '">' .. tostring(v) .. '</float>')
		end
	end
	table.insert(buf, '</Properties>')
	for _, ch in ipairs(rawget(inst, "_children")) do
		serializeItemXml(ch, buf)
	end
	table.insert(buf, '</Item>')
end

function roblox.serializePlace(dm, asXml: boolean?)
	if not asXml then
		if _serializeBinary then
			return _serializeBinary(rawget(dm, "_children"), true)
		end
		if __lb_trigger_fallback then __lb_trigger_fallback("roblox.serializePlace binary") end
	end
	local buf = { '<roblox version="4">' }
	for _, ch in ipairs(rawget(dm, "_children")) do
		serializeItemXml(ch, buf)
	end
	table.insert(buf, '</roblox>')
	return table.concat(buf)
end

function roblox.serializeModel(instances, asXml: boolean?)
	if not asXml then
		if _serializeBinary then
			return _serializeBinary(instances, false)
		end
		if __lb_trigger_fallback then __lb_trigger_fallback("roblox.serializeModel binary") end
	end
	local buf = { '<roblox version="4">' }
	for _, inst in ipairs(instances) do
		serializeItemXml(inst, buf)
	end
	table.insert(buf, '</roblox>')
	return table.concat(buf)
end

local function xmlUnescape(s: string): string
	s = string.gsub(s, "&lt;", "<")
	s = string.gsub(s, "&gt;", ">")
	s = string.gsub(s, "&quot;", '"')
	s = string.gsub(s, "&apos;", "'")
	s = string.gsub(s, "&amp;", "&")
	return s
end

local function parseXmlItems(xml: string)
	local roots = {}
	local stack = {}
	local pos = 1
	local len = #xml
	while pos <= len do
		local lt = string.find(xml, "<", pos, true)
		if not lt then break end
		local gt = string.find(xml, ">", lt, true)
		if not gt then break end
		local tag = string.sub(xml, lt + 1, gt - 1)
		if string.sub(tag, 1, 4) == "Item" then
			local cls = string.match(tag, 'class="([^"]+)"') or "Folder"
			local inst = newInstance(cls)
			if #stack > 0 then
				setParent(inst, stack[#stack])
			else
				table.insert(roots, inst)
			end
			table.insert(stack, inst)
			pos = gt + 1
		elseif tag == "/Item" then
			table.remove(stack)
			pos = gt + 1
		elseif #stack > 0 and (string.sub(tag, 1, 6) == "string" or string.sub(tag, 1, 15) == "ProtectedString" or string.sub(tag, 1, 4) == "bool" or string.sub(tag, 1, 5) == "float" or string.sub(tag, 1, 3) == "int" or string.sub(tag, 1, 6) == "double") then
			local tname = string.match(tag, "^(%S+)")
			local pname = string.match(tag, 'name="([^"]+)"')
			local closeTag = "</" .. tname .. ">"
			local closePos = string.find(xml, closeTag, gt + 1, true)
			if closePos and pname then
				local rawVal = string.sub(xml, gt + 1, closePos - 1)
				local cdata = string.match(rawVal, "^<!%[CDATA%[(.-)%]%]>$")
				local val = if cdata ~= nil then cdata else xmlUnescape(rawVal)
				local cur = stack[#stack]
				if pname == "Name" then
					cur.Name = val
				elseif tname == "bool" then
					cur[pname] = (val == "true")
				elseif tname == "float" or tname == "int" or tname == "double" then
					cur[pname] = tonumber(val) or 0
				else
					cur[pname] = val
				end
				pos = closePos + #closeTag
			else
				pos = gt + 1
			end
		else
			pos = gt + 1
		end
	end
	return roots
end

local _rbxlCtors = {
	materialById = materialById,
	newInstance = newInstance,
	setParent = setParent,
	newVector2 = newVector2,
	newVector3 = newVector3,
	mkCFrame = mkCFrame,
	newColor3 = newColor3,
	newUDim = newUDim,
	newUDim2 = newUDim2,
	newBrickColor = roblox.BrickColor.new,
	newNumberRange = roblox.NumberRange.new,
	newNumberSequence = roblox.NumberSequence.new,
	newNSK = roblox.NumberSequenceKeypoint.new,
	newColorSequence = roblox.ColorSequence.new,
	newCSK = roblox.ColorSequenceKeypoint.new,
	newRect = roblox.Rect.new,
	newRay = roblox.Ray.new,
	newPhysProps = roblox.PhysicalProperties.new,
	newFont = roblox.Font.new,
	Enum = roblox.Enum,
	isBasePartClass = isBasePartClass,
}

function roblox.deserializeModel(contents: string)
	if string.sub(contents, 1, 8) == "<roblox!" then
		if _deserializeBinary then
			return _deserializeBinary(contents, false, _rbxlCtors)
		end
		if __lb_trigger_fallback then __lb_trigger_fallback("roblox.deserializeModel binary") end
	end
	if _deserializeXml then
		return _deserializeXml(contents, false, _rbxlCtors)
	end
	return parseXmlItems(contents)
end

function roblox.deserializePlace(contents: string)
	if string.sub(contents, 1, 8) == "<roblox!" then
		if _deserializeBinary then
			return _deserializeBinary(contents, true, _rbxlCtors)
		end
		if __lb_trigger_fallback then __lb_trigger_fallback("roblox.deserializePlace binary") end
	end
	if _deserializeXml then
		return _deserializeXml(contents, true, _rbxlCtors)
	end
	local dm = newInstance("DataModel")
	dm.Name = "DataModel"
	for _, inst in ipairs(parseXmlItems(contents)) do
		setParent(inst, dm)
	end
	return dm
end

if _registerMt then
	for _, mt in ipairs({
		Vector2MT, Vector3MT, CFrameMT, Color3MT,
		UDimMT, UDim2MT, NumberRangeMT, NSKMT, NSMT, CSKMT, CSMT,
		FontMT, RectMT, RayMT, Region3MT, BrickColorMT, PhysPropsMT, RaycastParamsMT,
		EnumItemMT, EnumTypeMT, EnumsMT, InstanceMT,
	}) do
		_registerMt(mt)
	end
end

return roblox
)LUAU";

int lb_open_roblox(lua_State* L) {
    lua_CompileOptions opts = {};
    opts.optimizationLevel = 2;
    opts.debugLevel = 1;
    opts.typeInfoLevel = 1;
    size_t bc_len = 0;
    char* bc = luau_compile(kRobloxModuleSource, strlen(kRobloxModuleSource), &opts, &bc_len);
    if (!bc) {
        luaL_error(L, "failed to compile @lune/roblox module");
        return 0;
    }
    int status = luau_load(L, "=@lune/roblox", bc, bc_len, 0);
    free(bc);
    if (status != 0) {
        lua_error(L);
        return 0;
    }
    lua_pushcfunction(L, lb_rbxl_deserialize_lua, "__lb_rbxl_deserialize");
    lua_pushcfunction(L, lb_rbxl_serialize_lua, "__lb_rbxl_serialize");
    lua_pushcfunction(L, lb_rbxlx_deserialize_lua, "__lb_rbxlx_deserialize");
    lua_pushcfunction(L, lb_rawtype_lua, "__lb_rawtype");
    lua_pushcfunction(L, lb_register_roblox_mt_lua, "__lb_register_roblox_mt");
    lua_call(L, 5, 1);
    return 1;
}
