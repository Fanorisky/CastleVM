#include "values.hpp"
#include "network.hpp"
#include "regex.hpp"
#include "plugin.hpp"
#include "threads.hpp"
#include "rook/plugin_contract.hpp"
#include "rook/host.hpp"
#include <utility>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#if defined(__EMSCRIPTEN__)
#include <emscripten/stack.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

using namespace rook;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
namespace {
using namespace std::string_literals;
using detail::object;
using detail::stringValue;
using detail::textOf;
} // namespace

CvValue rook::detail::stringValue(CvContext* ctx, std::string text) {
    if (ctx->options.stringBudget) {
        if (text.size() > ctx->options.stringBudget - ctx->stringBytes)
            throw std::runtime_error("string allocation budget exceeded");
        ctx->stringBytes += text.size();
    }
    auto* cell = new (ctx->cell(sizeof(TextCell), true)) TextCell{{{CV_TEXT_CELL, 0, 0, 0, 0}}, std::move(text)};
    ctx->heap.charge(cell->text.size());
    CvValue v;
    v.tag = CV_STRING;
    v.obj = cell;
    return v;
}
CvValue rook::detail::handle(CvContext& ctx, HeapObject* parent) {
    CvValue v;
    v.tag = CV_HANDLE;
    ctx.heap.charge(Heap::resource);
    v.obj = new (ctx.cell(sizeof(HandleCell))) HandleCell{{{CV_HANDLE_CELL, 0, 0, 0, 0}}, parent};
    return v;
}
namespace {
const CvClass& classOf(const HeapObject& o) {
    return Heap::of(&o).context->module.classes[o.head.cls];
}
void requireField(const HeapObject& o, int64_t i) {
    if (uint64_t(i) >= uint64_t(classOf(o).count)) cv_bounds_error(i, classOf(o).count);
}
} // namespace
CvValue rook::detail::field(CvValue v, int64_t i) {
    if (v.tag != CV_OBJECT) {
        const auto values = valuesOf(v);
        if (uint64_t(i) >= values.size()) cv_bounds_error(i, int64_t(values.size()));
        return values[size_t(i)];
    }
    auto& o = object(v);
    requireField(o, i);
    return boxed(fields(&o)[i], classOf(o).fields[i]);
}
void rook::detail::setField(CvValue v, int64_t i, CvValue value) {
    if (v.tag != CV_OBJECT) {
        const auto values = valuesOf(v);
        if (uint64_t(i) >= values.size()) cv_bounds_error(i, int64_t(values.size()));
        if (value.tag != arrayOf(v).head.elem) throw std::runtime_error("wrong element type");
        return values.set(size_t(i), value);
    }
    auto& o = object(v);
    requireField(o, i);
    if (value.tag != classOf(o).fields[i]) throw std::runtime_error("wrong field type");
    fields(&o)[i] = slot(value);
}

namespace rook {
CvTag tagFor(const std::string& type) {
    if (type == "Void") return CV_VOID;
    if (type == "Int") return CV_INT;
    if (type == "Float") return CV_FLOAT;
    if (type == "Float32") return CV_FLOAT32;
    if (type == "Bool") return CV_BOOL;
    if (type == "String") return CV_STRING;
    if (type == "Bytes") return CV_BYTES;
    if (plugin::handle(type)) return CV_HANDLE;
    return arrayType(type) ? CV_ARRAY : CV_OBJECT;
}
std::string display(const CvContext& ctx, CvValue v) {
    switch (v.tag) {
    case CV_INT:
        return std::to_string(v.i);
    case CV_FLOAT32:
    case CV_FLOAT: {
        // Compilers disagree about the sign.
        if (std::isnan(v.tag == CV_FLOAT32 ? double(v.f32) : v.f)) return "nan";
        char buffer[128];
        auto result = v.tag == CV_FLOAT32 ? std::to_chars(buffer, buffer + sizeof buffer, v.f32)
                                          : std::to_chars(buffer, buffer + sizeof buffer, v.f);
        return std::string(buffer, result.ptr);
    }
    case CV_BOOL:
        return v.i ? "true" : "false";
    case CV_STRING:
        return textOf(v);
    case CV_BYTES:
        return "<bytes=" + std::to_string(detail::bytesOf(v).size()) + ">";
    case CV_ARRAY:
        return "[length=" + std::to_string(detail::valuesOf(v).size()) + "]";
    case CV_HANDLE:
        return "<handle>";
    case CV_OBJECT:
        return "<" + displayName(ctx.module.classes[object(v).head.cls].name) + ">";
    default:
        return "<void>";
    }
}
fs::path defaultAssets(const fs::path& binary) {
    auto dir = fs::absolute(binary).parent_path();
    if (dir.filename() == "out" && !fs::is_directory(dir / "assets"))
        return dir.parent_path() / "assets";
    return dir / "assets";
}
void parseOptions(Options& o, const std::vector<std::string>& args, bool allowDebug) {
    for (size_t i = 0; i < args.size(); ++i) {
        auto& flag = args[i];
        if (flag == "--") {
            o.applicationArgs.insert(o.applicationArgs.end(), args.begin() + i + 1, args.end());
            break;
        }
        auto arg = [&]() -> const std::string& {
            if (++i >= args.size()) throw std::runtime_error("missing value for " + flag);
            return args[i];
        };
        auto number = [&]() {
            const auto& str = arg();
            uint64_t n;
            auto end = str.data() + str.size();
            auto r = std::from_chars(str.data(), end, n);
            if (r.ec != std::errc{} || r.ptr != end || !n)
                throw std::runtime_error("expected positive integer for " + flag);
            return n;
        };
        if (flag == "--headless")
            o.headless = true;
        else if (allowDebug && flag == "--debug")
            o.debug = true;
        else if (o.debug && flag == "--json")
            o.debugJson = true;
        else if (flag == "--profile")
            o.profile = true;
        else if (flag == "--interpret")
            o.interpret = true;
        else if (flag == "--trust-plugins")
            o.trustPlugins = true;
        else if (flag == "--plugin")
            o.plugins.push_back({{}, {}, fs::absolute(arg())});
        else if (flag == "--renderer")
            o.renderer = arg();
        else if (flag == "--render-stats")
            o.renderStats = true;
        else if (flag == "--limit")
            o.limit = number();
        else if (flag == "--frames")
            o.frames = number();
        else if (flag == "--screenshot")
            o.screenshot = arg();
        else if (flag == "--input")
            o.input = arg();
        else if (flag == "--assets")
            o.assets = arg();
        else if (!flag.starts_with("-"))
            o.applicationArgs.push_back(flag);
        else
            throw std::runtime_error("unknown option: " + flag);
    }
    if (o.headless && !o.frames) o.frames = 1;
}
void parseOptions(Options& o, const std::vector<std::string>& args) {
    parseOptions(o, args, false);
}
std::string displayName(std::string_view text) {
    constexpr std::string_view marker = "$file";
    std::string out;
    while (!text.empty()) {
        auto start = text.find(marker);
        out += text.substr(0, start);
        if (start == text.npos) break;
        text.remove_prefix(start);
        size_t end = marker.size();
        while (end < text.size() && !text.substr(end).starts_with("::") &&
               (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_' ||
                text[end] == '$' || text[end] == ':'))
            ++end;
        if (text.substr(end).starts_with("::")) {
            text.remove_prefix(end + 2);
        } else {
            out += marker;
            text.remove_prefix(marker.size());
        }
    }
    return out;
}
} // namespace rook
namespace rook::detail {
// Frame names preserve the source operation in bytecode and emitted C.
std::string_view taskName(std::string_view name, std::string_view method) {
    constexpr std::string_view marker = "$task$";
    auto pos = name.find(marker);
    if (!name.starts_with("$frame") || pos == name.npos || !name.ends_with(method)) return {};
    name.remove_prefix(pos + marker.size());
    name.remove_suffix(method.size());
    return name;
}
namespace {
HeapObject* taskReceiver(CvContext* ctx, int record, int method) {
    if (ctx->module.functions[ctx->site(record).function].task != method) return nullptr;
    return static_cast<HeapObject*>(ctx->calls[record].self);
}
void releaseTask(CvContext* ctx, HeapObject* task) {
    releaseProcesses(ctx, task);
    releaseHttp(ctx, task);
    if (ctx->streams) releaseStreams(ctx, task);
    ctx->suspended.erase(task);
    ctx->awaiting.erase(task);
}
} // namespace
HeapObject* activeTask(CvContext* ctx) {
    for (int i = ctx->depth(); i-- > 0;)
        if (auto* task = taskReceiver(ctx, i, CV_RESUMES)) return task;
    return nullptr;
}
} // namespace rook::detail

namespace {
#if defined(__SANITIZE_ADDRESS__) || defined(__has_feature)
#define CASTLE_UNCHECKED __attribute__((no_sanitize("address"), noinline))
#else
#define CASTLE_UNCHECKED __attribute__((noinline))
#endif
template <class Visit>
CASTLE_UNCHECKED void scanWords(const char* from, const char* base, Visit&& visit) {
    if (!from) from = static_cast<const char*>(__builtin_frame_address(0));
    auto* word = reinterpret_cast<const uintptr_t*>(uintptr_t(from) & ~(sizeof(uintptr_t) - 1));
    for (; reinterpret_cast<const char*>(word) < base; ++word)
        visit(*word);
}
template <class Visit>
CASTLE_UNCHECKED void scanStack(const char* from, const char* base, Visit&& visit) {
    // Spill registers of the callers, which can hold the only reference to a cell.
    __builtin_unwind_init();
    scanWords(from, base, visit);
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile("");
#endif
}
} // namespace

int rook::taskMethod(const Function& f) {
    if (!f.params || tagFor(f.regs[0].type) != CV_OBJECT) return 0;
    return !detail::taskName(f.name, ".resume").empty()   ? CV_RESUMES
           : !detail::taskName(f.name, ".cancel").empty() ? CV_CANCELS
                                                          : 0;
}
void rook::Registers::grow(size_t count) {
    // Reuse the next segment when it is large enough. Later ones are empty.
    if (size_t(current + 1) < segments.size() && sizes[current + 1] >= count) {
        ++current;
        used = 0;
        return;
    }
    segments.resize(size_t(current + 1));
    sizes.resize(size_t(current + 1));
    const size_t size = std::max(segment, count);
    segments.push_back(std::make_unique_for_overwrite<CvSlot[]>(size));
    sizes.push_back(size);
    ++current;
    used = 0;
}
CvContext::CvContext() : CvHot{} {}
void CvContext::load(const CvModule& next, const CvText* strings, size_t count) {
    heap.forgetLayouts();
    module = next;
    layouts.assign(size_t(module.classCount), {});
    for (int i = 0; i < module.classCount; ++i)
        for (int j = 0; j < module.classes[i].count; ++j)
            if (managed(module.classes[i].fields[j])) layouts[i].push_back(uint16_t(j));
    // Older code keeps the constants it started with.
    constantTable.clear();
    externals.clear();
    externals.reserve(64);
    for (size_t i = 0; i < count; ++i) {
        auto& cell = constants.emplace_back(
            TextCell{{{CV_TEXT_CELL, 0, 0, Heap::constant, 0}}, {strings[i].text, strings[i].size}});
        constantTable.push_back(&cell);
    }
    this->strings = constantTable.data();
    if (calls) return;
    calls = std::make_unique<CvCall[]>(options.maxFrames + 1);
    top = calls.get() - 1;
    limit = calls.get() + options.maxFrames;
    static constexpr int running = 0;
    stop = &running;
}
void CvContext::collect(const CvValue* arguments, size_t count) {
    detail::checkStopped(*this);
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    const size_t before = heap.size();
    auto& work = markWork;
    work.clear();
    heap.begin();
    auto mark = [&](void* cell) {
        auto* o = static_cast<HeapObject*>(cell);
        if (!o || !heap.mark(o)) return;
        // Text, bytes and scalar records have no outgoing references. A large array
        // of positions used to fill the work list just to pop them all again.
        if (o->head.kind == CV_OBJECT_CELL) {
            if (layouts[o->head.cls].empty()) return;
        } else if (o->head.kind == CV_TEXT_CELL || o->head.kind == CV_BYTES_CELL)
            return;
        work.push_back(o);
    };
    // Any word on the machine stack can hide a reference, also into the middle of a cell.
    auto guess = [&](uintptr_t word) {
        mark(heap.find(word));
    };
    for (auto& frame : stack)
        for (int i : references[frame.fn])
            mark(frame.regs[i].obj);
    if (managed(pinned.tag)) mark(pinned.obj);
    for (size_t i = 0; i < count; ++i)
        if (managed(arguments[i].tag)) mark(arguments[i].obj);
    if (stackBase) scanStack(scanFrom, stackBase, guess);
    if (shadow) scanWords(shadow.get(), static_cast<const char*>(frame), guess);
    while (!work.empty()) {
        auto* o = work.back();
        work.pop_back();
        switch (o->head.kind) {
        case CV_OBJECT_CELL: {
            auto* slots = fields(o);
            for (int i : layouts[o->head.cls])
                mark(slots[i].obj);
            break;
        }
        case CV_ARRAY_CELL: {
            auto* array = reinterpret_cast<CvArray*>(o);
            if (!array->data) break;
            heap.mark(reinterpret_cast<HeapObject*>(static_cast<CvHeader*>(array->data) - 1));
            if (!managed(o->head.elem)) break;
            auto* items = static_cast<CvSlot*>(array->data);
            const size_t n = size_t(array->length);
            for (size_t i = 0; i < n;) {
                if (o->head.elem == CV_OBJECT && n - i >= 8 &&
                    uintptr_t(items[i].obj) % Heap::blockSize == Heap::header) {
                    if (auto count = heap.markRun(items + i, n - i)) {
                        i += count;
                        continue;
                    }
                }
                mark(items[i++].obj);
            }
            break;
        }
        case CV_HANDLE_CELL:
            mark(static_cast<HandleCell*>(o)->parent);
            break;
        case CV_BUFFER_CELL:
            // Compiled code can hold on to the elements without their array.
            if (managed(o->head.elem)) {
                auto [data, words] = heap.words(o);
                for (size_t i = 0; i < words; ++i) guess(data[i]);
            }
            break;
        default:
            break;
        }
    }
    const auto marked = Clock::now();
    // Sweep each weak registry once, while all marks are still readable.
    if (processes) detail::releaseProcesses(this, nullptr);
    if (network) detail::releaseHttp(this, nullptr);
    if (streams) detail::releaseStreams(this, nullptr);
    if (plugins) detail::collectPlugins(*this);
    if (threads) detail::releaseThreads(this);
    auto expired = [&](const auto& item) { return item.first && !heap.marked(item.first); };
    if (!suspended.empty()) std::erase_if(suspended, expired);
    if (!awaiting.empty()) std::erase_if(awaiting, expired);
    heap.finish();
    const size_t after = heap.size();
    // Keep scratch space for the next pass, but give it back when a scene unloads.
    constexpr size_t maxPointers = 8 * 1024 * 1024 / sizeof(HeapObject*);
    if (work.capacity() > maxPointers || (work.capacity() > 4096 && after < work.capacity() / 4))
        std::vector<HeapObject*>().swap(work);
    using Millis = std::chrono::duration<double, std::milli>;
    const auto finished = Clock::now();
    const double pauseMs = Millis(finished - started).count();
    ++metrics.collections;
    metrics.gcMs += pauseMs;
    metrics.gcMarkMs += Millis(marked - started).count();
    metrics.gcCleanupMs += Millis(finished - marked).count();
    metrics.reclaimed += before - after;
    if (options.profile) {
        std::cerr << "Castle GC event: heap_before=" << before << " heap_after=" << after
                  << " reclaimed=" << before - after << " pause_ms=" << pauseMs << '\n';
    }
}
std::string CvContext::trace() const {
    std::ostringstream out;
    constexpr size_t newest = 24, oldest = 8;
    const size_t active = size_t(depth());
    for (size_t shown = 0; shown < active; ++shown) {
        if (shown == newest && active > newest + oldest) {
            out << "\n  ... " << active - newest - oldest << " more calls";
            shown = active - oldest;
        }
        const auto& l = site(int(active - 1 - shown));
        const std::string_view name = module.functions[l.function].name;
        auto operation = detail::taskName(name, ".resume");
        out << "\n  at ";
        if (!operation.empty()) out << "async " << displayName(operation);
        else out << displayName(name);
        out << " (" << module.files[l.file] << ":" << l.line << ":" << l.column << ")";
    }
    return out.str();
}
void CvContext::finish() {
    if (platform)
        platform->finish();
    else if (!options.screenshot.empty())
        throw std::runtime_error("no window to capture");
    if (!options.profile) return;
    std::cerr << "Castle profile: " << ticks << " instructions\n";
    std::cerr << "Castle GC end: heap_live=" << heap.size() << '\n';
    std::cerr << "Castle memory: allocations=" << metrics.allocations
              << " collections=" << metrics.collections << " reclaimed=" << metrics.reclaimed
              << " pause_ms=" << metrics.gcMs << '\n';
    std::cerr << "Castle tasks: resumes=" << metrics.resumes << " resume_ms=" << metrics.resumeMs
              << " awaits=" << metrics.awaits << " await_ms=" << metrics.awaitMs
              << " cancelled=" << metrics.cancelled << " queue_peak=" << metrics.queuePeak << '\n';
    std::cerr << "Castle HTTP: completed=" << metrics.httpCompleted << " errors=" << metrics.httpErrors
              << " latency_ms=" << metrics.httpMs << '\n';
    if (metrics.workers || metrics.messages)
        std::cerr << "Castle threads: started=" << metrics.workers
                  << " messages=" << metrics.messages << '\n';
    std::cerr << "calls\tinstructions\tinclusive ms\tfunction\n";
    for (auto& [id, s] : stats)
        std::cerr << s.calls << "\t" << s.instructions << "\t" << s.seconds * 1000 << "\t"
                  << displayName(module.functions[id].name) << "\n";
}
namespace {
// Compiled code also uses the machine stack. Keep room for the runtime, a native
// callback and error handling below its end.
constexpr size_t stackReserve = 192 * 1024;

// The lowest usable address of the current thread's stack, or null when unknown.
const char* findStackLimit() {
    char* low = nullptr;
#if defined(__EMSCRIPTEN__)
    low = reinterpret_cast<char*>(emscripten_stack_get_end());
#elif defined(_WIN32)
    // The whole reserved stack is one allocation.
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(&region, &region, sizeof region))
        low = static_cast<char*>(region.AllocationBase);
#elif defined(__APPLE__)
    const auto self = pthread_self();
    low = static_cast<char*>(pthread_get_stackaddr_np(self)) - pthread_get_stacksize_np(self);
#elif defined(__linux__)
    pthread_attr_t attributes;
    if (!pthread_getattr_np(pthread_self(), &attributes)) {
        void* address = nullptr;
        size_t size = 0;
        if (!pthread_attr_getstack(&attributes, &address, &size))
            low = static_cast<char*>(address);
        pthread_attr_destroy(&attributes);
    }
#endif
    return low ? low + stackReserve : nullptr;
}
} // namespace
// GCC writes wrong unwind data for Windows when a function that saves vector registers asks
// for its frame address, so callers must not take this in.
__attribute__((noinline)) void CvContext::enterThread() {
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    const char* low = findStackLimit();
    // Keep shallow calls possible on a small stack.
    if (low && here - (low - stackReserve) < ptrdiff_t(2 * stackReserve))
        low -= stackReserve - std::max<ptrdiff_t>(here - (low - stackReserve), 0) / 4;
    stackLimit = low;
    stackBase = here;
#if defined(__EMSCRIPTEN__)
    // The engine keeps its own call stack, which it does not report.
    limit = calls.get() + std::min<size_t>(options.maxFrames, 1024);
#endif
}
void cv_tick(CvContext* ctx, CvCall* call, uint32_t site) {
    call->site = site;
    ctx->top = call;
    ++ctx->ticks;
    if (ctx->options.limit && ctx->ticks > ctx->options.limit) [[unlikely]]
        throw std::runtime_error("instruction limit exceeded");
    if (ctx->options.profile) ++ctx->stats[ctx->module.sites[site].function].instructions;
}
void cv_profile_enter(CvContext* ctx, CvCall* call, int function) {
    if (!ctx->options.profile) return;
    ctx->timings.push_back({function, std::chrono::steady_clock::now()});
    ++ctx->stats[function].calls;
    if (ctx->module.functions[function].task == CV_RESUMES) {
        ++ctx->metrics.resumes;
        ctx->suspended.erase(static_cast<HeapObject*>(call->self));
    }
}
void cv_profile_leave(CvContext* ctx, CvCall* call, int suspended) {
    if (!ctx->options.profile) return;
    const auto now = std::chrono::steady_clock::now();
    const auto [function, entered] = ctx->timings.back();
    ctx->timings.pop_back();
    const double elapsed = std::chrono::duration<double>(now - entered).count();
    ctx->stats[function].seconds += elapsed;
    if (ctx->module.functions[function].task != CV_RESUMES) return;
    ctx->metrics.resumeMs += elapsed * 1000;
    if (suspended) {
        ctx->suspended.emplace(static_cast<HeapObject*>(call->self), now);
        ctx->metrics.queuePeak =
            std::max<uint64_t>(ctx->metrics.queuePeak, ctx->suspended.size());
    }
}
void* cv_cell(CvContext* ctx, size_t bytes) {
    return ctx->cell(bytes);
}
CvArray* cv_new_array(CvContext* ctx, int tag, int64_t n) {
    auto* array = static_cast<CvArray*>(ctx->cell(sizeof(CvArray)));
    // The heap never collects by itself, so the array needs no root yet.
    void* data = n ? ctx->heap.takeBuffer(size_t(n) * elementSize(tag), tag) : nullptr;
    *array = {{CV_ARRAY_CELL, 0, uint8_t(tag), 0, 0}, CvLength(n), data, CvLength(n)};
    return array;
}
void cv_grow(CvContext* ctx, CvArray* array, int tag) {
    if (!array->length) array->head.elem = uint8_t(tag);
    if (!ctx->inNative && ctx->heap.full()) ctx->collect();
    const size_t size = elementSize(array->head.elem);
    const int64_t capacity = std::max<int64_t>(4, int64_t(array->length) * 2);
    if (uint64_t(capacity) > uint64_t(PTRDIFF_MAX) / 16 / size)
        throw std::runtime_error("array capacity exceeded");
    void* data = ctx->heap.takeBuffer(size_t(capacity) * size, array->head.elem);
    if (array->length) std::memcpy(data, array->data, size_t(array->length) * size);
    ctx->heap.discard(array->data);
    array->data = data;
    array->capacity = CvLength(capacity);
}
void* cv_grow_buffer(CvContext* ctx, void* previous, int64_t* capacity, size_t stride,
                     int64_t hint) {
    if (!capacity || !stride) throw std::runtime_error("invalid local buffer");
    // Bound the first reservation even when the loop limit is supplied by
    // untrusted input. Large buffers grow only as their elements are produced.
    const size_t maximum = std::min<uint64_t>(INT64_MAX, PTRDIFF_MAX / 2 / stride);
    const size_t old = previous ? size_t(*capacity) : 0;
    if (old >= maximum) throw std::runtime_error("array capacity exceeded");
    const size_t initial = std::max(size_t(1), size_t(1024 * 1024) / stride);
    const size_t count = old ? (old > maximum / 2 ? maximum : old * 2)
                             : std::min<uint64_t>(hint > 0 ? hint : 1, initial);
    if (!ctx->inNative && ctx->heap.full()) ctx->collect();
    void* storage = ctx->heap.takeBuffer(count * stride, CV_VOID);
    if (previous) {
        std::memcpy(storage, previous, old * stride);
        ctx->heap.discard(previous);
    }
    *capacity = int64_t(count);
    return storage;
}
void cv_remove_at(CvArray* array, int64_t i) {
    if (uint64_t(i) >= uint64_t(array->length)) cv_bounds_error(i, array->length);
    const size_t size = elementSize(array->head.elem);
    auto* data = static_cast<char*>(array->data);
    --array->length;
    std::memmove(data + size_t(i) * size, data + size_t(i + 1) * size,
                 size_t(array->length - i) * size);
}
int cv_same_text(const void* a, const void* b) {
    return a == b || static_cast<const TextCell*>(a)->text == static_cast<const TextCell*>(b)->text;
}
int cv_same_bytes(const void* a, const void* b) {
    return a == b ||
           static_cast<const BytesCell*>(a)->bytes == static_cast<const BytesCell*>(b)->bytes;
}
int64_t cv_text_length(void* text) {
    auto& cell = *static_cast<TextCell*>(text);
    if (cell.length < 0) cell.length = detail::utf8Count(cell.text);
    return cell.length;
}
int64_t cv_bytes_length(const void* bytes) {
    return int64_t(static_cast<const BytesCell*>(bytes)->bytes.size());
}
void* cv_join(CvContext* ctx, void* a, void* b) {
    const auto& left = static_cast<TextCell*>(a)->text;
    const auto& right = static_cast<TextCell*>(b)->text;
    std::string text;
    text.reserve(left.size() + right.size());
    text += left;
    text += right;
    return stringValue(ctx, std::move(text)).obj;
}
int cv_find_method(CvContext* c, const void* receiver, int signature) {
    const auto* table = c->module.classes[static_cast<const CvHeader*>(receiver)->cls].dispatch;
    for (; *table >= 0; table += 2)
        if (*table == signature) return table[1];
    throw std::runtime_error("missing interface implementation");
}
CvValue cv_string(CvContext* c, const char* s) {
    return stringValue(c, s);
}
CvValue cv_bytes(CvContext* c, size_t size, const uint8_t* data) {
    if (size && !data) throw std::runtime_error("missing byte data");
    std::vector<uint8_t> copy(data, data + size);
    CvValue value;
    value.tag = CV_BYTES;
    value.obj = new (c->cell(sizeof(BytesCell), true)) BytesCell{{{CV_BYTES_CELL, 0, 0, 0, 0}}, std::move(copy)};
    c->heap.charge(size);
    return value;
}
const uint8_t* cv_bytes_data(CvValue value) {
    return detail::bytesOf(value).data();
}
size_t cv_bytes_size(CvValue value) {
    return detail::bytesOf(value).size();
}
const char* cv_chars(CvValue v) {
    return textOf(v).c_str();
}
CvValue cv_array(CvContext* c, int n, const CvValue* args) {
    const int tag = n ? args[0].tag : CV_VOID;
    for (int i = 0; i < n; ++i)
        if (args[i].tag != tag || tag == CV_VOID) throw std::runtime_error("mixed array elements");
    CvValue v;
    v.tag = CV_ARRAY;
    v.obj = cv_new_array(c, tag, n);
    const Elements values(detail::arrayOf(v));
    for (int i = 0; i < n; ++i)
        values.set(size_t(i), args[i]);
    return v;
}
CvValue cv_new(CvContext* c, int cls, int n, const CvValue* args) {
    if (cls < 0 || cls >= c->module.classCount || n != c->module.classes[cls].count)
        throw std::runtime_error("invalid object layout");
    const auto& layout = c->module.classes[cls];
    for (int i = 0; i < n; ++i)
        if (args[i].tag != layout.fields[i]) throw std::runtime_error("wrong field type");
    auto* o = static_cast<HeapObject*>(
        c->cell(sizeof(CvHeader) + size_t(std::max(layout.reserve, 1)) * sizeof(CvSlot)));
    o->head = {CV_OBJECT_CELL, 0, 0, 0, cls};
    for (int i = 0; i < n; ++i)
        fields(o)[i] = slot(args[i]);
    CvValue v;
    v.tag = CV_OBJECT;
    v.obj = o;
    return v;
}
void cv_bounds_error(int64_t index, int64_t length) {
    throw std::runtime_error("index " + std::to_string(index) + " out of bounds for length " +
                             std::to_string(length));
}
void cv_pop_error() {
    throw std::runtime_error("pop from empty array");
}
void cv_division_error(int remainder) {
    throw std::runtime_error(remainder ? "remainder by zero" : "division by zero");
}
void cv_layout_error() {
    throw std::runtime_error("constructor base class mismatch");
}
void cv_shift_error(int64_t count) {
    throw std::runtime_error("shift count " + std::to_string(count) + " is outside 0 to 63");
}
void cv_overflow(CvContext* ctx, CvCall* call) {
    ctx->top = call - 1;
    throw std::runtime_error("stack overflow");
}
CvValue cv_get(CvValue obj, int64_t i) {
    return detail::field(obj, i);
}
void cv_set(CvValue obj, int64_t i, CvValue v) {
    detail::setField(obj, i, v);
}
CvValue cv_length(CvValue v) {
    return cv_int(v.tag == CV_STRING  ? cv_text_length(&object(v))
                  : v.tag == CV_BYTES ? cv_bytes_length(&object(v))
                                      : int64_t(detail::arrayOf(v).length));
}
void cv_push(CvValue v, CvValue item) {
    auto& array = detail::arrayOf(v);
    if (array.length && item.tag != array.head.elem) throw std::runtime_error("wrong element type");
    if (array.length == array.capacity || (!array.length && item.tag != array.head.elem)) {
        array.capacity = array.length;
        cv_grow(Heap::of(&object(v)).context, &array, item.tag);
    }
    Elements(array).set(size_t(array.length++), item);
}
CvValue cv_pop(CvValue v) {
    auto& array = detail::arrayOf(v);
    if (!array.length) cv_pop_error();
    --array.length;
    return Elements(array)[size_t(array.length)];
}
void cv_remove(CvValue v, int64_t i) {
    cv_remove_at(&detail::arrayOf(v), i);
}
void cv_clear(CvValue v) {
    detail::arrayOf(v).length = 0;
}
CvValue cv_concat(CvContext* c, CvValue a, CvValue b) {
    return stringValue(c, textOf(a) + textOf(b));
}
CvValue cv_equal(CvValue a, CvValue b) {
    if (a.tag != b.tag) return cv_bool(0);
    switch (a.tag) {
    case CV_FLOAT:
        return cv_bool(a.f == b.f);
    case CV_FLOAT32:
        return cv_bool(a.f32 == b.f32);
    case CV_STRING:
        return cv_bool(textOf(a) == textOf(b));
    case CV_BYTES:
        return cv_bool(detail::bytesOf(a) == detail::bytesOf(b));
    case CV_ARRAY:
    case CV_OBJECT:
    case CV_HANDLE:
        return cv_bool(a.obj == b.obj);
    default:
        return cv_bool(a.i == b.i);
    }
}
const Binding& rook::detail::binding(CvContext* c, const char* name) {
    if (c->stopping)
        throw std::runtime_error("native functions need the main thread: "s + name);
    auto it = c->bindings.find(name);
    if (it == c->bindings.end() && c->platform) {
        if (auto callback = c->platform->resolve(name))
            it = c->bindings.emplace(name, Binding{callback, nullptr}).first;
    }
    if (it == c->bindings.end()) throw std::runtime_error("unbound native function: "s + name);
    return it->second;
}
CvValue rook::detail::invoke(CvContext* c, const Binding& source, const char* name, CvTag result,
                             const CvValue* args, int count) {
    const auto target = source;
    if (c->inNative && c->plugins && std::string_view(name).starts_with(plugin::prefix))
        throw std::runtime_error("cannot reenter a plugin from a native callback");
    struct Restore {
        CvContext* ctx;
        bool previous;
        ~Restore() { ctx->inNative = previous; }
    } restore{c, c->inNative};
    c->inNative = true;
    auto v = target.callback(c, args, count, target.data);
    if (v.tag != result) throw std::runtime_error("bad native return type: "s + name);
    return v;
}
CvValue cv_external(CvContext* c, int index, const char* name, CvTag result, const CvValue* args,
                    int count) {
    if (size_t(index) >= c->externals.size()) c->externals.resize(size_t(index) + 1);
    auto& target = c->externals[size_t(index)];
    if (!target) target = &detail::binding(c, name);
    if (!c->plugins) {
        struct Restore {
            CvContext* ctx;
            bool previous;
            ~Restore() { ctx->inNative = previous; }
        } restore{c, std::exchange(c->inNative, true)};
        const auto v = target->callback(c, args, count, target->data);
        if (v.tag == result) [[likely]]
            return v;
        throw std::runtime_error("bad native return type: "s + name);
    }
    return detail::invoke(c, *target, name, result, args, count);
}
void CvContext::collectAbove(const char* from) {
    struct Restore {
        CvContext* ctx;
        const char* previous;
        ~Restore() { ctx->scanFrom = previous; }
    } restore{this, scanFrom};
    scanFrom = from;
    collect();
}
namespace {
CASTLE_UNCHECKED void collectBelow(CvContext* c) {
    c->collectAbove(static_cast<const char*>(__builtin_frame_address(0)));
}
} // namespace
void cv_wipe(void) {
    volatile uintptr_t words[64];
    for (auto& word : words) word = 0;
}
CASTLE_UNCHECKED void cv_collect(CvContext* c) {
    // This frame holds the registers of the callers.
    __builtin_unwind_init();
    collectBelow(c);
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile("");
#endif
}
CvValue cv_builtin(CvContext* c, int op, const CvValue* a) {
    switch (op) {
    case CV_Print:
        if (c->threads) {
            static std::mutex output;
            std::lock_guard lock(output);
            std::cout << display(*c, a[0]) << '\n';
        } else
            std::cout << display(*c, a[0]) << '\n';
        break;
    case CV_Str:
        return stringValue(c, display(*c, a[0]));
    case CV_ToInt:
        if (!std::isfinite(a[0].f) || a[0].f < -0x1p63 || a[0].f >= 0x1p63)
            throw std::runtime_error("Float outside Int range");
        return cv_int(int64_t(a[0].f));
    case CV_ToFloat:
        return cv_float(double(a[0].i));
    case CV_ToFloat32:
        return cv_float32(cv_narrow(a[0].f));
    case CV_Assert:
        if (!a[0].i) throw std::runtime_error("assertion failed: " + textOf(a[1]));
        break;
    case CV_Sqrt:
        return cv_float(std::sqrt(a[0].f));
    case CV_Sin:
        return cv_float(std::sin(a[0].f));
    case CV_Cos:
        return cv_float(std::cos(a[0].f));
    case CV_Atan2:
        return cv_float(std::atan2(a[0].f, a[1].f));
    case CV_Pow:
        return cv_float(std::pow(a[0].f, a[1].f));
    case CV_Floor:
        return cv_float(std::floor(a[0].f));
    case CV_Ceil:
        return cv_float(std::ceil(a[0].f));
    case CV_Abs:
        return cv_float(std::abs(a[0].f));
    case CV_Min:
        return cv_float(std::min(a[0].f, a[1].f));
    case CV_Max:
        return cv_float(std::max(a[0].f, a[1].f));
    case CV_Clamp:
        if (!(a[1].f <= a[2].f)) throw std::runtime_error("invalid clamp range");
        return cv_float(std::clamp(a[0].f, a[1].f, a[2].f));
    case CV_Seed:
        c->rng = uint64_t(a[0].i);
        break;
    case CV_Random:
        c->rng = c->rng * 6364136223846793005ULL + 1442695040888963407ULL;
        return cv_float(double(c->rng >> 11) * 0x1p-53);
    case CV_Substring: {
        auto& text = textOf(a[0]);
        if (a[1].i < 0 || a[2].i < 0 || a[1].i > INT64_MAX - a[2].i)
            throw std::runtime_error("substring out of bounds");
        if (detail::textCell(a[0]).length == int64_t(text.size())) {
            if (a[1].i + a[2].i > int64_t(text.size()))
                throw std::runtime_error("substring out of bounds");
            return stringValue(c, text.substr(size_t(a[1].i), size_t(a[2].i)));
        }
        size_t start = detail::utf8Offset(text, a[1].i);
        size_t end = detail::utf8Offset(text, a[2].i, start);
        return stringValue(c, text.substr(start, end - start));
    }
    case CV_StdTaskAwait:
        if (c->options.profile) {
            auto* task = detail::activeTask(c);
            if (a[0].i) {
                ++c->metrics.awaits;
                c->awaiting[task] = std::chrono::steady_clock::now();
            } else if (auto item = c->awaiting.find(task); item != c->awaiting.end()) {
                c->metrics.awaitMs += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - item->second).count();
                c->awaiting.erase(item);
            }
        }
        break;
    case CV_StdTaskCancel:
        if (c->depth()) {
            if (auto* task = detail::taskReceiver(c, c->depth() - 1, CV_CANCELS)) {
                detail::releaseTask(c, task);
                if (c->options.profile) ++c->metrics.cancelled;
            }
        }
        break;
    case CV_StdTaskIdle:
        if (c->waitingForIO) {
            c->waitingForIO = false;
            detail::waitForEvent(*c);
        }
        break;
    case CV_Collect:
        cv_collect(c);
        break;
    case CV_HeapSize:
        return cv_int(c->heap.size());
    default:
        const bool stream = op >= CV_StdTcpConnect && op <= CV_StdWsSend;
        const bool process = op >= CV_StdProcessOpen && op <= CV_StdProcessStop;
        if (stream || process || (op >= CV_StdProcessStart && op <= CV_StdHttpClose)) {
            // Handles that nothing refers to keep their connection until a collection.
            switch (op) {
            case CV_StdProcessStart:
            case CV_StdProcessOpen:
            case CV_StdHttpStart:
            case CV_StdHttpListen:
            case CV_StdTcpConnect:
            case CV_StdTcpListen:
            case CV_StdWsConnect:
                c->heap.charge(Heap::resource);
                break;
            default:
                break;
            }
            auto reply = stream ? detail::streamBuiltin(c, CvBuiltin(op), a)
                         : process || op < CV_StdHttpStart
                             ? detail::processBuiltin(c, CvBuiltin(op), a)
                             : detail::httpBuiltin(c, CvBuiltin(op), a);
            // A transport failure is a handled Result. Capture the calling task
            // before returning it, without printing URLs, argv or other payloads.
            if (c->options.profile && reply.tag == CV_ARRAY &&
                textOf(detail::field(reply, 0)) == "error") {
                const char* name = process                 ? "process"
                                   : op >= CV_StdWsConnect ? "WebSocket"
                                   : stream                 ? "TCP"
                                   : op >= CV_StdHttpStart ? "HTTP"
                                                           : "process";
                std::cerr << "Castle async error: " << name << c->trace() << '\n';
            }
            return reply;
        }
        if (op >= CV_StdRegexCompile && op <= CV_StdRegexReplace)
            return detail::regexBuiltin(c, CvBuiltin(op), a);
        if (op >= CV_StdArgs && op <= CV_StdBytesFromRawString)
            return detail::applicationBuiltin(c, CvBuiltin(op), a);
        if (op >= CV_StdHash && op <= CV_StdHexDecode)
            return detail::libraryBuiltin(c, CvBuiltin(op), a);
        if (op >= CV_StdThreadCores && op <= CV_StdChannelClose)
            return detail::threadBuiltin(c, CvBuiltin(op), a);
        if (c->stopping)
            throw std::runtime_error("window, input and audio functions need the main thread");
        if (!c->platform) {
            auto factory = c->options.platformFactory;
            c->platform = factory ? factory(c->options) : makePlatform(c->options);
            if (!c->platform) throw std::runtime_error("platform factory returned null");
            c->platform->attach(c);
        }
        return c->platform->call(CvBuiltin(op), a);
    }
    return cv_void();
}
int cv_start(int argc, char** argv, const CvModule* m, const CvText* strings, int count,
             CvMain main, CvSetup setup) {
    CvContext ctx;
    try {
        std::error_code ec;
        auto path = host::executablePath(ec);
        ctx.options.assets = defaultAssets(ec ? fs::path(argv[0]) : path);
        parseOptions(ctx.options, {argv + 1, argv + argc});
        ctx.load(*m, strings, size_t(count));
        setup(&ctx);
        detail::startPlugins(ctx);
        ctx.enterThread();
        const auto result = main(&ctx, ctx.calls.get());
        ctx.top = ctx.calls.get() - 1;
        detail::stopThreads(ctx);
        ctx.finish();
        return int(result);
    } catch (const std::exception& ex) {
        std::cerr << "runtime error: " << ex.what() << ctx.trace() << "\n";
        return 1;
    }
}
void cv_bind(CvContext* c, const char* name, CvNative callback, void* data) {
    if (!callback) throw std::runtime_error("null native binding");
    c->bindings[name] = {callback, data};
}
