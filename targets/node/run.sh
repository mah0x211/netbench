#!/bin/sh
# Start the Node server: a cluster primary that forks NETBENCH_WORKERS workers.
# The variant, rr or shared, chooses how connections reach the workers.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
node="$root/targets/node/deps/node/bin/node"
if [ "$#" -ne 1 ]; then
    echo "usage: run.sh <variant>" >&2
    exit 2
fi
case "$1" in
rr | shared) ;;
*) echo "run.sh: unknown variant '$1'" >&2; exit 2 ;;
esac
if [ ! -x "$node" ]; then
    echo "run.sh: Node is not fetched: $node" >&2
    exit 2
fi
exec "$node" "$root/targets/node/server.js" "$1"
