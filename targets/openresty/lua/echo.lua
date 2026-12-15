-- Echo netbench messages on the downstream connection with the common echo
-- loop of doc/targets.md: send each complete message in the buffer with one
-- call, then read once, at most the read limit, only when no complete message
-- is left. The cosocket waits inside receiveany and send.
local byte = string.byte
local sub = string.sub

local HDR_LEN = 16
local MAX_PAYLOAD = 65536

local sock, err = ngx.req.socket()
if not sock then
    ngx.log(ngx.ERR, "netbench: no downstream socket: ", err)
    return
end
local RECV_SIZE = tonumber(ngx.var.netbench_recv_size)

local buf = ''
local pos = 1
while true do
    local avail = #buf - pos + 1
    local size
    if avail >= HDR_LEN then
        local m1, m2, m3, m4, l1, l2, l3, l4 = byte(buf, pos, pos + 7)
        if m1 ~= 0x4e or m2 ~= 0x45 or m3 ~= 0x54 or m4 ~= 0x42 then
            return
        end
        local len = ((l1 * 256 + l2) * 256 + l3) * 256 + l4
        if len > MAX_PAYLOAD then
            return
        end
        size = HDR_LEN + len
    end
    if size and avail >= size then
        local n = sock:send(sub(buf, pos, pos + size - 1))
        if n ~= size then
            return
        end
        pos = pos + size
    else
        local s = sock:receiveany(RECV_SIZE)
        if not s then
            return
        elseif pos > #buf then
            buf = s
        else
            buf = sub(buf, pos) .. s
        end
        pos = 1
    end
end
