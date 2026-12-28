-- End-to-end test for native @lune/process.create (ChildProcess).
local process = require("@lune/process")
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

-- 1. stdin:write (string + buffer), stdin:close, stdout:read(chunk), stdout:readToEnd, status
local c1 = process.create("cat")
c1.stdin:write("hello ")
c1.stdin:write(buffer.fromstring("world!"))
c1.stdin:close()
local chunk = c1.stdout:read(5)
local rest = c1.stdout:readToEnd()
local eof = c1.stdout:read(5)
local st1 = c1:status()
local st1_again = c1:status()
check(chunk == "hello", "stdout:read(5)")
check(rest == " world!", "stdout:readToEnd()")
check(eof == nil, "stdout:read at EOF returns nil")
check(st1.ok == true and st1.code == 0, "status() ok=true code=0")
check(st1_again.ok == true and st1_again.code == 0, "status() idempotent")
check(c1.stderr:readToEnd() == "", "empty stderr")

-- 2. Binary bytes (embedded NUL and invalid UTF-8) through stdin/stdout/stderr
local raw = buffer.create(256)
for i = 0, 255 do
	buffer.writeu8(raw, i, i)
end
local rawStr = buffer.tostring(raw)
local c2 = process.create("sh", { "-c", "cat; printf '\\000\\377\\200' >&2; exit 7" })
c2.stdin:write(raw)
c2.stdin:close()
local binOut = c2.stdout:readToEnd()
local binErr = c2.stderr:readToEnd()
local st2 = c2:status()
check(binOut == rawStr, "binary stdout roundtrip")
check(binErr == "\0\255\128", "binary stderr roundtrip")
check(st2.ok == false and st2.code == 7, "non-zero exit status")

-- 3. Default read() with no chunkSize
local c3 = process.create("printf", { "abcdef" })
local r1 = c3.stdout:read()
local r2 = c3.stdout:read()
local st3 = c3:status()
check(r1 == "abcdef", "stdout:read() default chunk")
check(r2 == nil, "stdout:read() second call EOF")
check(st3.ok == true and st3.code == 0, "printf status")

-- 4. kill() terminates long-running child
local c4 = process.create("sleep", { "30" })
c4:kill()
local st4 = c4:status()
check(st4.ok == false and st4.code == 9, "kill() yields ok=false code=9")

-- 5. env, cwd, shell, stdio options
local c5 = process.create("sh", { "-c", "printf '%s|%s' \"$MY_FLAG\" \"$(pwd -P)\"" }, {
	env = { MY_FLAG = "native-blood" },
	cwd = "/tmp",
})
local out5 = c5.stdout:readToEnd()
local st5 = c5:status()
check(st5.ok == true and string.find(out5, "native-blood|", 1, true) == 1, "env + cwd passed")

local c6 = process.create("printf shell-ok", {}, { shell = true })
check(c6.stdout:readToEnd() == "shell-ok" and c6:status().ok == true, "shell = true")

local c7 = process.create("true", {}, { stdio = "none" })
check(c7.stdout:read() == nil and c7:status().ok == true, "stdio = 'none'")

local c8 = process.create("sh", { "-c", "echo only-err >&2" }, {
	stdio = { stdin = "none", stdout = "none", stderr = "default" },
})
check(c8.stderr:readToEnd() == "only-err\n" and c8:status().ok == true, "stdio table mix")

print(string.format("process.create tests: %d passed, %d failed", passed, failed))
if failed > 0 then
	process.exit(1)
end
