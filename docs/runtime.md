# CastleVM runtime reference

[Overview](../README.md)

A `rook::Program` contains typed registers, bytecode, and the metadata needed for execution. The [C++ example](../examples/assemble.cpp) builds one directly. The [Rook compiler](https://github.com/Fanorisky/RookLang) lowers source code into the same representation and can also translate it to C11.

## Bytecode formats

| Format | Reader | Writer | Change |
| --- | --- | --- | --- |
| RBC 1 | Yes | No | Register instructions and virtual methods |
| RBC 2 | Yes | No | Interface metadata, contract tables, and `Dispatch` |
| RBC 3 | Yes | No | `Extend` preserves object identity during derived construction |
| RBC 4 | Yes | No | Binary32 literals, conversions, arithmetic, and comparisons |
| RBC 5 | Yes | No | Application standard-library builtins |
| RBC 6 | Yes | No | Managed Bytes values and process/file byte APIs |
| RBC 7 | Yes | No | Task operations, nonblocking process and HTTP I/O, and TLS |
| RBC 8 | Yes | No | Bitwise and shift instructions for `Int`, and builtins for regular expressions, TCP, WebSocket, worker threads, and channels |
| RBC 9 | Yes | Yes | Builtins for hashing, text, math, files, standard input, timers, digests, and encodings |

`rook::load` verifies the input and records the file version in `Program::inputVersion`. The disassembler shows that version. Saving a loaded program writes the latest format and keeps its instructions.

## File layout

The [codec](../src/vm/bytecode.cpp) writes little-endian integers. Table lengths and string byte lengths are unsigned 32-bit integers. Strings contain no trailing terminator or embedded NUL. The header for RBC 9 is `52 42 43 00 09 00 00 00`.

| Section | Contents, in order |
| --- | --- |
| Entry | Signed 32-bit function index |
| Files | Source paths used by diagnostics, which may include absolute build paths |
| Strings | Literal text |
| Classes | Name, base index, field slots, method indices, and, from RBC 2, interface flag and contracts |
| Functions | Name, result type, parameter count, source location, register slots, and code |
| Externals | Function signatures without instruction bodies |

A slot stores a type and name. Arguments occupy the first registers. Instance methods receive `this` in register zero. A source location contains three 32-bit integers for the file index, line, and column. Each instruction has an 8-bit opcode, location, three 32-bit operands, a 64-bit immediate, and a list of argument registers.

The ordinal positions in [program.hpp](../include/rook/program.hpp) and [builtins.inc](../include/rook/builtins.inc) are part of the format. Keep existing IDs stable when adding operations. An `Extend` instruction reads a base instance, appends the fields introduced by its subclass, and returns the same object with the new class ID. A mismatched runtime class stops execution.

## Bitwise instructions

`AndI`, `OrI`, `XorI`, `ShlI`, and `ShrI` read two `Int` registers. `ShrI` keeps the sign bit. A shift count outside 0 to 63 stops execution with an error.

## Floating-point values

`Float` uses IEEE 754 binary64. `Float32` uses binary32. The `Float32` opcode stores the 32-bit bit pattern in the low half of the immediate and requires the upper half to be zero. `WidenF32` converts a binary32 operand to binary64 exactly. The `float32` builtin rounds a binary64 input at the conversion site. Arithmetic instructions for binary32 round their results before the next operation. Both formats trap on division by either signed zero.

A C host reads `CV_FLOAT` from `CvValue.f` and `CV_FLOAT32` from `CvValue.f32`. Return `cv_float32(value)` from a binding declared with a binary32 result. The tags for existing values keep their numeric IDs. Strings, arrays, objects and Bytes are managed references.

## Verification and resource limits

The [verifier](../src/vm/verify.cpp) checks function signatures, class layouts, method tables, register types, branch targets, and definite initialization across reachable control flow. The decoder limits individual tables and accounts for up to 128 MiB of decoded data. These checks do not bound all runtime allocations or the cost of native code. Only run programs and host bindings you trust.

A VM permits 4,096 active frames, or the number in `Options::maxFrames`, and 4,194,304 live register slots across the stack. `--limit N` counts VM instructions. It cannot interrupt a long-running host callback.

## Memory and ownership

Each VM owns its stack, heap, registered callbacks, and optional platform. Registers, object fields, and array elements hold untagged 8-byte slots. The declared types say which slots are references. Arrays of `Float32` and `Bool` use 4 bytes and 1 byte per element.

The mark-and-sweep collector never moves an object. It follows the registers of interpreted frames precisely and scans the machine stack of compiled code conservatively. A number that looks like an address can keep an object alive. Cycles with no remaining roots are reclaimed.

An allocation can trigger a collection in the middle of a frame. The calling thread pauses while the collector traces reachable objects, releases resources owned by unreachable tasks and frees dead large blocks. Calling `collect()` explicitly also runs this work synchronously. Each worker has its own heap.

Small objects come from 64 KiB blocks of equally sized cells. The allocator reuses rows of free cells and skips full blocks. The initial threshold for small cells is 1.5 MiB. Later thresholds depend on how much data survived the last collection. The heap also tracks total allocation and storage outside the cells, including string and byte data. Large arrays have separate backing blocks.

`Bytes` is a managed mutable sequence of 8-bit values. The C ABI exposes its data and size through `cv_bytes_data` and `cv_bytes_size`. The data pointer is read-only and remains valid while the Bytes object is alive.

Compiled functions also use the machine stack. Each call checks the remaining space and raises a stack overflow with 192 KiB to spare. Native programs that are built for WebAssembly stop at 1,024 frames.

Generated native code can reserve an untraced buffer for numeric records in the current frame. Its first reservation is limited to 1 MiB for supported layouts. Further growth copies the initialized records into a larger buffer. Pointers into the old storage become invalid on growth. Returning from the frame releases every buffer it owns.

A closure holds its captured bindings in an object. Mutable captures use shared heap cells. A suspended coroutine keeps the registers needed to resume.

A frame-boundary reload needs matching files, declarations, class layouts and signatures. Any change to these requires a restart. If the changed code belongs to an active function or a suspended coroutine, the VM keeps the new program and retries at later frames, at most every 250 ms. A newer program replaces the waiting one, and a failed compile discards it. A function that never returns, such as the main loop, cannot be replaced while it runs.

### Measuring collection pauses

For a normal JIT run, read these counters on the context's thread. A C++ host can get a read-only `CvContext` through [`vm.context()`](../include/rook/vm.hpp). Sample the counters at two frame boundaries and subtract the earlier values. If two collections ran in that interval, the difference in `gcMs` includes both pauses.

| Counter | What it measures |
| --- | --- |
| `ctx.heap.allocations()` | Managed objects allocated since startup, including reused cells and allocations made inline by compiled code. Excludes backing buffers. |
| `ctx.heap.size()` | Current object count, including objects that have become unreachable since the last collection |
| `ctx.metrics.collections`, `ctx.metrics.reclaimed` | Total collections and objects reclaimed in this context |
| `ctx.metrics.gcMarkMs` | Total milliseconds preparing the heap and tracing reachable objects |
| `ctx.metrics.gcCleanupMs` | Total milliseconds releasing unreachable resources and finishing collections |
| `ctx.metrics.gcMs` | Sum of the two phases in milliseconds |

For individual events, `castlevm program.rbc --profile` uses the interpreter and writes one `Castle GC event` line per collection to stderr. The fields `heap_before`, `heap_after` and `reclaimed` count objects. Use the `pause_ms` values for pause percentiles. The timer stops before writing each line. Inclusive function timings also include logging, nested calls and frame waits.

On completion, `Castle GC end` gives the final heap count and `Castle memory` reports totals for allocations, collections, reclaimed objects and pause time. The `ctx.metrics.allocations` field is specific to profiling. Use `ctx.heap.allocations()` across execution modes.

### Sweeping between frames

An interactive [platform provider](#platform-providers) can use spare time before a frame deadline to release storage owned by dead strings and byte sequences. With a mutable `CvContext& ctx` on its owning thread, call `ctx.heap.step(std::chrono::microseconds(250))` for a 250 µs budget. A zero budget skips the work. The return value is elapsed **milliseconds**. Record it separately from `gcMs`.

The step resumes at the next 64 KiB block. It checks the budget between blocks, so freeing a block's external storage can take it past the deadline. Skipping a step leaves the work for a later step, an allocation or the next collection. Root tracing and resource cleanup still pause the calling thread.

The step also identifies full blocks of records that cannot hold references. At the next collection, the marker checks that an array still points to every cell in order before marking the block as a unit. A missing or reordered entry falls back to individual marking. Reloading the module clears the cached layout information.

## Debugger protocol

`--debug --json` reads one command per line from standard input. Every answer is one line on standard error that starts with the byte `0x1E`, followed by JSON. Other lines belong to the program, which stops before its first line with the reason `start`.

| Command | Action |
| --- | --- |
| `lines 4,12 PATH` | Replace the breakpoints of a file. `lines - PATH` removes them. The answer `lines` has the line where each one landed, zero without code |
| `only DIR` | Steps stay in the files of this folder |
| `c`, `s`, `n`, `o` | Continue, step, step over calls, step out. The answer is `running` |
| `pause` | Stop at the next line of the program |
| `vars N` | Variables of a frame, zero for the newest |
| `open ID FROM` | What a value with an `id` holds, up to 100 items from position `FROM` |
| `q`, or the end of the input | End the program |

`lines`, `only`, `pause` and `q` also work while the program runs. A stop sends `paused` with a `reason` (`start`, `breakpoint`, `step`, `pause` or `error`), a `message` and the `stack`, newest frame first. An `id` is valid until the program goes on. Worker threads do not stop.

## Machine code

The VM compiles each function to machine code when it is first called, on x86-64 under Linux and Windows and on ARM64 under Linux and Android. The compiler builds a graph of typed values from the verified bytecode, inlines calls, removes repeated checks and loads, moves loop invariants, keeps small objects out of the heap when their identity cannot escape, and assigns registers over the whole function. It has no external dependency.

Compiled and interpreted functions share the call records, heap, and error messages, so a stack trace is the same either way. The VM uses the interpreter in these cases:

- `--debug`, `--profile`, `--limit`, or `--interpret`, and the same fields of `rook::Options`
- Apple systems, 32-bit processors, systems that refuse executable memory, and Emscripten builds without `-fwasm-exceptions` or with pthreads
- A function that is too large for the compiler

`VM::compiled()` tells a host which one is in use. The environment variable `ROOK_JIT_LOG=1` prints each compiled function. Programs share machine code between worker threads. A hot reload compiles the new version, and active calls finish in the old one.

### WebAssembly

An Emscripten build with `-fwasm-exceptions` turns the whole program into one WebAssembly module when it starts, which takes a few milliseconds. It shares the memory and the function table of the runtime, so calls between them never pass through JavaScript. References that are live across a call are kept in a second stack in memory, where the collector finds them.

A browser runs a new function with a fast compiler first, and replaces it with an optimized one for later calls only. A loop that keeps running therefore moves to a function of its own, which returns now and then.

Compiled functions can pause the page. The browser suspends them in a build with `-sJSPI`. In a build with `-sASYNCIFY`, functions that lead to `present()`, a sleep, waiting tasks, or an extension that the host lists in `Options::pausing` save their variables when the page takes over, and continue at the same call in a second version of the function. `Options::turns` stops a program after a number of loop iterations and calls, for pages that run unfinished code. It keeps the compiler, unlike `--limit`.

## Worker threads

A context and its heap belong to one thread. `__rook_thread_start` copies its argument and everything reachable from it into a new context, then calls the first method of the object there. When the method returns, `__rook_thread_poll` copies the first field back. The verifier checks the shape of the class. A channel is bound to a managed object, and a copy of that object in another context refers to the same channel. Received messages must have the class the receiver expects.

Workers of a VM share its verified program, which never changes. After a hot reload, running workers finish on the previous program. A worker cannot call host bindings, plugins or the platform, and plugin handles, running worker handles and suspended coroutines cannot be copied. Each worker has its own instruction limit. Profiling covers the main thread and counts workers and messages.

A program can run 256 workers at a time, each with an 8 MiB stack. When a context ends it stops and joins its workers. Bytecode looks for a stop request at least every 20,000 jumps and returns. Compiled code looks on calls, on collections, and in loops that contain a loop or a call. Without thread support, as in WebAssembly builds without pthreads, a worker runs to completion when it starts and an operation that would block raises an error.

## Application options

Pass application arguments to the CLI or a generated native executable. Words without a dash in front go to the program, and so does everything after the standalone `--` separator. The runtime preserves all following strings in `Options::applicationArgs`, including strings that resemble runtime flags. C++ hosts can populate the same field directly.

Application builtins run with the host process's filesystem and environment permissions, and file paths resolve from its working directory. In Rook 0.2, `process.run` returns a lazy task. Its first resume launches the executable without a shell. The child inherits the current working directory and environment. Polling captures stdout and stderr as bytes. Use `process.runBlocking` to drive the task to completion in synchronous code. A process terminated by a signal is reported as `128 + signal number`. Run trusted bytecode.

## C and C++ hosts

Start with [host.c](../examples/host.c) and the [C API](../include/rook/embed.h). Both `cv_run_file` and `cv_run_bytes` create a VM for one invocation. The API returns zero on success. Read the program's exit status from `result` and diagnostics from the error buffer.

1. Zero-initialize `CvHost`. Set the instruction budget and any required asset path.
2. Populate a `CvBinding` for each external function. Keep callback state and the binding array alive for the entire invocation.
3. Check argument counts and tags before reading a `CvValue`. Return the tag specified by the Rook declaration. The host is responsible for the class and element types of composite results.
4. Use `cv_string` to allocate a result string. Copy text returned by `cv_chars` before retaining it in host memory.

For C++, call `rook::load` on a binary stream, construct [rook::VM](../include/rook/vm.hpp), register callbacks with `bind`, and call `run`. Catch `std::exception` for load or execution errors. A callback reads the elements of an array argument with `rook::elements<T>(value)`, where `T` is `int64_t`, `double`, or `float`. See [runtime tests](../tests/runtime.cpp) for an in-memory host and a custom platform.

## Native plugin hosts

The [public plugin ABI](plugins.md) is independent of RBC. From RBC 7, programs use existing external table entries named `$plugin.component.export` and opaque `Handle<component.Kind>` types. The verifier checks these declarations before execution. Older files retain their ordinary external bindings. Every VM run owns a new instance of each registered plugin. Native code has the full privileges of its host.

Use the additional `cv_run_file_with_plugins` or `cv_run_bytes_with_plugins` functions in [embed.h](../include/rook/embed.h) to supply plugin sources without changing `CvHost`. For example, register a linked plugin as follows.

```c
extern const RookPluginDescriptorV1* ROOK_PLUGIN_CALL rook_plugin_sample_v1(void);
CvPluginSourceV1 source = {"sample", "1.0.0", NULL, rook_plugin_sample_v1};
CvPluginsV1 plugins = {sizeof(CvPluginsV1), 0, 1, &source};
int result = 0;
char error[512];
int status = cv_run_file_with_plugins("sample.rbc", NULL, &plugins, &result, error, sizeof error);
```

For a trusted desktop shared library, provide an absolute library path, a null entry and `trust_libraries = 1`. The entire configuration must remain valid until the call returns. As in the original entry points, a nonzero status indicates a host or runtime error and `result` is the separate program return code. C++ hosts use `Options::plugins` and `Options::trustPlugins`. Do not reenter the VM from a plugin.

## Platform providers

A host can set `rook::Options::platformFactory` to a function that returns a new `std::unique_ptr<rook::Platform>`. The first platform call creates the instance and invokes `Platform::attach(CvContext*)` before dispatching the call. A provider can keep this borrowed pointer for [frame measurements](#measuring-collection-pauses) and [sweeping](#sweeping-between-frames). Successful completion invokes `finish()`. The VM releases its platform when the context is destroyed.

After initialization, `Platform::resolve(name)` can provide a `CvNative` for an external declaration. Return `nullptr` for unknown names. The VM caches successful lookups per context. Explicit host bindings take precedence. The callback receives a null user pointer and can access its platform through `ctx->platform`. Validate counts and tags on every call. Native builds link the corresponding `rook_` symbols directly.

The runtime passes `--renderer NAME` and `--render-stats` through to the provider in `Options::renderer` and `Options::renderStats`. The provider selects the backend and defines the diagnostics.

A parent CMake project can supply the default factory for both the interpreter and native runtime by defining `CASTLEVM_PLATFORM_TARGET` and `CASTLEVM_PLATFORM_PACKAGE` before adding this project. The target must implement `rook::makePlatform` from [runtime.hpp](../include/rook/runtime.hpp) and export a matching installed package. [Castrel Engine](https://github.com/Fanorisky/CastrelEngine) provides the SDL3 and PNG implementation.

## Async I/O in RBC 7

The original RBC 7 IDs remain stable. New builtins are appended in
`builtins.inc`. Rebuild the host before running programs compiled with
the new HTTP and cancellation APIs. Earlier bytecode still loads.

A context owns listeners, connections, resolver futures, and process handles.
Only DNS resolution leaves the caller thread. A poll advances a bounded
nonblocking socket operation and returns pending, a completed message, or an
error. The embedded host uses the same scheduler as the native emitter.
Use the same trust store configuration in both environments. TLS verifies
the client connection against the requested hostname and a CA bundle selected
by the application, SSL_CERT_FILE, or a system path. The server loads a PEM
certificate chain and a matching unencrypted key. The TLS implementation
is isolated behind `src/runtime/tls.hpp`.

Call `server.close()` to release a listener and its connections immediately.
If the last managed reference to the listener handle disappears, the next
collection also closes it, even before the first accept. Cancelling a serving
task closes the listener and cancels pending handlers. Cancelling a process
task terminates and reaps its child. The collector also releases I/O owned
by unreachable tasks. A host that retains a handle across allocations must
keep it in a live VM register or a managed object reachable from one.

TCP and WebSocket handles are also closed by the next collection after their
last managed reference disappears. A task owns a client connection only until
it opens, so finishing or cancelling a later task keeps the connection.

With `--profile`, the task report gives inclusive resume count and time,
wall time spent awaiting children, cancellations, and the peak number of
suspended frames. HTTP counts completed client requests and server replies
separately and sums their wall times in milliseconds. The per-function
report includes the async source function in generated resume names.

When a process start, process poll, HTTP, TCP or WebSocket operation returns an error,
`--profile` prints the operation and call stack before delivering the
ordinary error result. Async resume frames show the original function
name and source position. These events omit argument values and message
contents. Without profiling, handled failures do not write to stderr.
