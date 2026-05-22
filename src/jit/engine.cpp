#include "engine.hpp"
#include "../runtime/values.hpp"
#include "machine.hpp"
#include "memory.hpp"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <optional>
#include <utility>
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CASTLE_ASAN
#endif
#elif defined(__SANITIZE_ADDRESS__)
#define CASTLE_ASAN
#endif
#ifdef CASTLE_ASAN
extern "C" void __asan_handle_no_return();
#endif

namespace rook::jit {
#if defined(CASTLE_JIT) && !defined(CASTLE_WASM)
struct Engine::State {
    Memory memory{64 * 1024 * 1024};
    std::optional<Info> info;
    std::recursive_mutex lock;
    size_t functions = 0, cursor = 0;
    size_t table = 0, classes = 0, interfaces = 0, lazy = 0, fallback = 0;
    Stubs stubs{};
    Shared shared{};
    bool isolate = false;
    std::vector<const uint8_t*> compiled; // By table index.
    struct Row {
        size_t at;
        int function;
    };
    std::vector<std::vector<Row>> rows; // Table entries that follow a function.
    int current = -1;
    const uint8_t* currentAddress = nullptr;

    size_t reserve(size_t bytes) {
        const size_t at = (cursor + 15) / 16 * 16;
        if (at + bytes > memory.capacity()) throw Unsupported{"code memory is full"};
        cursor = at + bytes;
        return at;
    }
    void put(size_t at, const void* target) {
        // Other threads can call through the table at the same time.
        auto* place = reinterpret_cast<const void**>(memory.writable(at));
        __atomic_store_n(place, target, __ATOMIC_RELEASE);
    }
    size_t append(const std::vector<uint8_t>& code) {
        const size_t at = reserve(code.size());
        std::memcpy(memory.writable(at), code.data(), code.size());
        Memory::flush(memory.address(at), code.size());
        return at;
    }
    const uint8_t* lazyAddress(int64_t index) const {
        return memory.address(lazy + size_t(index) * lazyStep);
    }
    static constexpr size_t lazyStep = 16;

    void build(const Program& p) {
        functions = p.functions.size();
        // Sanitizers look at the bytes in front of a function.
        std::vector<uint8_t> code(16, 0xcc);
        stubs = jit::stubs(code);
        const size_t base = append(code);
        stubs.enter += base, stubs.leave += base, stubs.lazy += base, stubs.interpret += base;
        // Entries that compile a function, and entries that leave it to the interpreter.
        const auto entries = [&](size_t count, size_t target) {
            const size_t first = reserve(count * lazyStep);
            for (size_t i = 0; i < count; ++i) {
                code.clear();
                lazyEntry(code, memory.address(first + i * lazyStep), memory.address(target),
                          int(i));
                std::memcpy(memory.writable(first + i * lazyStep), code.data(), code.size());
            }
            Memory::flush(memory.address(first), count * lazyStep);
            return first;
        };
        lazy = entries(functions * 2, stubs.lazy);
        fallback = entries(functions, stubs.interpret);
        table = reserve(functions * 2 * sizeof(void*));
        rows.assign(functions, {});
        classes = reserve(p.classes.size() * sizeof(void*));
        interfaces = reserve(p.classes.size() * sizeof(void*));
        for (size_t c = 0; c < p.classes.size(); ++c) {
            const auto& cls = p.classes[c];
            const size_t methods = reserve(cls.methods.size() * sizeof(void*));
            for (size_t k = 0; k < cls.methods.size(); ++k)
                rows[size_t(cls.methods[k])].push_back(
                    {methods + k * sizeof(void*), cls.methods[k]});
            put(classes + c * sizeof(void*), memory.address(methods));
            const auto contracts = p.dispatchTable(cls);
            if (cls.abstract || contracts.size() < 2) continue;
            const size_t slots = reserve(size_t(info->selectorCount) * sizeof(void*));
            for (size_t k = 0; k + 1 < contracts.size(); k += 2)
                rows[size_t(contracts[k + 1])].push_back(
                    {slots + size_t(info->selectors[size_t(contracts[k])]) * sizeof(void*),
                     contracts[k + 1]});
            put(interfaces + c * sizeof(void*), memory.address(slots));
        }
        shared = {memory.address(table), memory.address(classes), memory.address(interfaces),
                  memory.address(stubs.interpret), int(functions)};
        reset();
    }
    void reset() {
        compiled.assign(functions * 2, nullptr);
        for (size_t i = 0; i < functions * 2; ++i)
            link(int64_t(i), lazyAddress(int64_t(i)));
    }
    void link(int64_t index, const uint8_t* address) {
        put(table + size_t(index) * sizeof(void*), address);
        if (size_t(index) < functions)
            for (auto& row : rows[size_t(index)])
                put(row.at, address);
    }
    static const uint8_t* known(void* self, int64_t index) {
        auto& s = *static_cast<State*>(self);
        if (s.isolate) return nullptr;
        return index == s.current ? s.currentAddress : s.compiled[size_t(index)];
    }
    const uint8_t* translate(int64_t index) {
        const bool kernel = size_t(index) >= functions;
        const int function = int(kernel ? size_t(index) - functions : size_t(index));
        auto graph = jit::build(*info, function, kernel);
        optimize(graph);
        for (int needed : graph.kernels) {
            const int64_t other = int64_t(functions) + needed;
            if (!compiled[size_t(other)]) adopt(other, translate(other));
        }
        const size_t at = (cursor + 15) / 16 * 16;
        const int outer = std::exchange(current, int(index));
        const auto* outerAddress = std::exchange(currentAddress, memory.address(at));
        const auto code = generate({graph, shared, memory.address(at), known, this});
        current = outer;
        currentAddress = outerAddress;
        if (append(code) != at) throw Unsupported{"code moved"};
        if (std::getenv("ROOK_JIT_LOG")) {
            std::cerr << "[jit] " << info->p.functions[size_t(function)].name
                      << (kernel ? " (kernel) " : " ")
                      << static_cast<const void*>(memory.address(at)) << " " << code.size() << "\n";
        }
        return memory.address(at);
    }
    void adopt(int64_t index, const uint8_t* address) {
        compiled[size_t(index)] = address;
        link(index, address);
    }
};
Engine::Engine(std::unique_ptr<State> s) : state(std::move(s)) {}
Engine::~Engine() = default;
std::shared_ptr<Engine> Engine::create(const Program& p, std::vector<uint32_t> sites, bool isolate,
                                       const Options&) {
    if (!supported()) return nullptr;
    auto s = std::make_unique<State>();
    if (!s->memory) return nullptr;
    s->isolate = isolate;
    s->info.emplace(p, std::move(sites), isolate);
    try {
        s->build(p);
    } catch (const Unsupported&) {
        return nullptr;
    }
    return std::shared_ptr<Engine>(new Engine(std::move(s)));
}
void Engine::replace(const Program& p, std::vector<uint32_t> sites) {
    std::lock_guard guard(state->lock);
    state->info.emplace(p, std::move(sites), state->isolate);
    state->reset();
}
const void* Engine::compile(int64_t index) {
    std::lock_guard guard(state->lock);
    auto& s = *state;
    if (const auto* done = s.compiled[size_t(index)]) return done;
    const uint8_t* address;
    try {
        address = s.translate(index);
    } catch (const Unsupported& e) {
        if (std::getenv("ROOK_JIT_LOG"))
            std::cerr << "[jit] " << s.info->p.functions[size_t(index) % s.functions].name
                      << " is interpreted: " << e.reason << "\n";
        s.current = -1;
        address = s.memory.address(s.fallback + size_t(index) % s.functions * State::lazyStep);
    }
    s.adopt(index, address);
    return address;
}
CvSlot Engine::call(CvContext& ctx, CvCall* record, int function, const CvSlot* arguments) {
    using Enter = void (*)(CvContext*, CvCall*, const void*, Registers*);
    Registers registers{};
    std::vector<int64_t> memory;
    const auto& f = state->info->p.functions[size_t(function)];
    int ints = 0, floats = 0;
    for (int i = 0; i < f.params; ++i) {
        const auto t = typeOf(state->info->tags[size_t(function)][size_t(i)]);
        if (t == Type::I && ints < intArguments)
            registers.ints[ints++] = arguments[i].i;
        else if (t != Type::I && floats < floatArguments)
            std::memcpy(&registers.floats[floats++], &arguments[i], sizeof(double));
        else
            memory.push_back(arguments[i].i);
    }
    // A reload can replace the program during the call.
    const auto result = f.result == "Void" ? Type::None : typeOf(int(tagFor(f.result)));
    registers.count = int64_t(memory.size());
    registers.stack = memory.data();
    const void* code = __atomic_load_n(
        reinterpret_cast<const void* const*>(state->memory.address(state->table)) + function,
        __ATOMIC_ACQUIRE);
    auto* const outer = ctx.frame;
    reinterpret_cast<Enter>(reinterpret_cast<uintptr_t>(state->memory.address(state->stubs.enter)))(
        &ctx, record, code, &registers);
    ctx.frame = outer;
    if (ctx.failure) std::rethrow_exception(std::exchange(ctx.failure, nullptr));
    CvSlot value;
    if (result == Type::D || result == Type::S)
        std::memcpy(&value, &registers.floats[0], sizeof value);
    else
        value.i = registers.ints[0];
    return value;
}
void Engine::unpack(int function, const void* block, CvSlot* arguments) const {
    const auto& registers = *static_cast<const Registers*>(block);
    int ints = 0, floats = 0, stacked = 0;
    const auto& f = state->info->p.functions[size_t(function)];
    for (int i = 0; i < f.params; ++i) {
        const auto t = typeOf(state->info->tags[size_t(function)][size_t(i)]);
        if (t == Type::I && ints < intArguments)
            arguments[i].i = registers.ints[ints++];
        else if (t != Type::I && floats < floatArguments)
            std::memcpy(&arguments[i], &registers.floats[floats++], sizeof(double));
        else
            arguments[i].i = registers.stack[stacked++];
    }
}
const uint8_t* Engine::ready() const {
    return nullptr;
}
CvTag Engine::externalResult(int index) const {
    return state->info->externals[size_t(index)];
}
void Engine::leave(CvContext& ctx) const {
#ifdef CASTLE_ASAN
    __asan_handle_no_return();
#endif
    reinterpret_cast<void (*)(CvContext*)>(
        reinterpret_cast<uintptr_t>(state->memory.address(state->stubs.leave)))(&ctx);
    std::abort();
}
#endif
#ifdef CASTLE_JIT
namespace {
Host& host(CvContext* ctx) {
    return *static_cast<Host*>(ctx->machine);
}
// Exceptions cannot cross machine code. They continue where it was entered.
template <class F> auto guarded(CvContext* ctx, F run) -> decltype(run()) {
    if constexpr (wasm) return run();
    try {
        return run();
    } catch (...) {
        ctx->failure = std::current_exception();
    }
    host(ctx).engine().leave(*ctx);
}
} // namespace

extern "C" {
void rook_jit_trap(CvContext* ctx, CvCall*, int64_t kind, int64_t a, int64_t b) {
    guarded(ctx, [&]() -> void {
        switch (Trap(kind)) {
        case Trap::Bounds:
            cv_bounds_error(a, b);
        case Trap::Pop:
            cv_pop_error();
        case Trap::Divide:
            cv_division_error(0);
        case Trap::Remainder:
            cv_division_error(1);
        case Trap::Shift:
            cv_shift_error(a);
        case Trap::Layout:
            cv_layout_error();
        case Trap::Clamp:
            throw std::runtime_error("invalid clamp range");
        case Trap::Byte:
            throw std::runtime_error("byte value must be between 0 and 255");
        }
    });
    std::abort();
}
void rook_jit_overflow(CvContext* ctx, CvCall* record) {
    guarded(ctx, [&]() -> void { cv_overflow(ctx, record); });
    std::abort();
}
void rook_jit_stopped(CvContext* ctx) {
    guarded(ctx, []() -> void { cv_stop(); });
    std::abort();
}
void* rook_jit_cell(CvContext* ctx, int64_t bytes) {
    return guarded(ctx, [&] { return cv_cell(ctx, size_t(bytes)); });
}
int64_t rook_jit_to_int(CvContext* ctx, double v) {
    return guarded(ctx, [&] {
        auto x = cv_float(v);
        return cv_builtin(ctx, CV_ToInt, &x).i;
    });
}
const void* rook_jit_compile(CvContext* ctx, CvCall*, int64_t index) {
    return guarded(ctx, [&] { return host(ctx).engine().compile(index); });
}
int64_t rook_jit_interpret(CvContext* ctx, CvCall* record, int64_t function, Registers* registers) {
    return guarded(ctx, [&] {
        auto& h = host(ctx);
        std::vector<CvSlot> arguments(h.program().functions[size_t(function)].regs.size() + 1);
        h.engine().unpack(int(function), registers, arguments.data());
        auto* const outer = ctx->frame;
        const auto result = h.interpret(record, int(function), arguments.data());
        ctx->frame = outer;
        return result.i;
    });
}
#ifdef CASTLE_WASM
void rook_wasm_exhausted(CvContext*) {
    throw std::runtime_error("instruction limit exceeded");
}
int64_t rook_wasm_interpret(CvContext* ctx, CvCall* record, int64_t function,
                            const CvSlot* arguments) {
    auto* const outer = ctx->frame;
    const auto result = host(ctx).interpret(record, int(function), arguments);
    ctx->frame = outer;
    return result.i;
}
#endif
void rook_jit_collect(CvContext* ctx, const char* stack) {
    guarded(ctx, [&] { ctx->collectAbove(stack); });
}
void rook_jit_grow(CvContext* ctx, CvArray* array, int tag) {
    guarded(ctx, [&] { cv_grow(ctx, array, tag); });
}
void* rook_jit_array(CvContext* ctx, int tag, int64_t n) {
    return guarded(ctx, [&]() -> void* { return cv_new_array(ctx, tag, n); });
}
void* rook_jit_buffer(CvContext* ctx, void* previous, int64_t capacity, size_t stride,
                      int64_t hint) {
    return guarded(ctx, [&] {
        ctx->capacity = capacity;
        return cv_grow_buffer(ctx, previous, &ctx->capacity, stride, hint);
    });
}
void rook_jit_remove(CvContext* ctx, CvArray* array, int64_t index) {
    guarded(ctx, [&] { cv_remove_at(array, index); });
}
void* rook_jit_join(CvContext* ctx, void* a, void* b) {
    return guarded(ctx, [&] { return cv_join(ctx, a, b); });
}
// Fails for a text that is not valid UTF-8.
int64_t rook_jit_length(CvContext* ctx, void* text) {
    return guarded(ctx, [&] { return cv_text_length(text); });
}
int64_t rook_jit_same_text(const void* a, const void* b) {
    return cv_same_text(a, b);
}
int64_t rook_jit_same_bytes(const void* a, const void* b) {
    return cv_same_bytes(a, b);
}
// The boxes stay in the frame of the caller, where a collection would find what they refer to.
static void forget(CvValue* boxes, size_t count) {
    for (size_t i = 0; i < count; ++i)
        boxes[i].obj = nullptr;
}
int64_t rook_jit_builtin(CvContext* ctx, int64_t id, CvValue* arguments) {
    static const auto counts = [] {
        std::vector<uint8_t> list;
        for (auto& source : builtins())
            list.push_back(uint8_t(source.params.size()));
        return list;
    }();
    return guarded(ctx, [&] {
        auto* const outer = ctx->frame;
        const auto v = cv_builtin(ctx, int(id), arguments);
        forget(arguments, counts[size_t(id)]);
        ctx->frame = outer;
        if (id == CV_Present) host(ctx).presented();
        return v.i;
    });
}
int64_t rook_jit_external(CvContext* ctx, int64_t call, CvValue* arguments) {
    return guarded(ctx, [&] {
        const auto index = call >> 1;
        auto& h = host(ctx);
        const auto& f = h.program().externals[size_t(index)];
        auto* const outer = ctx->frame;
        const auto v = cv_external(ctx, int(index), f.name.c_str(),
                                   h.engine().externalResult(int(index)), arguments, f.params);
        if (call & 1) forget(arguments, size_t(f.params));
        ctx->frame = outer;
        return v.i;
    });
}
double rook_jit_random(CvContext* ctx) {
    return cv_builtin(ctx, CV_Random, nullptr).f;
}
}
#endif
#ifndef CASTLE_JIT
struct Engine::State {};
Engine::Engine(std::unique_ptr<State> s) : state(std::move(s)) {}
Engine::~Engine() = default;
std::shared_ptr<Engine> Engine::create(const Program&, std::vector<uint32_t>, bool,
                                       const Options&) {
    return nullptr;
}
void Engine::replace(const Program&, std::vector<uint32_t>) {}
CvSlot Engine::call(CvContext&, CvCall*, int, const CvSlot*) {
    return {};
}
const void* Engine::compile(int64_t) {
    return nullptr;
}
void Engine::unpack(int, const void*, CvSlot*) const {}
const uint8_t* Engine::ready() const {
    return nullptr;
}
CvTag Engine::externalResult(int) const {
    return CV_VOID;
}
void Engine::leave(CvContext&) const {
    std::abort();
}
#endif
} // namespace rook::jit
