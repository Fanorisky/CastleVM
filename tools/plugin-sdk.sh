#!/usr/bin/env bash
# The SDK is portable source. Build a separate library for each target ABI.
set -euo pipefail
dest=$(realpath -m "${1:-dist}")
cd "$(dirname "$0")/.."
name=rook-plugin-sdk-1.0.0-rc.1
mkdir -p "$dest"
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
mkdir -p "$temp/$name"/{include/rook,lib/cmake/RookPlugin}
cp include/rook/plugin.h "$temp/$name/include/rook/"
cp cmake/RookPluginConfig.cmake "$temp/$name/lib/cmake/RookPlugin/"
cp docs/plugins.md "$temp/$name/README.md"
cp LICENSE "$temp/$name/"
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -C "$temp" -czf "$dest/$name.tar.gz" "$name"
(cd "$dest" && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256")
