#include "memory.hpp"
#ifdef _WIN32
#include <windows.h>
#elif defined(__unix__) && !defined(__EMSCRIPTEN__)
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

namespace rook::jit {
#ifdef _WIN32
Memory::Memory(size_t bytes) {
    const HANDLE file =
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE | SEC_COMMIT, 0,
                           DWORD(bytes), nullptr);
    if (!file) return;
    auto* x = MapViewOfFile(file, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, bytes);
    auto* w = MapViewOfFile(file, FILE_MAP_WRITE, 0, 0, bytes);
    CloseHandle(file);
    if (!x || !w) {
        if (x) UnmapViewOfFile(x);
        if (w) UnmapViewOfFile(w);
        return;
    }
    run = static_cast<uint8_t*>(x);
    edit = static_cast<uint8_t*>(w);
    size = bytes;
}
Memory::~Memory() {
    if (!run) return;
    UnmapViewOfFile(run);
    UnmapViewOfFile(edit);
}
void Memory::flush(const uint8_t* from, size_t bytes) {
    FlushInstructionCache(GetCurrentProcess(), from, bytes);
}
#elif defined(__unix__) && !defined(__EMSCRIPTEN__)
Memory::Memory(size_t bytes) {
#if defined(__linux__) && defined(SYS_memfd_create)
    const int file = int(syscall(SYS_memfd_create, "rook-code", 1u));
    if (file >= 0) {
        void *x = MAP_FAILED, *w = MAP_FAILED;
        if (!ftruncate(file, off_t(bytes))) {
            x = mmap(nullptr, bytes, PROT_READ | PROT_EXEC, MAP_SHARED, file, 0);
            w = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
        }
        close(file);
        if (x != MAP_FAILED && w != MAP_FAILED) {
            run = static_cast<uint8_t*>(x);
            edit = static_cast<uint8_t*>(w);
            size = bytes;
            return;
        }
        if (x != MAP_FAILED) munmap(x, bytes);
        if (w != MAP_FAILED) munmap(w, bytes);
    }
#endif
    // Systems without shared anonymous files.
    void* both = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (both == MAP_FAILED) return;
    run = edit = static_cast<uint8_t*>(both);
    size = bytes;
}
Memory::~Memory() {
    if (!run) return;
    munmap(run, size);
    if (edit != run) munmap(edit, size);
}
void Memory::flush([[maybe_unused]] const uint8_t* from, [[maybe_unused]] size_t bytes) {
    __builtin___clear_cache(reinterpret_cast<char*>(const_cast<uint8_t*>(from)),
                            reinterpret_cast<char*>(const_cast<uint8_t*>(from + bytes)));
}
#else
Memory::Memory(size_t) {}
Memory::~Memory() = default;
void Memory::flush(const uint8_t*, size_t) {}
#endif
} // namespace rook::jit
