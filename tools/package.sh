#!/usr/bin/env bash
set -euo pipefail
build=$(realpath "${1:-build}")
dest=$(realpath -m "${2:-dist}")
cd "$(dirname "$0")/.."
version=$("$build/castlevm" --version | awk '{print $2}')
name="castlevm-$version"
sdk="$name-linux-$(uname -m)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$dest"
cmake --install "$build" --prefix "$tmp/$sdk" --strip
mkdir "$tmp/$name"
files=(.clang-format .editorconfig .gitignore .github CMakeLists.txt README.md CHANGELOG.md LICENSE SECURITY.md cmake docs examples include src tests tools)
if [[ -e .git ]] && command -v git >/dev/null; then
    git ls-files --cached --others --exclude-standard -z -- "${files[@]}" | tar -cf - --no-recursion --null -T - | tar -C "$tmp/$name" -xf -
else
    tar --exclude=out --exclude='*.rbc' -cf - "${files[@]}" | tar -C "$tmp/$name" -xf -
fi
cp -R "$tmp/$name"/{examples,docs,src,tests,CHANGELOG.md,LICENSE,SECURITY.md} "$tmp/$sdk/"
mkdir -p "$tmp/$sdk/cmake/vendor"
cp cmake/vendor/README.md "$tmp/$sdk/cmake/vendor/"
cp README.md "$tmp/$sdk/BUILD.md"
cat > "$tmp/$sdk/README.md" <<'DOC'
# CastleVM for Linux

Run these commands from the extracted directory to build a C host and generate a sample program.

```sh
bin/castlevm --version
cmake -S examples -B build -DCMAKE_PREFIX_PATH="$PWD"
cmake --build build
build/castle_assemble build/hello.rbc
bin/castlevm build/hello.rbc
build/castle_host build/hello.rbc
```

The two executions print `Hello from CastleVM!`. For game bytecode, use the [Castrel Engine SDK](https://github.com/Fanorisky/CastrelEngine). See the [runtime reference](docs/runtime.md) for the bytecode layout and the [source build guide](BUILD.md) to rebuild CastleVM from its source archive.
DOC
tar -C "$tmp" -czf "$dest/$sdk.tar.gz" "$sdk"
tar -C "$tmp" -czf "$dest/$name-source.tar.gz" "$name"
(cd "$dest" && sha256sum "$sdk.tar.gz" "$name-source.tar.gz" > "$name-SHA256SUMS.txt")
