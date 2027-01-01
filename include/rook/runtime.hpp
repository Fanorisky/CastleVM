#pragma once
#include "rook/heap.hpp"
#include "rook/program.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <exception>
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
    double gcMarkMs = 0, gcCleanupMs = 0;
    double gcMs = 0, resumeMs = 0, awaitMs = 0, httpMs = 0;
};
struct Options {
    // A host can replace the build's default platform for one VM instance.
    using Factory = std::unique_ptr<Platform> (*)(const Options&);
    Factory platformFactory = nullptr;
    bool headless = false, profile = false, debug = false;
    bool debugJson = false; // The debugger talks to an editor instead of a person.
    uint64_t limit = 0, frames = 0;
    // Loop iterations and calls before the program fails, zero for any number. It slows a page
    // down far less than limit. The host can set CvHot::turns again after every frame.
    uint64_t turns = 0;
    // Extensions that pause the page while they wait. A build with Asyncify compiles the
    // functions that lead to them so that they can go on afterwards.
    std::vector<std::string> pausing;
    size_t maxFrames = 4096; // Nested calls before a stack overflow.
    size_t stringBudget = 0; // Total allocated string bytes, zero disables the limit.
    fs::path screenshot, input, assets;
    bool interpret = false; // Never compile to machine code.
    std::string renderer = "auto";
    bool renderStats = false;
    std::vector<std::string> applicationArgs;
    bool trustPlugins = false;
    std::vector<PluginSource> plugins;
};
fs::path defaultAssets(const fs::path& binary);
void parseOptions(Options&, const std::vector<std::string>& args);
void parseOptions(Options&, const std::vector<std::string>& args, bool allowDebug);
// Registers of the interpreter. Frames are contiguous slots in segments that never move.
struct Frame {
    int fn;
    CvSlot* regs;
    int segment;
    std::vector<uint32_t> written{}; // When each register got its value, for the debugger.
};
class Registers {
    std::vector<std::unique_ptr<CvSlot[]>> segments;
    std::vector<size_t> sizes;
    size_t used = 0;
    int current = -1;

  public:
    static constexpr size_t segment = 64 * 1024;
    size_t slots = 0;
    CvSlot* push(size_t count, int& index) {
        if (current < 0 || sizes[current] - used < count) grow(count);
        index = current;
        auto* regs = segments[current].get() + used;
        used += count;
        slots += count;
        return regs;
    }
    void pop(size_t count, const CvSlot* regs, int index) {
        current = index;
        used = size_t(regs - segments[index].get());
        slots -= count;
    }
    void grow(size_t count);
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
    virtual void attach(CvContext*) {}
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
    virtual void call(int function, CvValue self) = 0;
};
std::unique_ptr<Platform> makePlatform(const Options& opts);
std::string display(const CvContext&, CvValue);
CvTag tagFor(const std::string& type);
// CV_RESUMES or CV_CANCELS for a generated task method, otherwise zero.
int taskMethod(const Function&);
} // namespace rook
// A profiled call. The time includes nested calls.
namespace rook {
struct Timing {
    int fn;
    std::chrono::steady_clock::time_point entered;
};
} // namespace rook
struct CvContext : CvHot {
    CvModule module{};
    rook::Options options;
    // One record per active call, of interpreted and compiled code alike.
    std::unique_ptr<CvCall[]> calls;
    // Active frames of the interpreter. Entry initializes every slot.
    std::vector<rook::Frame> stack;
    rook::Registers registers;
    std::vector<std::vector<int>> references; // Registers with references, by function.
    std::vector<std::vector<uint16_t>> layouts; // Fields with references, by class.
    std::vector<rook::Timing> timings;
    rook::Heap heap{this, cells, ends};
    std::vector<rook::HeapObject*> markWork;
    std::deque<rook::TextCell> constants;
    std::vector<void*> constantTable;
    // Frames of WebAssembly code, up to the one that the context names.
    std::unique_ptr<char[]> shadow;
    // Set while compiled code runs, which keeps references on the machine stack.
    const char* stackBase = nullptr;
    std::map<int, rook::Stats> stats;
    std::unordered_map<std::string, rook::Binding, rook::BindingHash, std::equal_to<>> bindings;
    std::vector<const rook::Binding*> externals; // Resolved bindings by index.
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
    size_t stringBytes = 0;
    bool inNative = false;
    std::map<std::string, std::string> pluginRequirements;
    std::shared_ptr<rook::PluginRegistry> plugins;
    // Called on the starting thread. A worker context has a stop flag.
    std::function<std::unique_ptr<rook::Worker>(const rook::Options&)> makeWorker;
    const std::atomic<int>* stopping = nullptr;
    const char* scanFrom = nullptr; // End of the stack that a collection reads, if known.
    CvValue pinned = cv_void(); // An extra GC root.
    // The virtual machine that runs this context, for compiled code.
    void* machine = nullptr;
    std::exception_ptr failure; // Thrown through compiled code.
    CvContext();
    CvContext(const CvContext&) = delete;
    // Adopt a module with its string constants, and prepare the call records.
    void load(const CvModule&, const CvText* strings, size_t count);
    int depth() const { return calls ? int(top - calls.get()) + 1 : 0; }
    const CvSite& site(int record) const { return module.sites[calls[record].site]; }
    // Returns memory for a cell, after a collection when one is due.
    void* cell(size_t bytes, bool owner = false) {
        if (options.profile) ++metrics.allocations;
        if (!inNative && heap.full()) [[unlikely]] collect();
        return heap.take(bytes, owner);
    }
    void collect(const CvValue* arguments = nullptr, size_t count = 0);
    // Does not look at what earlier calls left on the stack below an address.
    void collectAbove(const char* from);
    // Note where the machine stack of this thread ends before running compiled code on it.
    void enterThread();
    std::string trace() const;
    void finish();
    // Declared last, so that destruction joins the workers first.
    std::shared_ptr<rook::Threads> threads;
};
