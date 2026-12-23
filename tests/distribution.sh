#!/usr/bin/env bash
# Exercise the installed CMake targets from a relocated, unpacked SDK.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
build=$(realpath "$1")
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
"$root/tools/package.sh" "$build" "$temp/release files"
cd "$temp/release files"
sha256sum --check ./*-SHA256SUMS.txt
name="castlevm-$("$build/castlevm" --version | awk '{print $2}')"
sdk="$name-linux-$(uname -m)"
tar -xzf "$sdk.tar.gz"
tar -xzf "$name-source.tar.gz"
cmp "$name/CHANGELOG.md" "$sdk/CHANGELOG.md"
test -s "$name/LICENSE"
test -s "$name/SECURITY.md"
cmp "$name/LICENSE" "$sdk/LICENSE"
cmp "$name/SECURITY.md" "$sdk/SECURITY.md"
cmp "$name/cmake/vendor/README.md" "$sdk/cmake/vendor/README.md"
test -s "$sdk/share/licenses/CastleVM/MbedTLS.txt"
test -s "$sdk/share/licenses/CastleVM/llhttp.txt"
test -f "$name/CMakeLists.txt"
test -x "$name/tools/package.sh"
mv "$sdk" "$temp/relocated sdk"
cd "$temp/relocated sdk"
test "$(bin/castlevm --version)" = "$("$build/castlevm" --version)"
cmake -S examples -B build -DCMAKE_PREFIX_PATH="$PWD"
cmake --build build
build/castle_assemble build/hello.rbc
test "$(bin/castlevm build/hello.rbc)" = 'Hello from CastleVM!'
test "$(build/castle_host build/hello.rbc)" = 'Hello from CastleVM!'
if ldd bin/castlevm build/castle_host | grep -Ei 'lib(SDL|png)'; then
    echo "The standalone VM and C host must not depend on a graphics library" >&2
    exit 1
fi
