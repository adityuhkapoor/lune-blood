-- End-to-end test for native pure-Blood HTTP/1.1 client, net.serve, and ws:// net.socket.
local net = require("@lune/net")
local process = require("@lune/process")
local stdio = require("@lune/stdio")
local task = require("@lune/task")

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

local server = net.serve(0, {
	address = "127.0.0.1",
	handleRequest = function(req)
		if req.method == "GET" and req.path == "/hello" then
			local who = req.query.name or "world"
			return "hello " .. who
		elseif req.method == "POST" and req.path == "/echo" then
			return {
				status = 201,
				headers = {
					["Content-Type"] = "application/json",
					["X-Echo-Header"] = req.headers["x-custom"] or "",
				},
				body = req.body,
			}
		elseif req.method == "GET" and req.path == "/delayed" then
			task.wait(0.01)
			return {
				status = 200,
				headers = { ["Content-Type"] = "text/plain" },
				body = "delayed-ok",
			}
		end
		return { status = 404, body = "not found" }
	end,
	handleWebSocket = function(ws)
		while true do
			local msg = ws.next()
			if msg == nil then
				break
			end
			if msg == "close-me" then
				ws.close(1000)
				break
			elseif string.sub(msg, 1, 4) == "BIN:" then
				ws.send(string.sub(msg, 5), true)
			else
				ws.send("echo:" .. msg)
			end
		end
	end,
})

check(server.ip == "127.0.0.1", "server.ip")
check(type(server.port) == "number" and server.port > 0, "server.port ephemeral")
check(server.stopped == false, "server.stopped initially false")

local base = "http://127.0.0.1:" .. tostring(server.port)

-- 1. GET with query string
local rGet = net.request(base .. "/hello?name=blood")
check(rGet.ok == true and rGet.statusCode == 200, "GET status 200")
check(rGet.body == "hello blood", "GET body + query param")

-- 2. POST with custom header and JSON body
local payload = net.jsonEncode({ kind = "ping", count = 3 })
local rPost = net.request({
	url = base .. "/echo",
	method = "POST",
	headers = {
		["Content-Type"] = "application/json",
		["X-Custom"] = "phase2b",
	},
	body = payload,
})
check(rPost.ok == true and rPost.statusCode == 201, "POST status 201")
check(rPost.body == payload, "POST echo body")
check(rPost.headers["X-Echo-Header"] == "phase2b", "POST echoed custom header")

-- 3. Yielding handler (task.wait inside handleRequest)
local rDelay = net.request(base .. "/delayed")
check(rDelay.ok == true and rDelay.body == "delayed-ok", "yielding handleRequest")

-- 4. 404 route
local r404 = net.request(base .. "/missing")
check(r404.ok == false and r404.statusCode == 404 and r404.body == "not found", "404 response")

-- 5. WebSocket upgrade + bidirectional text & binary echo + close
local ws = net.socket("ws://127.0.0.1:" .. tostring(server.port) .. "/ws")
check(ws ~= nil, "net.socket ws:// connected")

ws.send("hello-ws")
local reply1 = ws.next()
check(reply1 == "echo:hello-ws", "ws text echo")

-- Binary payload containing NUL and high bytes
local binPayload = "\0\1\2\127\128\255BIN"
ws.send("BIN:" .. binPayload, true)
local reply2 = ws.next()
check(reply2 == binPayload, "ws binary echo with NUL/high bytes")

-- Larger (>125 bytes) 16-bit extended length payload
local bigMsg = string.rep("0123456789ABCDEF", 20) -- 320 bytes
ws.send(bigMsg)
local reply3 = ws.next()
check(reply3 == "echo:" .. bigMsg, "ws 16-bit extended length frame echo")

-- Server-initiated close with code 1000
ws.send("close-me")
local reply4 = ws.next()
check(reply4 == nil, "ws.next returns nil after close")
check(ws.closeCode == 1000, "ws.closeCode == 1000")

-- 6. Clean server stop
server.stop()
check(server.stopped == true, "server.stopped after stop()")
server.stop() -- idempotent
check(server.stopped == true, "server.stop idempotent")

print(string.format("lune-blood net serve/socket tests: %d passed, %d failed", passed, failed))
if failed > 0 then
	process.exit(1)
end
