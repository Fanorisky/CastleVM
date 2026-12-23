#pragma once
#include <filesystem>
#include <system_error>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <mach-o/dyld.h>
#else
extern char** environ;
#endif

namespace rook::host {
inline char** environment() {
#if defined(__APPLE__)
    return *_NSGetEnviron();
#else
    return environ;
#endif
}
inline std::filesystem::path executablePath(std::error_code& error) {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) {
        error = std::make_error_code(std::errc::no_such_file_or_directory);
        return {};
    }
    return std::filesystem::canonical(path.c_str(), error);
#else
    return std::filesystem::read_symlink("/proc/self/exe", error);
#endif
}
} // namespace rook::host
