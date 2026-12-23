#include "rook/embed.h"
#include "rook/vm.hpp"
#include <cstdio>
#include <fstream>
#include <sstream>

namespace {
template <class Read>
int execute(Read read, const CvHost* host, const CvPluginsV1* plugins, int* result, char* error,
            size_t capacity) noexcept {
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
        if (plugins) {
            if (plugins->struct_size < sizeof(*plugins) || plugins->trust_libraries > 1 ||
                plugins->count > 256 || (plugins->count && !plugins->sources))
                throw std::runtime_error("invalid host plugin table");
            opts.trustPlugins = plugins->trust_libraries == 1;
            for (uint32_t i = 0; i < plugins->count; ++i) {
                const auto& source = plugins->sources[i];
                if (!source.name || !*source.name || !source.version || !*source.version)
                    throw std::runtime_error("missing host plugin identity");
                opts.plugins.push_back({source.name, source.version,
                                        source.library ? source.library : "", source.entry});
            }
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
    return cv_run_file_with_plugins(file, host, nullptr, result, error, capacity);
}
int cv_run_file_with_plugins(const char* file, const CvHost* host, const CvPluginsV1* plugins,
                             int* result, char* error, size_t capacity) {
    return execute(
        [&](rook::Options& opts) {
            if (!file) throw std::runtime_error("missing bytecode filename");
            std::ifstream stream(file, std::ios::binary);
            if (!stream) throw std::runtime_error("cannot open bytecode file");
            if (opts.assets.empty()) opts.assets = rook::defaultAssets(file);
            return rook::load(stream);
        },
        host, plugins, result, error, capacity);
}
int cv_run_bytes(const void* bytes, size_t length, const CvHost* host, int* result, char* error,
                 size_t capacity) {
    return cv_run_bytes_with_plugins(bytes, length, host, nullptr, result, error, capacity);
}
int cv_run_bytes_with_plugins(const void* bytes, size_t length, const CvHost* host,
                              const CvPluginsV1* plugins, int* result, char* error,
                              size_t capacity) {
    return execute(
        [&](rook::Options&) {
            if (!bytes || !length) throw std::runtime_error("missing bytecode");
            std::istringstream stream(std::string(static_cast<const char*>(bytes), length));
            return rook::load(stream);
        },
        host, plugins, result, error, capacity);
}
