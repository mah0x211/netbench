#!/bin/sh
# Start the Go server. GOMAXPROCS, the number of threads that may run Go code
# at once, is the number of workers; the runtime's own threads still run.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
case "${1:?usage: run.sh <variant>}" in
std) ;;
*) echo "run.sh: unknown variant '$1'" >&2; exit 2 ;;
esac
server="$root/build/targets/go/server"
if [ ! -x "$server" ]; then
    echo "run.sh: the Go server is not built: $server" >&2
    exit 2
fi
workers=${NETBENCH_WORKERS:-1}
case "$workers" in
'' | *[!0-9]*) workers=0 ;;
esac
if [ "${#workers}" -gt 4 ] || [ "$workers" -lt 1 ] || [ "$workers" -gt 1024 ]; then
    echo "run.sh: NETBENCH_WORKERS must be an integer from 1 to 1024" >&2
    exit 2
fi
export GOMAXPROCS="$workers"
exec "$server"
