#!/bin/sh
# Fetch the pinned HdrHistogram_c sources used by the load generator.
# Only the core histogram (no log encoding) is used, so zlib is not needed.
# HdrHistogram_c is released to the public domain (CC0) and also offered
# under the BSD 2-Clause license; see deps/HdrHistogram_c/LICENSE.txt.
set -eu
cd "$(dirname "$0")/.."

name=HdrHistogram_c
version=0.12.1
revision=30e9ce6ef5dcdc60f9270e1ca03c0966eaaf71d0
dest=deps/$name

if [ -f "$dest/.revision" ] && [ "$(cat "$dest/.revision")" = "$revision" ]; then
    # Refresh the stamp so make does not rerun this script.
    touch "$dest/.revision"
    exit 0
fi

mkdir -p deps
tmp=$(mktemp -d deps/fetch.XXXXXX)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

curl -fsSL --retry 2 \
    "https://codeload.github.com/HdrHistogram/$name/tar.gz/$revision" \
    -o "$tmp/source.tar.gz"
mkdir "$tmp/src"
tar -xzf "$tmp/source.tar.gz" -C "$tmp/src" --strip-components=1

# Keep only the files the core histogram needs, plus the license.
mkdir -p "$tmp/out/include/hdr" "$tmp/out/src"
cp "$tmp/src/LICENSE.txt" "$tmp/out/"
cp "$tmp/src/include/hdr/hdr_histogram.h" "$tmp/out/include/hdr/"
for f in hdr_histogram.c hdr_histogram_internal.h hdr_tests.h hdr_atomic.h hdr_malloc.h; do
    cp "$tmp/src/src/$f" "$tmp/out/src/"
done
printf '%s\n' "$revision" > "$tmp/out/.revision"
printf '%s\n' "$version" > "$tmp/out/.version"

rm -rf "$dest"
mv "$tmp/out" "$dest"
