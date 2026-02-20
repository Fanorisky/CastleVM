#pragma once
#include <filesystem>
#include <system_error>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <stdlib.h>
#include <windows.h>
#elif defined(__APPLE__)
#include <crt_externs.h>
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

namespace rook::host {
inline char** environment() {
#if defined(_WIN32)
    return _environ;
#elif defined(__APPLE__)
    return *_NSGetEnviron();
#else
    return environ;
#endif
}
inline std::filesystem::path executablePath(std::error_code& error) {
#if defined(_WIN32)
    std::wstring path(32768, L'\0');
    DWORD size = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!size || size >= path.size()) {
        error = std::make_error_code(std::errc::no_such_file_or_directory);
        return {};
    }
    path.resize(size);
    return std::filesystem::canonical(path, error);
#elif defined(__APPLE__)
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
