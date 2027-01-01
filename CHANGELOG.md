# Changelog

## Unreleased

## 0.6.0

- C++ hosts can read allocation counts, collection counts and time spent marking and cleaning up with the JIT running. Platform providers receive the context through `Platform::attach`.
- Reuse the collector's work list across collections. Mark records that hold no references without adding them to the list.
- Hosts can call [`Heap::step`](docs/runtime.md#sweeping-between-frames) between frames to release unused string and byte storage and identify blocks of scalar records for faster marking.
- Running another WebAssembly runtime in the same worker no longer reuses slots from the previous runtime's table.

## 0.5.0

- Trust the certificates of Windows and Android in HTTPS and `wss` clients. They needed `SSL_CERT_FILE` or a CA file before. Connections on other systems share the parsed certificates.
- Send HTTP requests of a browser build with `fetch`.
- Talk to a running process with the `StdProcessOpen`, `StdProcessWrite`, `StdProcessRead` and `StdProcessStop` builtins. Stopping it also stops the processes it started.
- The debugger takes breakpoints as `FILE:LINE`, steps out of functions, shows what objects, enums and collections hold, and stops where a program fails. With `--debug --json` an editor drives it, also while the program runs.
- A program gets words on the command line without `--` in front of them, as long as they do not start with a dash.
- Name the right line when `Options::turns` stops an interpreted loop.

## 0.3.0

- Compile functions to machine code on x86-64 (Linux and Windows) and ARM64 (Linux and Android). The [Rook benchmarks](https://github.com/Fanorisky/RookLang/blob/main/benchmarks/RESULTS.md) list its speed. Debugging, profiling, instruction limits and other processors use the interpreter, and `--interpret` selects it.
- Compile programs to WebAssembly when they start in a browser. `Options::turns` limits their loops and calls, and `Options::pausing` names extensions that pause the page.
- Store registers, fields and array elements as untagged 8-byte slots, and allocate objects from blocks of equally sized cells. Blocks without live objects can be reused at once.
- Read numeric arrays in C++ callbacks with `rook::elements<T>()`. `HeapObject` no longer has the members `values`, `text` and `bytes`.
- Remove `cv_add`, `cv_sub`, `cv_mul`, `cv_div`, `cv_mod`, `cv_and`, `cv_or`, `cv_xor`, the shift functions, and the calls that only generated C used from `castle.h`. Generated C now includes `compiled.h`. The plugin ABI and `embed.h` stay the same.
- Always print `nan` for a NaN, whatever its sign.
- Remove the module qualifiers of compiler-generated names from stack traces, profiles, disassembly, reload messages, and `str(object)`. The bytecode format stays the same.

## Plugin SDK 1.0.0

- Publish the native plugin ABI 1.0 and standalone C SDK, checked typed
  resources, per-run state and static or trusted dynamic registration.
  RBC 7 keeps its existing wire format.
- Add plugin-aware entry points for the C embedding API and keep the original
  `CvHost` layout. Validate native arguments through garbage collection.

## 0.2.2 (part of 0.3.0)

- Add builtins for value hashing, text, math, directory listings, file copies, standard input, timers, SHA-256, HMAC, secure random bytes, Base64, and hexadecimal. They need RBC 9. The writer emits RBC 9 and the loader accepts RBC 1 through 9.
- Allow 4,096 nested calls instead of 256, or another number with `Options::maxFrames`. Compiled code also checks the machine stack and reports a stack overflow before it ends. Long traces show the newest 24 and oldest 8 calls.
- Connect to WebSocket servers with the browser's own client on WebAssembly, and yield to the page while a program waits.
- Shorten garbage collection pauses to about a third by freeing unreachable objects during later allocations. Large texts and byte sequences now count toward the next collection, so programs that create many of them use less memory.

## 0.2.1 (part of 0.3.0)

- Run bytecode and compiled Rook on worker threads. Every worker has its own context and heap, and messages between them are copied. Compiled programs register their code with `cv_threads`.
- Start child processes one at a time across threads, so that a child does not inherit another child's pipes.
- Run bytecode 20 to 25% faster on desktop, Android and WebAssembly. Calls stay in one interpreter loop, frequent instruction pairs run together and native functions are looked up once.
- Add bitwise and shift instructions for `Int`. The writer emits RBC 8 and the loader accepts RBC 1 through 8. A shift count outside 0 to 63 raises an error.
- Add builtins for linear-time regular expressions, TCP streams with optional TLS, and WebSocket connections. They need RBC 8.
- Give process-wide unique IDs to network handles, send small packets without delay, and keep a listener open when a peer leaves before being accepted.
- Count `String.length` and `substring` in Unicode scalar values.
- Read environment variables as UTF-8 on Windows, including characters outside the ANSI code page.
- Keep a hot reload that is blocked by an active function or suspended coroutine and retry it at later frames. Rejection messages name the declaration that blocked the reload.

## 0.2.0

- Add nonblocking HTTP/1.1 client and server operations with a pinned mbedTLS backend, bounded message parsing, hostname verification and context-owned handles.
- Add task cancellation cleanup, cooperative process polling, async traces, and aggregate task, I/O and GC metrics. New builtins extend RBC 7 without renumbering the existing IDs.
- Release abandoned HTTP listeners during garbage collection and clean up handles that cannot be returned to the caller.
- Build and test on Linux, macOS with Homebrew GCC, and Windows with MinGW-w64.
- Provide shared application builtins for JSON, UTF-8 text files, paths, environment variables, arguments, and clocks.
- Add verified binary32 arithmetic and the `CV_FLOAT32` host value.
- Add managed `Bytes`, binary file APIs, UTF-8 conversion, and direct process execution.
- Add nonblocking process start and poll operations. The writer emits RBC 7 and the loader accepts RBC 1 through 7.
- Reuse small register blocks and reclaimed object storage within each VM.
- Specialize instruction dispatch and verified copy operations while keeping profiling, debugging and instruction budgets precise.
- Support native frame buffers and stack headroom checks for compiled Rook code.
- Allow platform providers to resolve named extensions and receive renderer settings from the command line.

## 0.1.0

CastleVM runs verified register bytecode on Linux and exposes a runtime for C11 and C++20 hosts.

- Execute, debug, and profile Rook programs through the `castlevm` CLI.
- Read RBC 1, 2, and 3 files and serialize programs as RBC 3.
- Verify register types, control flow, class layouts, and method signatures before execution.
- Bind host functions, configure per-instance platform providers, and track live objects with a mark-and-sweep collector.
- Use `CastleVM::castle` for the interpreter or `CastleVM::castle_runtime` for C generated by Rook.

See the [runtime reference](docs/runtime.md) for the bytecode layout, execution limits, and host API.
