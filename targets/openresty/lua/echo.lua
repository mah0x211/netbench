-- Echo every byte read on the downstream connection: read once, at most the
-- read limit, and send all of it back before the next read. The cosocket
-- waits inside receiveany and send.
local sock, err = ngx.req.socket()
if not sock then
    ngx.log(ngx.ERR, "netbench: no downstream socket: ", err)
    return
end
local RECV_SIZE = tonumber(ngx.var.netbench_recv_size)

while true do
    local data = sock:receiveany(RECV_SIZE)
    if not data or not sock:send(data) then
        return
    end
end
