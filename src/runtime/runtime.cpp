#include "values.hpp"
#include "network.hpp"
#include "regex.hpp"
#include "plugin.hpp"
#include "threads.hpp"
#include "rook/plugin_contract.hpp"
#include "rook/host.hpp"
#include <algorithm>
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
using detail::bounds;
using detail::object;
using detail::stringValue;
} // namespace

CvValue rook::detail::stringValue(CvContext* ctx, std::string text) {
    if (ctx->options.stringBudget) {
        if (text.size() > ctx->options.stringBudget - ctx->stringBytes)
            throw std::runtime_error("string allocation budget exceeded");
        ctx->stringBytes += text.size();
    }
    auto v = ctx->allocate(CV_STRING);
    ctx->freshBytes += text.size();
    object(v).text = std::move(text);
    return v;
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
        char buffer[128];
        auto result = v.tag == CV_FLOAT32 ? std::to_chars(buffer, buffer + sizeof buffer, v.f32)
                                          : std::to_chars(buffer, buffer + sizeof buffer, v.f);
        return std::string(buffer, result.ptr);
    }
    case CV_BOOL:
        return v.i ? "true" : "false";
    case CV_STRING:
        return object(v).text;
    case CV_BYTES:
        return "<bytes=" + std::to_string(object(v).bytes.size()) + ">";
    case CV_ARRAY:
        return "[length=" + std::to_string(object(v).values.size()) + "]";
    case CV_HANDLE:
        return "<handle>";
    case CV_OBJECT:
        return "<"s + ctx.module.classes[object(v).cls].name + ">";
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
            o.applicationArgs.assign(args.begin() + i + 1, args.end());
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
        else if (flag == "--profile")
            o.profile = true;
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
        else
            throw std::runtime_error("unknown option: " + flag);
    }
    if (o.headless && !o.frames) o.frames = 1;
}
void parseOptions(Options& o, const std::vector<std::string>& args) {
    parseOptions(o, args, false);
}
} // namespace rook
namespace rook::detail {
namespace {
// Frame names preserve the source operation in bytecode and emitted C.
std::string_view taskName(std::string_view name, std::string_view method) {
    constexpr std::string_view marker = "$task$";
    auto pos = name.find(marker);
    if (!name.starts_with("$frame") || pos == name.npos || !name.ends_with(method)) return {};
    name.remove_prefix(pos + marker.size());
    name.remove_suffix(method.size());
    return name;
}
HeapObject* taskReceiver(CvContext* ctx, const Frame& frame, std::string_view method) {
    const auto& fn = ctx->module.functions[frame.fn];
    if (fn.params && frame.regs[0].tag == CV_OBJECT && !taskName(fn.name, method).empty())
        return static_cast<HeapObject*>(frame.regs[0].obj);
    return nullptr;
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
    for (auto it = ctx->stack.rbegin(); it != ctx->stack.rend(); ++it)
        if (auto* task = taskReceiver(ctx, *it, ".resume")) return task;
    return nullptr;
}
} // namespace rook::detail

namespace {
// Keep small backing stores for the next value, with no outgoing references,
// class metadata or contents. Free one more object when the heap cannot use them
// all before the next collection.
std::unique_ptr<HeapObject> recycle(CvContext& ctx) {
    auto& garbage = ctx.garbage;
    if (garbage.empty()) return nullptr;
    auto ptr = std::move(garbage.back());
    garbage.pop_back();
    if (!garbage.empty() && ctx.heap.size() + garbage.size() > ctx.threshold) garbage.pop_back();
    ptr->values.clear();
    ptr->text.clear();
    ptr->bytes.clear();
    ptr->cls = -1;
    return ptr;
}
} // namespace
CvValue CvContext::allocate(CvTag tag) {
    if (options.profile) ++metrics.allocations;
    if (!inNative && needsCollection()) collect();
    auto spare = recycle(*this);
    auto& ptr = heap.emplace_back(std::move(spare));
    if (!ptr) ptr = std::make_unique<HeapObject>();
    CvValue v;
    v.tag = tag;
    v.obj = ptr.get();
    return v;
}
void CvContext::collect(const CvValue* arguments, size_t count) {
    detail::checkStopped(*this);
    const bool measure = options.profile;
    const auto started = measure ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
    const size_t before = measure ? heap.size() : 0;
    auto& work = markWork;
    work.clear();
    size_t liveBytes = 0;
    auto mark = [&](CvValue v) {
        if (!detail::managed(v.tag)) return;
        auto& o = object(v);
        if (!o.marked) {
            o.marked = true;
            work.push_back(&o);
        }
    };
    for (auto& frame : stack)
        for (int i = 0; i < module.functions[frame.fn].registers; ++i)
            mark(frame.regs[i]);
    mark(pinned);
    for (size_t i = 0; i < count; ++i)
        mark(arguments[i]);
    while (!work.empty()) {
        auto* o = work.back();
        work.pop_back();
        liveBytes += o->text.capacity() + o->bytes.capacity();
        for (auto v : o->values)
            mark(v);
    }
    // Sweep each weak registry once, while all marks are still readable.
    if (processes) detail::releaseProcesses(this, nullptr);
    if (network) detail::releaseHttp(this, nullptr);
    if (streams) detail::releaseStreams(this, nullptr);
    if (plugins) detail::collectPlugins(*this);
    if (threads) detail::releaseThreads(this);
    auto expired = [](const auto& item) { return item.first && !item.first->marked; };
    if (!suspended.empty()) std::erase_if(suspended, expired);
    if (!awaiting.empty()) std::erase_if(awaiting, expired);
    std::erase_if(heap, [&](auto& ptr) {
        if (ptr->marked) {
            ptr->marked = false;
            return false;
        }
        // Return large backing stores to the system at once.
        if (ptr->values.capacity() > 16 || ptr->text.capacity() > 64 || ptr->bytes.capacity() > 64)
            ptr.reset();
        else
            garbage.push_back(std::move(ptr));
        return true;
    });
    if (work.capacity() > 4096) std::vector<HeapObject*>().swap(work);
    threshold = std::max(size_t(256), heap.size() * 2);
    freshBytes = 0;
    byteThreshold = std::max(size_t(32 * 1024 * 1024), liveBytes);
    if (measure) {
        const double pauseMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        ++metrics.collections;
        metrics.gcMs += pauseMs;
        metrics.reclaimed += before - heap.size();
        std::cerr << "Castle GC event: heap_before=" << before << " heap_after=" << heap.size()
                  << " reclaimed=" << before - heap.size() << " pause_ms=" << pauseMs << '\n';
    }
}
std::string CvContext::trace() const {
    std::ostringstream out;
    constexpr size_t newest = 24, oldest = 8;
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        if (size_t(it - stack.rbegin()) == newest && stack.size() > newest + oldest) {
            out << "\n  ... " << stack.size() - newest - oldest << " more calls";
            it = stack.rend() - oldest;
        }
        auto l = it->loc;
        const std::string_view name = module.functions[it->fn].name;
        auto operation = detail::taskName(name, ".resume");
        out << "\n  at ";
        if (!operation.empty()) out << "async " << operation;
        else out << name;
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
                  << module.functions[id].name << "\n";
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
bool machineStackFits(const CvContext& ctx, size_t frames) {
    // Shallow calls always fit, so small stacks keep working as before.
    if (ctx.stack.size() + frames <= 256) return true;
#if defined(__EMSCRIPTEN__)
    // The engine keeps its own call stack, which it does not report.
    if (ctx.stack.size() + frames > 1024) return false;
#endif
    return static_cast<const char*>(__builtin_frame_address(0)) > ctx.stackLimit;
}
} // namespace
int cv_stack_fits(const CvContext* ctx, size_t frames, size_t registers) {
    return ctx->stackFits(frames, registers) && machineStackFits(*ctx, frames);
}
CvValue* cv_enter(CvContext* ctx, int fn, const CvValue* args) {
    auto& f = ctx->module.functions[fn];
    if (ctx->stack.empty()) ctx->stackLimit = findStackLimit();
    if (!ctx->canEnter(fn) || !machineStackFits(*ctx, 1)) throw std::runtime_error("stack overflow");
    detail::checkStopped(*ctx);
    Frame frame{fn, {}, ctx->registerCache.take(f.registers), {}};
    if (f.params) std::copy_n(args, f.params, frame.regs.get());
    std::fill_n(frame.regs.get() + f.params, f.registers - f.params, cv_void());
    if (ctx->options.profile) {
        frame.entered = std::chrono::steady_clock::now();
        ++ctx->stats[fn].calls;
        if (auto* task = detail::taskReceiver(ctx, frame, ".resume")) {
            ++ctx->metrics.resumes;
            ctx->suspended.erase(task);
        }
    }
    ctx->slots += f.registers;
    ctx->stack.push_back(std::move(frame));
    return ctx->stack.back().regs.get();
}
void cv_tick(CvContext* ctx, int file, int line, int column) {
    ctx->tick({file, line, column});
}
CvValue cv_leave(CvContext* ctx, CvValue value) {
    auto& frame = ctx->stack.back();
    if (ctx->options.profile) {
        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - frame.entered).count();
        ctx->stats[frame.fn].seconds += elapsed;
        if (auto* task = detail::taskReceiver(ctx, frame, ".resume")) {
            ctx->metrics.resumeMs += elapsed * 1000;
            if (value.tag == CV_BOOL && value.i) {
                ctx->suspended.emplace(task, now);
                ctx->metrics.queuePeak = std::max<uint64_t>(ctx->metrics.queuePeak, ctx->suspended.size());
            }
        }
    }
    size_t size = ctx->module.functions[frame.fn].registers;
    ctx->slots -= size;
    ctx->registerCache.put(size, frame.regs);
    ctx->stack.pop_back();
    return value;
}
CvValue cv_string(CvContext* c, const char* s) {
    return stringValue(c, s);
}
CvValue cv_bytes(CvContext* c, size_t size, const uint8_t* data) {
    if (size && !data) throw std::runtime_error("missing byte data");
    auto value = c->allocate(CV_BYTES);
    if (size) detail::object(value).bytes.assign(data, data + size);
    c->freshBytes += size;
    return value;
}
const uint8_t* cv_bytes_data(CvValue value) {
    if (value.tag != CV_BYTES) throw std::runtime_error("expected Bytes");
    const auto& bytes = detail::object(value).bytes;
    return bytes.data();
}
size_t cv_bytes_size(CvValue value) {
    if (value.tag != CV_BYTES) throw std::runtime_error("expected Bytes");
    return detail::object(value).bytes.size();
}
const char* cv_chars(CvValue v) {
    return object(v).text.c_str();
}
CvValue cv_array(CvContext* c, int n, const CvValue* args) {
    auto v = c->allocate(CV_ARRAY);
    if (n) object(v).values.assign(args, args + n);
    return v;
}
CvValue cv_new(CvContext* c, int cls, int n, const CvValue* args) {
    auto v = cv_array(c, n, args);
    v.tag = CV_OBJECT;
    object(v).cls = cls;
    return v;
}
CvValue cv_extend(CvValue parent, int base, int derived, int count, const CvValue* fields) {
    auto& instance = object(parent);
    if (parent.tag != CV_OBJECT || instance.cls != base)
        throw std::runtime_error("constructor base class mismatch");
    if (count) instance.values.insert(instance.values.end(), fields, fields + count);
    instance.cls = derived;
    return parent;
}
void cv_bounds_error(int64_t index, size_t length) {
    throw std::runtime_error("index " + std::to_string(index) + " out of bounds for length " +
                             std::to_string(length));
}
void* cv_grow_buffer(CvContext* ctx, void* previous, int64_t* capacity, size_t stride,
                     int64_t hint) {
    if (ctx->stack.empty() || !capacity || !stride)
        throw std::runtime_error("invalid local buffer");
    auto& frame = ctx->stack.back();
    auto* buffer = &frame.buffer;
    if (!previous) {
        if (buffer->storage) buffer = &frame.moreBuffers.emplace_back();
    } else if (previous != buffer->storage.get()) {
        auto it = std::ranges::find_if(
            frame.moreBuffers, [&](const LocalBuffer& b) { return previous == b.storage.get(); });
        if (it == frame.moreBuffers.end()) throw std::runtime_error("unknown local buffer");
        buffer = &*it;
    }
    // Bound the first reservation even when the loop limit is supplied by
    // untrusted input. Large buffers grow only as their elements are produced.
    size_t maximum = std::min<uint64_t>(INT64_MAX, PTRDIFF_MAX / stride);
    size_t old = buffer->bytes / stride;
    if (old >= maximum || buffer->bytes % stride)
        throw std::runtime_error("array capacity exceeded");
    size_t initial = std::max(size_t(1), size_t(1024 * 1024) / stride);
    size_t count = old ? (old > maximum / 2 ? maximum : old * 2)
                       : std::min<uint64_t>(hint > 0 ? hint : 1, initial);
    size_t bytes = count * stride;
    auto storage = std::make_unique_for_overwrite<unsigned char[]>(bytes);
    if (previous) std::memcpy(storage.get(), previous, buffer->bytes);
    buffer->storage = std::move(storage);
    buffer->bytes = bytes;
    *capacity = int64_t(count);
    return buffer->storage.get();
}
CvValue cv_get(CvValue obj, int64_t i) {
    return detail::item(obj, i);
}
void cv_set(CvValue obj, int64_t i, CvValue v) {
    detail::item(obj, i) = v;
}
int cv_dispatch(CvContext* c, CvValue v, int signature) {
    const auto* table = c->module.classes[object(v).cls].dispatch;
    for (; *table >= 0; table += 2)
        if (*table == signature) return table[1];
    throw std::runtime_error("missing interface implementation");
}
int cv_method(CvContext* c, CvValue v, int slot) {
    return c->module.classes[object(v).cls].methods[slot];
}
CvValue cv_length(CvValue v) {
    return detail::length(v);
}
void cv_push(CvValue v, CvValue item) {
    object(v).values.push_back(item);
}
CvValue cv_pop(CvValue v) {
    auto& a = object(v).values;
    if (a.empty()) throw std::runtime_error("pop from empty array");
    auto last = a.back();
    a.pop_back();
    return last;
}
void cv_remove(CvValue v, int64_t i) {
    auto& o = object(v);
    bounds(o, i);
    o.values.erase(o.values.begin() + i);
}
void cv_clear(CvValue v) {
    object(v).values.clear();
}
CvValue cv_concat(CvContext* c, CvValue a, CvValue b) {
    return stringValue(c, object(a).text + object(b).text);
}
CvValue cv_equal(CvValue a, CvValue b) {
    if (a.tag != b.tag) return cv_bool(0);
    switch (a.tag) {
    case CV_FLOAT:
        return cv_bool(a.f == b.f);
    case CV_FLOAT32:
        return cv_bool(a.f32 == b.f32);
    case CV_STRING:
        return cv_bool(object(a).text == object(b).text);
    case CV_BYTES:
        return cv_bool(object(a).bytes == object(b).bytes);
    case CV_ARRAY:
    case CV_OBJECT:
    case CV_HANDLE:
        return cv_bool(a.obj == b.obj);
    default:
        return cv_bool(a.i == b.i);
    }
}
CvValue cv_div(CvValue a, CvValue b) {
    return detail::divide(a, b);
}
CvValue cv_mod(CvValue a, CvValue b) {
    return detail::remainder(a, b);
}
CvValue cv_shl(CvValue a, CvValue b) {
    return detail::shiftLeft(a, b);
}
CvValue cv_shr(CvValue a, CvValue b) {
    return detail::shiftRight(a, b);
}
CvValue cv_fdiv(CvValue a, CvValue b) {
    if (!b.f) throw std::runtime_error("division by zero");
    return cv_float(a.f / b.f);
}
CvValue cv_fdiv32(CvValue a, CvValue b) {
    if (!b.f32) throw std::runtime_error("division by zero");
    return cv_float32(a.f32 / b.f32);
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
CvValue cv_external(CvContext* c, const char* name, CvTag result, const CvValue* args, int count) {
    return detail::invoke(c, detail::binding(c, name), name, result, args, count);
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
        if (!a[0].i) throw std::runtime_error("assertion failed: " + object(a[1]).text);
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
        auto& text = object(a[0]).text;
        if (a[1].i < 0 || a[2].i < 0 || a[1].i > INT64_MAX - a[2].i)
            throw std::runtime_error("substring out of bounds");
        size_t start = detail::utf8Offset(text, a[1].i);
        size_t end = detail::utf8Offset(text, a[1].i + a[2].i);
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
        if (!c->stack.empty()) {
            if (auto* task = detail::taskReceiver(c, c->stack.back(), ".cancel")) {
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
        c->collect();
        break;
    case CV_HeapSize:
        return cv_int(c->heap.size());
    default:
        const bool stream = op >= CV_StdTcpConnect && op <= CV_StdWsSend;
        if (stream || (op >= CV_StdProcessStart && op <= CV_StdHttpClose)) {
            auto reply = stream ? detail::streamBuiltin(c, CvBuiltin(op), a)
                         : op >= CV_StdHttpStart ? detail::httpBuiltin(c, CvBuiltin(op), a)
                                               : detail::processBuiltin(c, CvBuiltin(op), a);
            // A transport failure is a handled Result. Capture the calling task
            // before returning it, without printing URLs, argv or other payloads.
            if (c->options.profile && reply.tag == CV_ARRAY &&
                object(detail::item(reply, 0)).text == "error") {
                const char* name = op >= CV_StdWsConnect   ? "WebSocket"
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
        }
        return c->platform->call(CvBuiltin(op), a);
    }
    return cv_void();
}
int cv_start(int argc, char** argv, const CvModule* m, CvCode main, CvSetup setup) {
    CvContext ctx;
    ctx.module = *m;
    try {
        std::error_code ec;
        auto path = host::executablePath(ec);
        ctx.options.assets = defaultAssets(ec ? fs::path(argv[0]) : path);
        parseOptions(ctx.options, {argv + 1, argv + argc});
        setup(&ctx);
        detail::startPlugins(ctx);
        auto result = main(&ctx, nullptr);
        detail::stopThreads(ctx);
        ctx.finish();
        return result.tag == CV_INT ? int(result.i) : 0;
    } catch (const std::exception& ex) {
        std::cerr << "runtime error: " << ex.what() << ctx.trace() << "\n";
        return 1;
    }
}
void cv_bind(CvContext* c, const char* name, CvNative callback, void* data) {
    if (!callback) throw std::runtime_error("null native binding");
    c->bindings[name] = {callback, data};
}
CvValue* cv_args(CvContext* c, int count) {
    c->scratch.resize(count);
    return c->scratch.data();
}
