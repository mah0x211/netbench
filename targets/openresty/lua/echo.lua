-- Echo netbench messages on the downstream connection, one at a time: read
-- the 16-byte header, then the payload it announces, and send both back with
-- one call. receive() takes a message from what an earlier read left in the
-- socket's buffer before it reads again.
local byte = string.byte

local MAGIC = { 0x4e, 0x45, 0x54, 0x42 } -- "NETB", big-endian 0x4e455442
local MAX_PAYLOAD = 65536

local sock, err = ngx.req.socket()
if not sock then
    ngx.log(ngx.ERR, "netbench: no downstream socket: ", err)
    return
end

local response = { nil, nil }

while true do
    local header = sock:receive(16)
    if not header then
        return
    end
    local m1, m2, m3, m4, l1, l2, l3, l4 = byte(header, 1, 8)
    if m1 ~= MAGIC[1] or m2 ~= MAGIC[2] or m3 ~= MAGIC[3] or
        m4 ~= MAGIC[4] then
        return
    end
    local len = ((l1 * 256 + l2) * 256 + l3) * 256 + l4
    if len > MAX_PAYLOAD then
        return
    end

    local payload = ""
    if len > 0 then
        payload = sock:receive(len)
        if not payload then
            return
        end
    end

    response[1] = header
    response[2] = payload
    if not sock:send(response) then
        return
    end
end
