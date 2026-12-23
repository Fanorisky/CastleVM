# Rook native plugin SDK

Plugin SDK 1.0.0 publishes the stable C ABI 1.0. SDK package versions are independent of the compiler, engine and RBC 7. A plugin only needs `include/rook/plugin.h` and a C11 or C++ compiler. Use `find_package(RookPlugin CONFIG REQUIRED)` and link the interface target `RookPlugin::Headers` or add the include directory directly. The runtime supplies the host table at initialization.

## Entry and registration

Define `ROOK_PLUGIN_ENTRY(component)` once in each component. Return an immutable static `RookPluginDescriptorV1` with `ROOK_PLUGIN_HEADER`, an ASCII identifier, numeric major.minor.patch version, functions, paired create/destroy callbacks (both may be null), and optional exact component dependencies. A dynamic library exports `rook_plugin_descriptor_v1`. Defining `ROOK_PLUGIN_STATIC` instead emits `rook_plugin_component_v1` with the identifier substituted. The calling convention is C, explicitly cdecl on Windows. The ABI assumes the platform's default C alignment, pointer width and IEEE binary32/binary64. Rebuild for every OS, architecture, libc and toolchain ABI.

```c
#include <rook/plugin.h>
static int32_t ROOK_PLUGIN_CALL answer(void* instance, const RookPluginValueV1* args,
        uint32_t count, RookPluginValueV1* out, RookPluginErrorV1* error) {
    (void)instance; (void)args; (void)error;
    if (count) return 1;
    out->tag = ROOK_PLUGIN_INT;
    out->value.integer = 42;
    return 0;
}
ROOK_PLUGIN_ENTRY(sample) {
    static const RookPluginFunctionV1 exports[] = {
        ROOK_PLUGIN_FUNCTION("answer", "Int()", answer)
    };
    static const RookPluginDescriptorV1 descriptor = {
        ROOK_PLUGIN_HEADER, "sample", "1.0.0", 1, exports, NULL, NULL, 0, NULL
    };
    return &descriptor;
}
```

A consumer declares `extern plugin "sample" { fn answer() -> Int }`. Build a shared object on Linux with `cc -Iinclude -std=c11 -shared -fPIC sample.c -o sample.so`. To run previously compiled bytecode use `castlevm demo.rbc --trust-plugins --plugin ./sample.so`. Each path must name a regular file. Loading a library can run constructors immediately. Only approve code you trust with the privileges of your process. The bytecode verifier provides no native isolation.

A C++ embedding host adds `{"sample", "1.0.0", {}, rook_plugin_sample_v1}` to `rook::Options::plugins` for a linked entry. For an approved absolute library path supply the path in the third field, omit the entry and set `trustPlugins`. The runtime preflights all declarations and dependencies before creating state. A plugin does not receive the VM, a managed pointer or an allocator from another C runtime.

## Values and calls

Export names are identifiers, with a maximum of 96 ASCII bytes. The compiler records `$plugin.component.name` in the existing external table. Signatures use `Result(Type,Type)` without whitespace. Each parameter and return value has a 32-bit tag, a struct size and the matching union member. At most 64 parameters are allowed. Pass no null values.

| Rook type | Member and lifetime |
| --- | --- |
| Int | integer, signed 64 bits |
| Float / Float32 | floating / floating32, binary64 / binary32 |
| Bool | boolean, 0 or 1 |
| String / Bytes | slice, UTF-8 or arbitrary bytes, up to 16 MiB, embedded zeros preserved |
| Handle&lt;component.Kind&gt; | handle, opaque 64-bit token |
| Void | result only, leave the zeroed tag unchanged |

Argument slices are borrowed for one invocation. The host copies output slices immediately on return. They may alias an input or use plugin storage valid until the next call. A null data pointer is valid only at length zero. Never return a pointer to a stack temporary. Allocate and free plugin storage in the same library. Copy any data needed after a call. No arrays or managed object layouts are exposed.

Callbacks must catch their own exceptions. Return zero for success, otherwise return a nonzero status and optionally write a bounded, NUL-terminated UTF-8 diagnostic to the provided error buffer. The host reports a Rook runtime error, including for malformed results. All callbacks are synchronous and on the runtime thread. No asynchronous completion, reentrancy or worker access to the host table is supported. The capability lookup is available only in a call with an active platform. A missing or incompatible capability returns null.

## Ownership and shutdown

Each run creates a distinct instance. Library code and immutable descriptors may be shared by the OS. Dependencies start before their users in deterministic name order, and stop in reverse. Cycles, duplicate components or exports, wrong versions, missing exports and signature differences are rejected. If create fails with a non-null state, destroy is called on that state before unwinding prior successful instances. Never publish a partially initialized state that cannot be destroyed. The host table remains alive through destroy. No plugin hot unloading occurs during a run. Script reloads must keep the same external signatures.

Call `host->own(context, "Kind", data, release, parent)` once when returning a new handle. Zero indicates failure and leaves ownership with the caller. On success the runtime owns the resource, including when a call fails before returning its handle. Pass parent zero for a root or an existing handle from this component for a child. A reachable child keeps its parent alive. Use `get(context, token, "Kind")` for a borrowed pointer during this invocation. A saved token is weak and cannot keep a resource alive. Operations on a foreign, stale or mistyped handle fail. Do not retain borrowed pointers or tokens across runtime instances.

Use `close(context, token)` for deterministic release. Return values are 0 on success, -1 for invalid access and -2 for a parent with live children. Passing a closed handle from Rook into a new call raises an error. The collector reclaims unreachable resources and teardown releases leftovers, children first, exactly once. Destructors cannot call back into the host.

## Compatibility

Require equal major versions and a host minor at least as new as the required minor. Check `struct_size` before accessing optional host fields. Append-only extensions may grow the host table or descriptor tail. Function entries, dependency entries and value arrays have fixed strides for this major. Changing their layout, tag meanings or ownership rules requires a new major. A change to a component's own API requires a new component version. Declare required component versions in both the package and descriptor.

The runtime accepts at most 256 components, 1024 exports and 256 dependencies per component, and 65536 live resources per instance. A component can transfer one newly owned resource per invocation. A failed transfer leaves the data with the caller. A successful transfer that does not reach the result is cleaned up by the host. Callbacks must not reenter native dispatch.

### Compatibility checks

The [layout test](https://github.com/Fanorisky/CastleVM/blob/plugin-sdk-v1.0.0/tests/plugin_layout.c) checks the public header in C and C++. On the tested targets a value has a 32-bit size, a 32-bit tag and a 16-byte payload at offset 8. The 64-bit host table and descriptor occupy 56 and 80 bytes respectively. On the tested 32-bit Android ARMv7 and WebAssembly targets the sizes are 32 and 44 bytes. Leave the platform's default structure packing in place.

The 1.0 review used the independent [mathx](https://github.com/Fanorisky/rook-mathx), [SQLite](https://github.com/Fanorisky/rook-sqlite) and [Box2D](https://github.com/Fanorisky/rook-box2d) consumers. The desktop matrix covers Linux x86_64 with glibc, Windows x86_64 with MinGW-w64 and macOS ARM64. Castrel exercised static registration in a Chromium WebGL2 session and in Android emulators with RBC and C11. ARM Android APKs ran under translation. This is emulator evidence only. Rebuild and validate on your target devices before shipping.
