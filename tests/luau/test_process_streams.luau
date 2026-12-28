-- Default capture must preserve every octet even when stdin, stdout and
-- stderr are all larger than a pipe. These tests need only POSIX tools.
local process = require("@lune/process")
local bytes = buffer.create(256)
for n = 0, 255 do
	buffer.writeu8(bytes, n, n)
end
local block = buffer.tostring(bytes)
local data = string.rep(block, 4097)

local function result(r, code, output, err)
	assert(r.code == code and r.ok == (code == 0), "exit status")
	assert(r.stdout == output, "stdout mismatch")
	assert(r.stderr == err, "stderr mismatch")
end

-- No stdin. Both outputs contain invalid UTF-8 and embedded NULs.
result(process.exec("sh", { "-c", [[printf '\000\377\200\n'; printf '\301\000\221' >&2; exit 9]] }),
	9, "\0\255\128\n", "\193\0\145")
result(process.exec("cat", {}, { stdio = { stdin = bytes } }), 0, block, "")
result(process.exec("cat", {}, { stdin = block }), 0, block, "")
result(process.exec("cat", {}, { stdin = "alias", stdio = { stdin = block } }), 0, block, "")
result(process.exec("cat", {}, { stdio = { stdin = "" } }), 0, "", "")
local options = { env = { INPUT_MARK = "brûlée" }, cwd = process.cwd, stdio = { stdin = block } }
result(process.exec("sh", { "-c", [[printf '%s+%s' "$1" "$INPUT_MARK"; cat]], "sh", "two words" }, options),
	0, "two words+brûlée" .. block, "")
result(process.exec("printf ok", {}, { shell = true }), 0, "ok", "")
result(process.exec("cat", {}, { stdio = { stdin = data } }), 0, data, "")
result(process.exec("sh", { "-c", "cat >&2" }, { stdio = { stdin = data } }), 0, "", data)
result(process.exec("tee", { "/dev/stderr" }, { stdio = { stdin = data } }), 0, data, data)
-- Preserve a filter's status when it stops reading a long stream early.
result(process.exec("sh", { "-c", "printf done; exit 3" }, { stdio = { stdin = data } }), 3, "done", "")
print("Binary capture passed")
