#include "rook/embed.h"
#include "rook/vm.hpp"
#include <cstdio>
#include <fstream>
#include <sstream>

namespace {
template <class Read>
int execute(Read read, const CvHost* host, int* result, char* error, size_t capacity) noexcept {
    if (error && capacity) *error = 0;
    if (result) *result = 0;
    try {
        rook::Options opts;
        if (host) {
            opts.limit = host->instruction_limit;
            opts.headless = host->headless != 0;
            opts.frames = host->frames;
            if (host->assets) opts.assets = host->assets;
            if (host->count && !host->bindings) throw std::runtime_error("missing binding table");
        }
        auto program = read(opts);
        rook::VM vm(std::move(program), opts);
        if (host)
            for (size_t i = 0; i < host->count; ++i) {
                auto& b = host->bindings[i];
                if (!b.name) throw std::runtime_error("missing binding name");
                vm.bind(b.name, b.callback, b.user);
            }
        int code = vm.run();
        if (result) *result = code;
        return 0;
    } catch (const std::exception& e) {
        if (error && capacity) std::snprintf(error, capacity, "%s", e.what());
    } catch (...) {
        if (error && capacity) std::snprintf(error, capacity, "unknown native exception");
    }
    return 1;
}
} // namespace
int cv_run_file(const char* file, const CvHost* host, int* result, char* error, size_t capacity) {
    return execute(
        [&](rook::Options& opts) {
            if (!file) throw std::runtime_error("missing bytecode filename");
            std::ifstream stream(file, std::ios::binary);
            if (!stream) throw std::runtime_error("cannot open bytecode file");
            if (opts.assets.empty()) opts.assets = rook::defaultAssets(file);
            return rook::load(stream);
        },
        host, result, error, capacity);
}
int cv_run_bytes(const void* bytes, size_t length, const CvHost* host, int* result, char* error,
                 size_t capacity) {
    return execute(
        [&](rook::Options&) {
            if (!bytes || !length) throw std::runtime_error("missing bytecode");
            std::istringstream stream(std::string(static_cast<const char*>(bytes), length));
            return rook::load(stream);
        },
        host, result, error, capacity);
}
