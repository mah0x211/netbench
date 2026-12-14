#!/bin/sh
# Fetch the pinned Go toolchain used to build the Go target, so that the
# result does not depend on whichever Go the machine has installed.
set -eu
cd "$(dirname "$0")"

version=go1.27.5

case "$(uname -s)" in
Linux) os=linux ;;
Darwin) os=darwin ;;
*) echo "fetch.sh: unsupported system: $(uname -s)" >&2; exit 1 ;;
esac
case "$(uname -m)" in
x86_64 | amd64) arch=amd64 ;;
aarch64 | arm64) arch=arm64 ;;
*) echo "fetch.sh: unsupported machine: $(uname -m)" >&2; exit 1 ;;
esac

# SHA-256 digests published at https://go.dev/dl/
case "$os-$arch" in
linux-amd64) sha256=174b28eaedab04ef98bf14ee72d24122d14f66fcde618c76028b61d9f88fff91 ;;
linux-arm64) sha256=6646f0fca41f88090aef3ebbfc2b93a80b33c329f16f8a140302809eea0ebbdb ;;
darwin-amd64) sha256=830cfc7aa9cac957f03908131bee2a0e0e5d5b22f1596e2b5dcdd8740e1ee597 ;;
darwin-arm64) sha256=fc3e42ad253316ca380b8c79650e5949a2070035240bcba14020400eef19d2b0 ;;
esac

archive=$version.$os-$arch.tar.gz
stamp="$version $os-$arch"
if [ -f deps/.revision ] && [ "$(cat deps/.revision)" = "$stamp" ] &&
    [ -x deps/go/bin/go ]; then
    # Refresh the stamp so make does not rerun this script.
    touch deps/.revision
    exit 0
fi

mkdir -p deps
tmp=$(mktemp -d deps/fetch.XXXXXX)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

curl -fsSL --retry 2 "https://go.dev/dl/$archive" -o "$tmp/$archive"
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

rm -rf deps/go deps/.revision
mv "$tmp/go" deps/go
printf '%s\n' "$stamp" > deps/.revision
