<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/logo-dark.svg">
    <img src="docs/brand/logo-light.svg" alt="CastleVM" width="460">
  </picture>
</h1>

<p align="center">
  <a href="https://github.com/Fanorisky/CastleVM/actions/workflows/ci.yml"><img src="https://github.com/Fanorisky/CastleVM/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI status"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="MIT license"></a>
</p>

<p align="center">
  <a href="https://fanorisky.github.io/RookLang/">Rook website</a> ·
  <a href="docs/runtime.md">Runtime reference</a> ·
  <a href="docs/plugins.md">Plugin SDK</a> ·
  <a href="examples">Examples</a> ·
  <a href="CHANGELOG.md">Changelog</a>
</p>

CastleVM is the virtual machine and runtime for the [Rook programming language](https://github.com/Fanorisky/RookLang). It runs Rook bytecode (`.rbc`) from the command line or inside your own C11 or C++20 application. The CastleVM toolkit includes:

- **The `castlevm` command**, which runs, debugs, and profiles bytecode
- **The JIT compiler**, which turns verified bytecode into x86-64 or ARM64 machine code, or into WebAssembly in a browser
- **The interpreter**, for debugging, profiling, and other processors
- **A C and C++ API** to embed the VM in another program
- **The runtime library**, shared with native programs compiled by Rook, with garbage collection, async tasks, files, processes, regular expressions, and HTTP, TCP and WebSocket connections with TLS
- **The plugin SDK**, a stable C ABI for native extensions

```c
#include <rook/embed.h>
#include <stdio.h>

int main(void) {
    CvHost host = {0};
    host.instruction_limit = 1000000;
    int result;
    char error[512];
    if (cv_run_file("hello.rbc", &host, &result, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    return result;
}
```

This C program runs a bytecode file with a limit of one million VM instructions. Without a limit, the VM compiles functions to machine code.

## Building CastleVM

You need a C11 and C++20 compiler, CMake 3.20 or newer, and Ninja. The [Mbed TLS and llhttp sources](cmake/vendor/README.md) are included, so the build works offline.

### Build on Linux

On Debian or Ubuntu:

```sh
sudo apt install build-essential cmake ninja-build git
git clone https://github.com/Fanorisky/CastleVM.git
cd CastleVM
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 2
build/examples/castle_assemble build/hello.rbc
build/castlevm build/hello.rbc
```

The last command prints `Hello from CastleVM!`. The [example](examples/assemble.cpp) writes the bytecode through the C++ API, so you don't need the Rook compiler to try the VM.

### Build on macOS and Windows

- **macOS:** install `gcc` and `ninja` with Homebrew. Set `CC` and `CXX` to the versioned Homebrew GCC and G++, then use the same CMake commands.
- **Windows:** use a 64-bit MSYS2 MinGW-w64 shell with the GCC, CMake, and Ninja packages. Executables built this way use the MinGW runtime.

## Run bytecode

| Command | Purpose |
| --- | --- |
| `castlevm --version` | Show the runtime version and highest supported RBC version |
| `castlevm program.rbc` | Execute the entry function |
| `castlevm program.rbc --debug` | Stop before the first source line |
| `castlevm program.rbc --debug --json` | Let an editor [drive the debugger](docs/runtime.md#debugger-protocol) |
| `castlevm program.rbc --profile` | Run in the interpreter and print function counts, inclusive timings and GC events to stderr |
| `castlevm program.rbc --limit 1000000` | Stop after a million VM instructions |
| `castlevm program.rbc --interpret` | Run without the JIT compiler |

To measure pauses with the JIT running, read the [GC counters](docs/runtime.md#measuring-collection-pauses) from your C++ host. An interactive host can also [sweep between frames](docs/runtime.md#sweeping-between-frames).

The loader accepts RBC 1 through 9. The writer emits RBC 9. A successful run returns the integer result of `main`, or zero for a `Void` entry point. Use trusted programs and bindings. A verified program can still consume memory and call native code.

RBC 6 adds managed `Bytes` values for binary files and process output. RBC 7 adds cooperative tasks, asynchronous process polling and HTTP/HTTPS client and server operations. RBC 8 adds bitwise and shift instructions, regular expressions, TCP and WebSocket operations. RBC 9 adds hashing, text, math, timer and digest builtins. Executing child processes or accessing files uses the host process's permissions.

## Embed the VM

Install the headers, static libraries, executable, and CMake package into a local prefix, then build the [C host example](examples/host.c) against it:

```sh
cmake --install build --prefix "$PWD/build/sdk"
cmake -S examples -B build/host -G Ninja -DCMAKE_PREFIX_PATH="$PWD/build/sdk"
cmake --build build/host
build/host/castle_host build/hello.rbc
```

In your own CMake project, enable C++ and link the exported target:

```cmake
find_package(CastleVM 0.5 CONFIG REQUIRED)
target_link_libraries(my_host PRIVATE CastleVM::castle)
```

The [C API](include/rook/embed.h) accepts a file or an in-memory buffer. The [C++ API](include/rook/vm.hpp) adds explicit program loading, per-instance bindings, and hot reload. To link C code generated by Rook, use `CastleVM::castle_runtime` instead.

### Graphics and audio

CastleVM has no SDL or libpng dependency. Programs that call graphics, audio, or input functions need a platform provider. The [Castrel Engine SDK](https://github.com/Fanorisky/CastrelEngine) includes one, and a C++ host can supply its own through `rook::Options::platformFactory`.

## Documentation

- [Runtime reference](docs/runtime.md): bytecode format, verification, memory, hosts, and platform providers
- [Native plugins](docs/plugins.md): the C ABI, value types, and resource ownership
- [C host](examples/host.c): run a bytecode file from C
- [C++ example](examples/assemble.cpp): build a program directly and save it as bytecode

## Ecosystem

- [Rook](https://github.com/Fanorisky/RookLang) is the language and compiler that produce CastleVM bytecode and native executables.
- [Castrel Engine](https://github.com/Fanorisky/CastrelEngine) is a 2D and 3D game engine for Rook that provides graphics, audio, and input on top of CastleVM.

## Contributing

Run the [test suite](tests) with `ctest --test-dir build --output-on-failure`. To test with sanitizers, use a separate build directory:

```sh
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCASTLEVM_SANITIZE=ON
cmake --build build-asan -j 2
ctest --test-dir build-asan --output-on-failure
```

From a Release build, `tools/package.sh build dist` creates the source and Linux SDK archives with a checksum file, and `tools/plugin-sdk.sh dist` creates the plugin SDK.

Report bugs through [GitHub issues](https://github.com/Fanorisky/CastleVM/issues) and vulnerabilities as described in [SECURITY.md](SECURITY.md).

## License

CastleVM is released under the [MIT license](LICENSE). The static runtime includes Mbed TLS 3.6.8 (Apache-2.0) and llhttp 9.5.0 (MIT).
