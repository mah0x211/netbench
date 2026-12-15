#!/bin/sh
# Fetch the pinned OpenResty source, and the PCRE2 source it is built with, so
# that the build does not depend on the libraries the machine has installed.
set -eu
cd "$(dirname "$0")"

openresty=openresty-1.31.9.1
pcre2=pcre2-10.49
# The digests were taken after verifying each release's PGP signature:
# OpenResty by Yichun Zhang (25451EB088460026195BD62CB550E09EA0E98066), PCRE2
# by Nicholas Wilson (A95536204A3BB489715231282A98E77EB6F24CA8).
openresty_sha256=71d49935bdc186dafc1f4b0a8ba44dba1bf4abc8ca52d4621f2039ec8fdcc95f
pcre2_sha256=929f0b20e62879252a15886b06c89f1edef61a363cbd5826fb041080a5e557ae

stamp="$openresty $pcre2"
if [ -f deps/.revision ] && [ "$(cat deps/.revision)" = "$stamp" ] &&
    [ -x "deps/$openresty/configure" ] && [ -f "deps/$pcre2/configure" ]; then
    # Refresh the stamp so make does not rerun this script.
    touch deps/.revision
    exit 0
fi

mkdir -p deps
tmp=$(mktemp -d deps/fetch.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

# fetch <url> <sha256>: download into $tmp, check the digest and extract.
fetch() {
    archive=$tmp/${1##*/}
    curl -fsSL --retry 2 "$1" -o "$archive"
    if command -v sha256sum >/dev/null 2>&1; then
        actual=$(sha256sum "$archive" | cut -d' ' -f1)
    else
        actual=$(shasum -a 256 "$archive" | cut -d' ' -f1)
    fi
    if [ "$actual" != "$2" ]; then
        echo "fetch.sh: ${1##*/}: SHA-256 mismatch: $actual" >&2
        exit 1
    fi
    tar -xzf "$archive" -C "$tmp"
}
fetch "https://openresty.org/download/$openresty.tar.gz" "$openresty_sha256"
fetch "https://github.com/PCRE2Project/pcre2/releases/download/$pcre2/$pcre2.tar.gz" \
    "$pcre2_sha256"

rm -rf "deps/$openresty" "deps/$pcre2" deps/.revision
mv "$tmp/$openresty" "$tmp/$pcre2" deps/
printf '%s\n' "$stamp" > deps/.revision
