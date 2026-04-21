#pragma once
#include "rook/castle.h"
#include "rook/program.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rook {
struct Platform;
struct Network;
struct Threads;
struct ProcessRegistry;
struct RegexCache;
struct Streams;
struct PluginRegistry;
struct PluginSource {
    std::string name, version;
    fs::path library;
    RookPluginEntryV1 entry = nullptr;
};
struct RuntimeMetrics {
    uint64_t allocations = 0, collections = 0, reclaimed = 0;
    uint64_t resumes = 0, awaits = 0, cancelled = 0, queuePeak = 0;
    uint64_t httpCompleted = 0, httpErrors = 0;
    uint64_t workers = 0, messages = 0;
    double gcMs = 0, resumeMs = 0, awaitMs = 0, httpMs = 0;
};
struct Options {
    // A host can replace the build's default platform for one VM instance.
    using Factory = std::unique_ptr<Platform> (*)(const Options&);
    Factory platformFactory = nullptr;
    bool headless = false, profile = false, debug = false;
    uint64_t limit = 0, frames = 0;
    size_t maxFrames = 4096; // Nested calls before a stack overflow.
    size_t stringBudget = 0; // Total allocated string bytes, zero disables the limit.
    fs::path screenshot, input, assets;
    std::string renderer = "auto";
    bool renderStats = false;
    std::vector<std::string> applicationArgs;
    bool trustPlugins = false;
    std::vector<PluginSource> plugins;
};
fs::path defaultAssets(const fs::path& binary);
void parseOptions(Options&, const std::vector<std::string>& args);
void parseOptions(Options&, const std::vector<std::string>& args, bool allowDebug);
struct HeapObject {
    bool marked = false;
    int cls = -1;
    std::string text;
    std::vector<uint8_t> bytes;
    std::vector<CvValue> values;
};
struct LocalBuffer {
    std::unique_ptr<unsigned char[]> storage;
    size_t bytes = 0;
};
struct Frame {
    int fn;
    Loc loc;
    std::unique_ptr<CvValue[]> regs;
    std::chrono::steady_clock::time_point entered;
    LocalBuffer buffer{};
    std::vector<LocalBuffer> moreBuffers{};
};
// Keep two blocks per size so a nested call can use the same register
// count as its caller without displacing it. Round larger blocks up to
// bound the cache to 5,312 slots per context.
struct RegisterCache {
    static constexpr size_t exact = 32, step = 16, limit = 256;
    static constexpr size_t index(size_t count) {
        return count <= exact ? count : exact + (count - exact + step - 1) / step;
    }
    using Block = std::unique_ptr<CvValue[]>;
    struct Pair {
        Block first, second;
    };
    std::array<Pair, exact + (limit - exact) / step + 1> blocks{};
    Block take(size_t count) {
        if (count <= limit) {
            auto& pair = blocks[index(count)];
            if (pair.first) return std::move(pair.first);
            if (pair.second) return std::move(pair.second);
            if (count > exact) count = exact + (index(count) - exact) * step;
        }
        return std::make_unique_for_overwrite<CvValue[]>(count);
    }
    void put(size_t count, Block& block) {
        if (count > limit) return;
        auto& pair = blocks[index(count)];
        if (!pair.first)
            pair.first = std::move(block);
        else if (!pair.second)
            pair.second = std::move(block);
    }
};
struct Stats {
    uint64_t calls = 0, instructions = 0;
    double seconds = 0;
};
struct Binding {
    CvNative callback;
    void* data;
};
// Calls supply a borrowed C string. Keep owning keys on registration, but
// look up even long extension names without allocating a temporary string.
struct BindingHash {
    using is_transparent = void;
    size_t operator()(std::string_view name) const noexcept {
        return std::hash<std::string_view>{}(name);
    }
};
struct Platform {
    virtual ~Platform() = default;
    virtual CvValue call(CvBuiltin op, const CvValue* args) = 0;
    // An initialized platform can provide named extensions to bytecode.
    // Explicit bindings registered by the host always take precedence.
    virtual CvNative resolve(std::string_view) { return nullptr; }
    virtual const void* capability(std::string_view, uint32_t) { return nullptr; }
    virtual void finish() = 0;
};
// Runs one call of the same module on another thread, in a context of its own.
struct Worker {
    virtual ~Worker() = default;
    virtual CvContext& context() = 0;
    virtual void call(int function, const CvValue* args) = 0;
};
std::unique_ptr<Platform> makePlatform(const Options& opts);
std::string display(const CvContext&, CvValue);
CvTag tagFor(const std::string& type);
} // namespace rook
struct CvContext {
    CvModule module{};
    rook::Options options;
    std::vector<rook::Frame> stack;
    // Only active frames are GC roots. Entry initializes every live slot.
    rook::RegisterCache registerCache;
    std::vector<CvValue> scratch;
    std::vector<std::unique_ptr<rook::HeapObject>> heap;
    // Unreachable objects never participate in tracing or heapSize(). Allocation
    // reuses or frees a few at a time, which keeps the pause of a collection short.
    std::vector<std::unique_ptr<rook::HeapObject>> garbage;
    std::vector<rook::HeapObject*> markWork;
    std::map<int, rook::Stats> stats;
    std::unordered_map<std::string, rook::Binding, rook::BindingHash, std::equal_to<>> bindings;
    std::unique_ptr<rook::Platform> platform;
    std::shared_ptr<rook::ProcessRegistry> processes;
    std::shared_ptr<rook::Network> network;
    std::shared_ptr<rook::Streams> streams;
    std::shared_ptr<rook::RegexCache> regexes;
    rook::RuntimeMetrics metrics;
    std::unordered_map<rook::HeapObject*, std::chrono::steady_clock::time_point> suspended;
    std::unordered_map<rook::HeapObject*, std::chrono::steady_clock::time_point> awaiting;
    bool waitingForIO = false;
    uint64_t ticks = 0, rng = 1;
    size_t threshold = 256, slots = 0;
    // Text and byte data allocated since the last collection.
    size_t freshBytes = 0, byteThreshold = 32 * 1024 * 1024;
    const char* stackLimit = nullptr;
    size_t stringBytes = 0;
    bool inNative = false;
    std::map<std::string, std::string> pluginRequirements;
    std::shared_ptr<rook::PluginRegistry> plugins;
    // Called on the starting thread. A worker context has a stop flag.
    std::function<std::unique_ptr<rook::Worker>(const rook::Options&)> makeWorker;
    const std::atomic<int>* stopping = nullptr;
    CvValue pinned = cv_void(); // An extra GC root.
    bool stackFits(size_t frames, size_t registers) const {
        const size_t limit = options.maxFrames;
        return frames <= limit && stack.size() <= limit - frames && registers <= 4194304 &&
               slots <= 4194304 - registers;
    }
    bool canEnter(int fn) const { return stackFits(1, module.functions[fn].registers); }
    void tick(rook::Loc at) {
        auto& frame = stack.back();
        frame.loc = at;
        ++ticks;
        if (options.limit && ticks > options.limit) [[unlikely]]
            throw std::runtime_error("instruction limit exceeded");
        if (options.profile) [[unlikely]]
            ++stats[frame.fn].instructions;
    }
    bool needsCollection() const {
        return heap.size() >= threshold || freshBytes >= byteThreshold;
    }
    CvValue allocate(CvTag);
    void collect(const CvValue* arguments = nullptr, size_t count = 0);
    std::string trace() const;
    void finish();
    // Declared last, so that destruction joins the workers first.
    std::shared_ptr<rook::Threads> threads;
};
