-- Heavy serde JSON encode/decode + SHA-256 + Zstd compression benchmark
local serde = require("@lune/serde")

local records = {}
for i = 1, 500 do
	records[i] = {
		id = i,
		name = "entity_" .. tostring(i),
		active = (i % 2 == 0),
		score = i * 1.25,
		tags = { "alpha", "beta", "gamma" },
	}
end

local totalBytes = 0
for _ = 1, 20 do
	local raw = serde.encode("json", records)
	local decoded = serde.decode("json", raw)
	assert(#decoded == 500)
	local h = serde.hash("sha256", raw)
	assert(#h == 64)
	local c = serde.compress("zstd", raw)
	local d = serde.decompress("zstd", c)
	assert(#d == #raw)
	totalBytes += #raw
end
assert(totalBytes > 0)
