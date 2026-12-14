# netbench protocol

The netbench protocol is a request/response protocol carried over a byte
stream. Every message consists of a 16-byte header followed immediately by its
payload. Header fields are unsigned integers in network byte order (big
endian):

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 4 | `magic` | `0x4e455442` (ASCII `NETB`) |
| 4 | 4 | `payload_length` | Payload size in bytes, from 0 through 65536 inclusive |
| 8 | 8 | `request_id` | Opaque request identifier |

The payload is exactly `payload_length` bytes. Its content and `request_id` are
opaque to the server.

## Server behavior

For each valid request, the server echoes the 16-byte header and payload byte
for byte. Responses preserve request order within each connection.

Servers must handle fragmented reads, coalesced or pipelined requests, and
partial writes. TCP read boundaries are never message boundaries; TLS record
boundaries will not be message boundaries when TLS support is added.

If `magic` is invalid or `payload_length` is greater than 65536, the server
closes the connection without replying to that message.

## Generator payload convention

Servers do not need to implement or inspect this convention. For request ID
`id`, the byte at payload offset `i` is:

```text
((id * 0x9E3779B97F4A7C15) >> 56) + i
```

The multiplication uses wrapping 64-bit unsigned arithmetic. The final value
is truncated to 8 bits.

For `id = 1`, the product is `0x9e3779b97f4a7c15`, so the first four payload
bytes are:

```text
9e 9f a0 a1
```

## Header examples

Header for `payload_length = 0`, `request_id = 0`:

```text
4e 45 54 42 00 00 00 00 00 00 00 00 00 00 00 00
```

Header for `payload_length = 5`, `request_id = 0x0102030405060708`:

```text
4e 45 54 42 00 00 00 05 01 02 03 04 05 06 07 08
```
