-- Hot numerical simulation loop (showcases Luau ARM64/x86-64 native codegen JIT)
local function step(n: number): number
	local px, py, pz = 0.0, 100.0, 0.0
	local vx, vy, vz = 12.5, 0.0, -4.2
	local dt = 1.0 / 60.0
	local acc = 0.0
	for i = 1, n do
		local ax = -0.02 * vx + math.sin(i * 0.001) * 0.5
		local ay = -9.81 - 0.01 * vy
		local az = -0.02 * vz + math.cos(i * 0.001) * 0.5
		vx += ax * dt
		vy += ay * dt
		vz += az * dt
		px += vx * dt
		py += vy * dt
		pz += vz * dt
		if py < 0.0 then
			py = 0.0
			vy = -vy * 0.85
		end
		acc += math.sqrt(vx * vx + vy * vy + vz * vz)
	end
	return acc + px + py + pz
end

local res = step(4_000_000)
assert(res > 0)
