#!/bin/sh
# Fetch the pinned Node.js binary distribution that runs the Node target, so
# that the result does not depend on whichever Node the machine has installed.
set -eu

cd "$(dirname "$0")"

version=v26.15.0

case "$(uname -s)" in
Linux) os=linux ;;
Darwin) os=darwin ;;
*) echo "fetch.sh: unsupported system: $(uname -s)" >&2; exit 1 ;;
esac
case "$(uname -m)" in
x86_64 | amd64) arch=x64 ;;
aarch64 | arm64) arch=arm64 ;;
*) echo "fetch.sh: unsupported machine: $(uname -m)" >&2; exit 1 ;;
esac

# SHA-256 digests from SHASUMS256.txt, whose PGP signature was verified with
# Node release key 5BE8A3F6C8A5C01D106C0AD820B1A390B168D356
# (Antoine du Hamel), listed in the nodejs/node README.
case "$os-$arch" in
linux-x64) sha256=a531f5c08156828506cb0db029ef0ed4c4411482a2961763bcb1408ff2dbc0c0 ;;
linux-arm64) sha256=7fee839b2ac4e5f1ed4cf56c2e484b317e9ca8e06b7829fa10ba465a98251e67 ;;
darwin-x64) sha256=4cb7bb2d4757f21159359588d340a77df31c6055af4948e0891de910474f7f06 ;;
darwin-arm64) sha256=6de622de10ad1bd66a25d6d5d9cef09aafc9b9985a79e83dfa0d52f0c93be406 ;;
esac

distribution=node-$version-$os-$arch
archive=$distribution.tar.gz
stamp="$version $os-$arch"
if [ -f deps/.revision ] && [ "$(cat deps/.revision)" = "$stamp" ] &&
    [ -x deps/node/bin/node ]; then
    # Refresh the stamp so make does not rerun this script.
    touch deps/.revision
    exit 0
fi

mkdir -p deps
tmp=$(mktemp -d deps/fetch.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

curl -fsSL --retry 2 "https://nodejs.org/dist/$version/$archive" -o "$tmp/$archive"
if command -v sha256sum >/dev/null 2>&1; then
    actual=$(sha256sum "$tmp/$archive" | cut -d' ' -f1)
else
    actual=$(shasum -a 256 "$tmp/$archive" | cut -d' ' -f1)
fi
if [ "$actual" != "$sha256" ]; then
    echo "fetch.sh: $archive: SHA-256 mismatch: $actual" >&2
    exit 1
fi
tar -xzf "$tmp/$archive" -C "$tmp"

mv "$tmp/$distribution" "$tmp/node"
printf '%s\n' "$stamp" > "$tmp/.revision"
rm -rf deps/.revision deps/node
mv "$tmp/node" deps/
mv "$tmp/.revision" deps/.revision
