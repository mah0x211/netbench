#!/bin/sh
# Start OpenResty's stream server. The variant chooses how connections reach
# the workers: shared, the default listening socket shared by all of them, or
# reuseport, a socket of their own for each worker (SO_REUSEPORT).
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
here="$root/targets/openresty"
nginx="$root/build/targets/openresty/nginx/sbin/nginx"

if [ "$#" -ne 1 ]; then
    echo "usage: run.sh <variant>" >&2
    exit 2
fi
case "$1" in
shared) reuseport= ;;
reuseport) reuseport=' reuseport' ;;
*) echo "run.sh: unknown variant '$1'" >&2; exit 2 ;;
esac
if [ ! -x "$nginx" ]; then
    echo "run.sh: OpenResty is not built: $nginx" >&2
    exit 2
fi

# Print $2 if it is an integer from 1 to $3, or fail naming the variable $1.
bounded() {
    case "$2" in
    '' | *[!0-9]*) ;;
    *)
        if [ "${#2}" -le 10 ] && [ "$2" -ge 1 ] && [ "$2" -le "$3" ]; then
            printf '%s\n' "$2"
            return 0
        fi
        ;;
    esac
    echo "run.sh: $1 must be an integer from 1 to $3" >&2
    return 1
}
workers=$(bounded NETBENCH_WORKERS "${NETBENCH_WORKERS:-1}" 1024) || exit 2
recv_size=$(bounded NETBENCH_RECV_SIZE "${NETBENCH_RECV_SIZE:-16384}" \
    1073741824) || exit 2
port=$(bounded NETBENCH_PORT "${NETBENCH_PORT:-}" 65535) || exit 2
# The handler never needs more than one largest message (a 16-byte header
# and 65536 bytes of payload) in its buffer, which every connection allocates.
if [ "$recv_size" -gt 65552 ]; then
    recv_size=65552
fi
host=${NETBENCH_HOST:-127.0.0.1}
case "$host" in
*:*) listen="[$host]:$port" ;;
*) listen="$host:$port" ;;
esac

# nginx writes its pid file here; the configuration is kept per port, so
# that servers on different ports do not share it.
run_dir="$root/build/targets/openresty/run/$port"
rm -rf "$run_dir"
mkdir -p "$run_dir"
# Escape a value for the replacement side of a sed s||| command.
escape() {
    printf '%s\n' "$1" | sed -e 's/[\\|&]/\\&/g'
}
sed -e "s|@WORKERS@|$workers|" \
    -e "s|@RECV_SIZE@|$recv_size|" \
    -e "s|@LISTEN@|$(escape "$listen")|" \
    -e "s|@REUSEPORT@|$reuseport|" \
    -e "s|@RUN_DIR@|$(escape "$run_dir")|" \
    -e "s|@LUA_DIR@|$(escape "$here/lua")|g" \
    "$here/conf/nginx.conf.in" > "$run_dir/nginx.conf"
exec "$nginx" -p "$run_dir" -e stderr -c "$run_dir/nginx.conf"
