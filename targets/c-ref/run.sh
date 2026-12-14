#!/bin/sh
# Start the reference server variant named by $1 (epoll, kqueue or poll).
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
server="$root/build/targets/c-ref/server-${1:?usage: run.sh <variant>}"
if [ ! -x "$server" ]; then
    echo "run.sh: variant '$1' is not built: $server" >&2
    exit 2
fi
exec "$server"
