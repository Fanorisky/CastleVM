#!/usr/bin/env bash
set -euo pipefail
export PATH=/usr/bin:/bin
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 3
ctest --test-dir build --output-on-failure -j 2
