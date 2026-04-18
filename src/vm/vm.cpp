#include "rook/vm.hpp"
#include "../runtime/values.hpp"
#include "../runtime/plugin.hpp"
#include "../runtime/threads.hpp"
#include "rook/plugin_contract.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace rook {
struct VM::Debugger {
    std::set<std::pair<int, int>> breaks;
    bool step = true;
    int depth = 0;
    Loc last{-1, 0, 0};
    size_t stack = 0;
    void visit(const Program& p, const CvContext& ctx, Loc here) {
        auto& frame = ctx.stack.back();
        if (here.file == last.file && here.line == last.line && stack == ctx.stack.size()) return;
        last = here;
        stack = ctx.stack.size();
        if ((!step || (depth && int(stack) > depth)) && !breaks.contains({here.file, here.line}))
            return;
        const auto& fn = p.functions[frame.fn];
        std::cerr << p.files[here.file] << ":" << here.line << " in " << fn.name << "\n";
        for (;;) {
            std::cerr << "(castle) ";
            std::string line;
            if (!std::getline(std::cin, line)) {
                step = false;
                breaks.clear();
                return;
            }
            std::istringstream in(line);
            std::string cmd;
            in >> cmd;
            if (cmd == "c" || cmd == "continue") {
                step = false;
                return;
            }
            if (cmd == "s" || cmd == "step" || cmd == "n" || cmd == "next") {
                step = true;
                depth = cmd[0] == 'n' ? int(stack) : 0;
                return;
            }
            if (cmd == "q" || cmd == "quit") throw std::runtime_error("debugger quit");
            if (cmd == "bt") {
                std::cerr << ctx.trace() << "\n";
                continue;
            }
            if (cmd == "p" || cmd == "print" || cmd == "locals") {
                std::string name;
                in >> name;
                for (size_t i = 0; i < fn.regs.size(); ++i)
                    if (!fn.regs[i].name.empty() && (name.empty() || fn.regs[i].name == name) &&
                        frame.regs[i].tag != CV_VOID)
                        std::cerr << fn.regs[i].name << " = " << display(ctx, frame.regs[i])
                                  << "\n";
                continue;
            }
            if (cmd == "b" || cmd == "break") {
                int target;
                if (in >> target && target > 0) {
                    breaks.emplace(here.file, target);
                    std::cerr << "breakpoint at " << target << "\n";
                } else
                    std::cerr << "usage: break LINE\n";
                continue;
            }
            if (cmd == "clear") {
                breaks.clear();
                continue;
            }
            std::cerr << "step, next, break LINE, clear, continue, print NAME, locals, bt, quit\n";
        }
    }
};
// A verified candidate whose layout fits, waiting for its changed code to go idle.
struct VM::PendingReload {
    Program program;
    std::chrono::steady_clock::time_point retry{};
    bool reported = false;
};
namespace {
// Pairs of instructions that games execute together most often, run in one dispatch.
enum Fused {
    IntAdd = int(Op::Count),
    IntSub,
    IntMul,
    IntLess,
    IntLe,
    IntWiden,
    LessIUnless,
    LeIUnless,
    LessFUnless,
    LeFUnless,
    NotUnless,
    GetGet,
    GetMove,
    MoveGet,
    MoveMove,
    LoadMove
};
// An instruction prepared for execution. The bytecode stays the source of every operand,
// so a pair keeps the second instruction in place for jumps to it.
struct Step {
    int op, a, b, c;
    int64_t k;
    const int* args;
    int count;
    CvTag result;
    const Loc* loc;
};
void fuse(Step& first, const Step& second) {
    const auto op = Op(first.op), next = Op(second.op);
    auto pair = [&](Fused kind) { first.op = kind; };
    if (next == Op::Unless && first.a == second.a) {
        if (op == Op::LessI) pair(LessIUnless);
        else if (op == Op::LeI) pair(LeIUnless);
        else if (op == Op::LessF) pair(LessFUnless);
        else if (op == Op::LeF) pair(LeFUnless);
        else if (op == Op::Not) pair(NotUnless);
        else return;
        first.k = second.k;
    } else if (op == Op::Int && next == Op::Widen && second.b == first.a) {
        pair(IntWiden);
        first.b = second.a;
    } else if (op == Op::Int && second.c == first.a && second.b != first.a) {
        if (next == Op::AddI) pair(IntAdd);
        else if (next == Op::SubI) pair(IntSub);
        else if (next == Op::MulI) pair(IntMul);
        else if (next == Op::LessI) pair(IntLess);
        else if (next == Op::LeI) pair(IntLe);
        else return;
        first.b = second.b;
        first.c = second.a;
    } else if (op == Op::Get && next == Op::Get) {
        pair(GetGet);
    } else if (op == Op::Get && next == Op::Move) {
        pair(GetMove);
    } else if (op == Op::Move && next == Op::Get) {
        pair(MoveGet);
    } else if (op == Op::Move && next == Op::Move) {
        pair(MoveMove);
    } else if (op == Op::Load && next == Op::Move) {
        pair(LoadMove);
    }
}
} // namespace
// Calls between bytecode functions stay in one loop. A caller continues at an instruction
// index, because a nested call may reload the program.
struct VM::Position {
    struct Caller {
        int function, result;
        size_t next;
    };
    int function;
    size_t next = 0;
    std::vector<Caller> callers{};
};
// Everything execution reads. It never changes, so several threads can run it.
struct VM::Image {
    Program p;
    std::vector<const char*> files;
    std::vector<CvFunction> functions;
    std::vector<int> copyClasses;
    std::vector<CvClass> classes;
    std::vector<std::vector<int>> dispatch;
    std::vector<std::vector<Step>> code;
    CvModule module() const { return {files.data(), functions.data(), classes.data()}; }
    Image(Program program, bool pairs) : p(std::move(program)) {
        for (auto& s : p.files)
            files.push_back(s.c_str());
        for (auto& f : p.functions) {
            functions.push_back({f.name.c_str(), int(f.regs.size()), f.params});
            copyClasses.push_back(p.recordCopy(f));
        }
        for (auto& c : p.classes) {
            dispatch.push_back(p.dispatchTable(c));
            classes.push_back({c.name.c_str(), c.methods.data(), dispatch.back().data()});
        }
        code.reserve(p.functions.size());
        for (auto& fn : p.functions) {
            auto& steps = code.emplace_back();
            steps.reserve(fn.code.size());
            for (auto& ins : fn.code)
                steps.push_back({int(ins.op), ins.a, ins.b, ins.c, ins.imm, ins.args.data(),
                                 int(ins.args.size()),
                                 ins.op == Op::External ? tagFor(p.externals[ins.imm].result)
                                                        : CV_VOID,
                                 &ins.loc});
            // Front to back, so that each second instruction is still in its original form.
            if (pairs)
                for (size_t i = 0; i + 1 < steps.size(); ++i)
                    fuse(steps[i], steps[i + 1]);
        }
    }
};
struct VM::Worker final : rook::Worker {
    VM vm;
    Worker(std::shared_ptr<const Image> image, const Options& options)
        : vm(std::move(image), options) {}
    CvContext& context() override { return vm.ctx; }
    void call(int function, const CvValue* args) override {
        if (vm.ctx.options.limit) vm.execute<true>(function, args);
        else vm.execute<false>(function, args);
    }
};
namespace {
// Debugging, profiling and limits count every instruction.
bool counted(const Options& options) {
    return options.debug || options.limit || options.profile;
}
} // namespace
VM::VM(Program program, Options opts) {
    verify(program);
    if (opts.headless && !opts.frames) opts.frames = 1;
    ctx.options = std::move(opts);
    for (const auto& fn : program.externals)
        if (fn.name.starts_with(plugin::prefix))
            cv_plugin_require(&ctx, fn.name.c_str(), plugin::signature(fn).c_str());
    if (ctx.options.debug) debugger = std::make_unique<Debugger>();
    install(std::make_shared<Image>(std::move(program), !counted(ctx.options)));
}
VM::VM(std::shared_ptr<const Image> shared, const Options& opts) {
    ctx.options = opts;
    install(std::move(shared));
}
void VM::install(std::shared_ptr<const Image> next) {
    image = std::move(next);
    ctx.module = image->module();
    externals.assign(image->p.externals.size(), nullptr);
    ctx.makeWorker = [shared = image](const Options& options) -> std::unique_ptr<rook::Worker> {
        return std::make_unique<Worker>(shared, options);
    };
}
VM::~VM() = default;
void VM::bind(const std::string& name, CvNative callback, void* data) {
    cv_bind(&ctx, name.c_str(), callback, data);
}
void VM::watch(std::function<std::optional<Program>()> callback) {
    pending.reset();
    reload = std::move(callback);
}
namespace {
bool sameSlot(const Slot& a, const Slot& b) {
    return a.name == b.name && a.type == b.type;
}
// Generated names are translated to the declaration the user wrote.
std::string label(const Program& p, const std::string& kind, std::string_view name) {
    constexpr std::string_view frame = "$frame", task = "$task$";
    auto plain = [](std::string_view text) {
        if (auto end = text.find("::"); text.starts_with("$file") && end != text.npos)
            text.remove_prefix(end + 2);
        return std::string(text);
    };
    if (name.starts_with(frame)) {
        size_t factory = 0;
        auto parsed = std::from_chars(name.data() + frame.size(),
                                      name.data() + name.size(), factory);
        if (parsed.ec == std::errc{} && factory < p.functions.size())
            return "coroutine " + plain(p.functions[factory].name);
        if (auto pos = name.find(task); pos != name.npos)
            return "coroutine " + plain(name.substr(pos + task.size()));
    }
    return kind + " " + plain(name);
}
[[noreturn]] void restart(const std::string& reason) {
    throw std::runtime_error(reason + ", restart required");
}
template <class T>
void requireSameNames(const Program& a, const Program& b, const std::string& kind, const T& before,
                      const T& after) {
    if (std::equal(before.begin(), before.end(), after.begin(), after.end(),
                   [](auto& x, auto& y) { return x.name == y.name; }))
        return;
    auto missing = [](const T& from, const T& in) {
        std::set<std::string_view> names;
        for (auto& item : in)
            names.insert(item.name);
        const std::string* found = nullptr;
        for (auto& item : from) {
            if (names.contains(item.name)) continue;
            if (!item.name.starts_with("$")) return &item.name;
            if (!found) found = &item.name;
        }
        return found;
    };
    if (auto* name = missing(after, before)) restart(label(b, kind, *name) + " was added");
    if (auto* name = missing(before, after)) restart(label(a, kind, *name) + " was removed");
    restart(kind + " declarations changed order");
}
// Throw when the running program can never adopt the candidate.
void requireLayout(const Program& a, const Program& b) {
    if (a.files != b.files) restart("source file list changed");
    // Declaration lists come first, since an insertion also shifts the indices in class layouts.
    requireSameNames(a, b, "function", a.functions, b.functions);
    requireSameNames(a, b, "class", a.classes, b.classes);
    requireSameNames(a, b, "external function", a.externals, b.externals);
    if (a.entry != b.entry) restart("entry function changed");
    for (size_t i = 0; i < a.classes.size(); ++i) {
        auto& x = a.classes[i];
        auto& y = b.classes[i];
        if (x.base != y.base || x.abstract != y.abstract || x.contracts != y.contracts ||
            x.methods != y.methods ||
            !std::equal(x.fields.begin(), x.fields.end(), y.fields.begin(), y.fields.end(),
                        sameSlot))
            restart(label(a, "class", x.name) + " changed layout");
    }
    auto signatures = [&](const std::string& kind, auto& before, auto& after) {
        for (size_t i = 0; i < before.size(); ++i) {
            auto& x = before[i];
            auto& y = after[i];
            if (x.result != y.result || x.params != y.params ||
                !std::equal(x.regs.begin(), x.regs.begin() + x.params, y.regs.begin(), sameSlot))
                restart(label(a, kind, x.name) + " changed signature");
        }
    };
    signatures("function", a.functions, b.functions);
    signatures("external function", a.externals, b.externals);
}
bool sameCode(const Program& a, const Program& b, int index) {
    auto& x = a.functions[index];
    auto& y = b.functions[index];
    if (x.code.size() != y.code.size() ||
        !std::equal(x.regs.begin(), x.regs.end(), y.regs.begin(), y.regs.end(), sameSlot))
        return false;
    for (size_t j = 0; j < x.code.size(); ++j) {
        auto& before = x.code[j];
        auto& after = y.code[j];
        if (before.op != after.op || before.a != after.a || before.b != after.b ||
            before.c != after.c || before.args != after.args)
            return false;
        if (before.op == Op::String) {
            if (a.strings[before.imm] != b.strings[after.imm]) return false;
        } else if (before.imm != after.imm)
            return false;
    }
    return true;
}
// Name the changed code that is still in use, or return an empty string.
std::string blockedBy(const Program& a, const Program& b, const CvContext& ctx) {
    std::map<int, const char*> live;
    for (auto& frame : ctx.stack)
        live.emplace(frame.fn, " is active");
    // A suspended coroutine has left the stack, but still owns a continuation
    // in its resume method. The first field is the compiler-generated state.
    for (auto& obj : ctx.heap) {
        if (obj->cls < 0 || obj->values.empty()) continue;
        auto& cls = a.classes[obj->cls];
        if (cls.name.starts_with("$frame") && !cls.methods.empty() &&
            obj->values[0].tag == CV_INT && obj->values[0].i > 0)
            live.emplace(cls.methods.front(), " is suspended");
    }
    for (auto [index, state] : live)
        if (!sameCode(a, b, index)) return label(a, "function", a.functions[index].name) + state;
    return {};
}
} // namespace
void VM::reloadAtFrame() {
    try {
        if (auto candidate = reload()) {
            pending.reset();
            verify(*candidate);
            requireLayout(image->p, *candidate);
            pending = std::make_unique<PendingReload>(std::move(*candidate));
        } else if (!pending || std::chrono::steady_clock::now() < pending->retry)
            return;
        if (auto blocked = blockedBy(image->p, pending->program, ctx); !blocked.empty()) {
            pending->retry = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
            // The main loop never leaves the stack, so report each candidate only once.
            if (!pending->reported)
                std::cerr << "[rook] keeping current code: " << blocked << ", will retry\n";
            pending->reported = true;
            return;
        }
        install(std::make_shared<Image>(std::move(pending->program), !counted(ctx.options)));
        pending.reset();
        std::cerr << "[rook] reloaded at frame boundary\n";
    } catch (const std::exception& e) {
        // The source no longer matches an older candidate.
        pending.reset();
        std::cerr << "[rook] keeping current code: " << e.what() << "\n";
    }
}
int VM::run() {
    if (ctx.plugins) throw std::runtime_error("cannot reenter a running plugin VM");
    struct Shutdown {
        CvContext& ctx;
        ~Shutdown() {
            detail::stopThreads(ctx);
            detail::stopPlugins(ctx);
        }
    } shutdown{ctx};
    try {
        detail::startPlugins(ctx);
        externals.assign(image->p.externals.size(), nullptr);
        const int entry = image->p.entry;
        CvValue result = counted(ctx.options) ? execute<true>(entry, nullptr)
                                              : execute<false>(entry, nullptr);
        detail::stopThreads(ctx);
        ctx.finish();
        return result.tag == CV_INT ? int(result.i) : 0;
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("runtime error: ") + e.what() + ctx.trace());
    }
}
// A helper that stays out of line would keep the interpreter state in memory.
#if defined(__GNUC__) || defined(__clang__)
#define CASTLE_INLINE __attribute__((always_inline))
#else
#define CASTLE_INLINE
#endif
template <bool observed> CvValue VM::execute(int entry, const CvValue* args) {
    ctx.stack.reserve(256);
    Position at{entry};
    at.callers.reserve(64);
    cv_enter(&ctx, entry, args);
    CvValue result = cv_void();
    // A WebAssembly engine only switches to optimized code when a function is entered,
    // so a program has to leave the loop now and then.
    while (!resume<observed>(at, result)) detail::checkStopped(ctx);
    return result;
}
template <bool observed> bool VM::resume(Position& at, CvValue& output) {
    auto& callers = at.callers;
    int function = at.function;
    auto* r = ctx.stack.back().regs.get();
    const Step* steps = image->code[function].data();
    const Step* next = steps + at.next;
    const Step* step = next;
    int budget = 20000;
    uint64_t ticks = 0;
    CvValue local[8];
    std::vector<CvValue> overflow;

    // Locations are only needed for errors and nested frames.
    auto publish = [&]() CASTLE_INLINE { ctx.stack.back().loc = *step->loc; };
    auto second = [&]() CASTLE_INLINE {
        step = next++;
        ++ticks;
    };
    auto get = [&]() CASTLE_INLINE { r[step->a] = detail::item(r[step->b], step->k); };
    auto move = [&]() CASTLE_INLINE { r[step->a] = r[step->b]; };
    auto branch = [&](int slot, bool condition) CASTLE_INLINE {
        r[slot] = cv_bool(condition);
        ++ticks;
        next = condition ? next + 1 : steps + step->k;
    };
    auto constant = [&]() CASTLE_INLINE {
        ++ticks;
        ++next;
        return r[step->a] = cv_int(step->k);
    };
    auto pause = [&]() CASTLE_INLINE {
        if (--budget) return false;
        if constexpr (!observed) ctx.ticks += ticks;
        at.function = function;
        at.next = size_t(next - steps);
        return true;
    };
    auto gather = [&]() CASTLE_INLINE {
        auto* data = local;
        if (size_t(step->count) > std::size(local)) {
            if (overflow.size() < size_t(step->count)) overflow.resize(step->count);
            data = overflow.data();
        }
        for (int j = 0; j < step->count; ++j)
            data[j] = r[step->args[j]];
        return data;
    };
    auto enter = [&](int target) CASTLE_INLINE {
        publish();
        const int destination = step->a;
        if constexpr (observed) {
            auto* args = gather();
            r = cv_enter(&ctx, target, args);
        } else {
            const auto& fn = image->functions[target];
            if (!ctx.canEnter(target)) throw std::runtime_error("stack overflow");
            auto block = ctx.registerCache.take(fn.registers);
            auto* registers = block.get();
            for (int j = 0; j < fn.params; ++j)
                registers[j] = r[step->args[j]];
            for (int j = fn.params; j < fn.registers; ++j)
                registers[j] = cv_void();
            ctx.slots += fn.registers;
            ctx.stack.push_back({target, {}, std::move(block), {}});
            r = registers;
        }
        callers.push_back({function, destination, size_t(next - steps)});
        function = target;
        next = steps = image->code[target].data();
    };
    try {
        while (true) {
            step = next++;
            if constexpr (observed) {
                ctx.tick(*step->loc);
                if (debugger) debugger->visit(image->p, ctx, *step->loc);
            } else {
                ++ticks;
            }
            const int a = step->a, b = step->b, c = step->c;
            const auto k = step->k;
            switch (step->op) {
            case int(Op::Int):
                r[a] = cv_int(k);
                break;
            case int(Op::Float):
                r[a] = cv_float(std::bit_cast<double>(k));
                break;
            case int(Op::Float32):
                r[a] = cv_float32(std::bit_cast<float>(uint32_t(k)));
                break;
            case int(Op::Bool):
                r[a] = cv_bool(int(k));
                break;
            case int(Op::String):
                r[a] = cv_string(&ctx, image->p.strings[k].c_str());
                break;
            case int(Op::Move):
                move();
                break;
            case int(Op::Widen):
                r[a] = cv_float(double(r[b].i));
                break;
            case int(Op::WidenF32):
                r[a] = cv_float(double(r[b].f32));
                break;
            case int(Op::AddI):
                r[a] = cv_add(r[b], r[c]);
                break;
            case int(Op::SubI):
                r[a] = cv_sub(r[b], r[c]);
                break;
            case int(Op::MulI):
                r[a] = cv_mul(r[b], r[c]);
                break;
            case int(Op::DivI):
                r[a] = detail::divide(r[b], r[c]);
                break;
            case int(Op::ModI):
                r[a] = detail::remainder(r[b], r[c]);
                break;
            case int(Op::AndI):
                r[a] = cv_and(r[b], r[c]);
                break;
            case int(Op::OrI):
                r[a] = cv_or(r[b], r[c]);
                break;
            case int(Op::XorI):
                r[a] = cv_xor(r[b], r[c]);
                break;
            case int(Op::ShlI):
                r[a] = detail::shiftLeft(r[b], r[c]);
                break;
            case int(Op::ShrI):
                r[a] = detail::shiftRight(r[b], r[c]);
                break;
            case int(Op::NegI):
                r[a] = cv_sub(cv_int(0), r[b]);
                break;
            case int(Op::AddF):
                r[a] = cv_float(r[b].f + r[c].f);
                break;
            case int(Op::AddF32):
                r[a] = cv_float32(r[b].f32 + r[c].f32);
                break;
            case int(Op::SubF):
                r[a] = cv_float(r[b].f - r[c].f);
                break;
            case int(Op::SubF32):
                r[a] = cv_float32(r[b].f32 - r[c].f32);
                break;
            case int(Op::MulF):
                r[a] = cv_float(r[b].f * r[c].f);
                break;
            case int(Op::MulF32):
                r[a] = cv_float32(r[b].f32 * r[c].f32);
                break;
            case int(Op::DivF):
                r[a] = cv_fdiv(r[b], r[c]);
                break;
            case int(Op::DivF32):
                r[a] = cv_fdiv32(r[b], r[c]);
                break;
            case int(Op::NegF):
                r[a] = cv_float(-r[b].f);
                break;
            case int(Op::NegF32):
                r[a] = cv_float32(-r[b].f32);
                break;
            case int(Op::Concat):
                r[a] = cv_concat(&ctx, r[b], r[c]);
                break;
            case int(Op::Equal):
                r[a] = cv_equal(r[b], r[c]);
                break;
            case int(Op::LessI):
                r[a] = cv_bool(r[b].i < r[c].i);
                break;
            case int(Op::LeI):
                r[a] = cv_bool(r[b].i <= r[c].i);
                break;
            case int(Op::LessF):
                r[a] = cv_bool(r[b].f < r[c].f);
                break;
            case int(Op::LessF32):
                r[a] = cv_bool(r[b].f32 < r[c].f32);
                break;
            case int(Op::LeF):
                r[a] = cv_bool(r[b].f <= r[c].f);
                break;
            case int(Op::LeF32):
                r[a] = cv_bool(r[b].f32 <= r[c].f32);
                break;
            case int(Op::Not):
                r[a] = cv_bool(!r[b].i);
                break;
            case int(Op::Jump):
                next = steps + k;
                if (pause()) return false;
                break;
            case int(Op::Unless):
                if (!r[a].i) next = steps + k;
                break;
            case int(Op::Return): {
                const auto value = a < 0 ? cv_void() : r[a];
                if constexpr (observed) {
                    cv_leave(&ctx, value);
                } else {
                    const size_t size = image->functions[function].registers;
                    ctx.slots -= size;
                    ctx.registerCache.put(size, ctx.stack.back().regs);
                    ctx.stack.pop_back();
                }
                if (callers.empty()) {
                    if constexpr (!observed) ctx.ticks += ticks;
                    output = value;
                    return true;
                }
                const auto caller = callers.back();
                callers.pop_back();
                function = caller.function;
                steps = image->code[function].data();
                next = steps + caller.next;
                r = ctx.stack.back().regs.get();
                if (caller.result >= 0) r[caller.result] = value;
                if (pause()) return false;
                break;
            }
            case int(Op::Get):
                get();
                break;
            case int(Op::Set):
                detail::item(r[a], k) = r[b];
                break;
            case int(Op::Load):
                r[a] = detail::item(r[b], r[c].i);
                break;
            case int(Op::Store):
                detail::item(r[a], r[b].i) = r[c];
                break;
            case int(Op::Length):
                r[a] = detail::length(r[b]);
                break;
            case int(Op::Push):
                cv_push(r[a], r[b]);
                break;
            case int(Op::Pop):
                r[a] = cv_pop(r[b]);
                break;
            case int(Op::Remove):
                cv_remove(r[a], r[b].i);
                break;
            case int(Op::Clear):
                cv_clear(r[a]);
                break;
            case int(Op::Call):
            case int(Op::Dispatch):
            case int(Op::Virtual): {
                int target = int(k);
                if (step->op != int(Op::Call)) {
                    const auto receiver = r[step->args[0]];
                    target = step->op == int(Op::Dispatch)
                                 ? cv_dispatch(&ctx, receiver, target)
                                 : image->classes[detail::object(receiver).cls].methods[target];
                }
                if constexpr (!observed) {
                    const int cls = image->copyClasses[target];
                    if (cls >= 0 && ctx.canEnter(target)) {
                        const auto source = r[step->args[0]];
                        const auto count = image->p.classes[cls].fields.size();
                        if (source.tag == CV_OBJECT && source.obj &&
                            static_cast<HeapObject*>(source.obj)->values.size() >= count) {
                            // The caller still roots the source during allocation. The
                            // copy is a distinct object, even when identity is observed.
                            auto& fields = static_cast<HeapObject*>(source.obj)->values;
                            const auto copy = cv_new(&ctx, cls, int(count), fields.data());
                            ticks += image->p.functions[target].code.size();
                            if (a >= 0) r[a] = copy;
                            break;
                        }
                    }
                }
                enter(target);
                break;
            }
            case int(Op::Builtin): {
                publish();
                const auto result = cv_builtin(&ctx, int(k), gather());
                if (a >= 0) r[a] = result;
                if (reload && k == CV_Present) {
                    const auto position = next - steps;
                    reloadAtFrame();
                    steps = image->code[function].data();
                    next = steps + position;
                }
                break;
            }
            case int(Op::External): {
                publish();
                const auto* name = image->p.externals[k].name.c_str();
                auto& target = externals[k];
                if (!target) target = &detail::binding(&ctx, name);
                const auto result =
                    detail::invoke(&ctx, *target, name, step->result, gather(), step->count);
                if (a >= 0) r[a] = result;
                break;
            }
            case int(Op::New):
                r[a] = cv_new(&ctx, int(k), step->count, gather());
                break;
            case int(Op::Extend):
                r[a] = cv_extend(r[b], image->p.classes[k].base, int(k), step->count, gather());
                break;
            case int(Op::Array):
                r[a] = cv_array(&ctx, step->count, gather());
                break;
            case IntAdd:
                r[c] = cv_add(r[b], constant());
                break;
            case IntSub:
                r[c] = cv_sub(r[b], constant());
                break;
            case IntMul:
                r[c] = cv_mul(r[b], constant());
                break;
            case IntLess:
                r[c] = cv_bool(r[b].i < constant().i);
                break;
            case IntLe:
                r[c] = cv_bool(r[b].i <= constant().i);
                break;
            case IntWiden:
                r[b] = cv_float(double(constant().i));
                break;
            case LessIUnless:
                branch(a, r[b].i < r[c].i);
                break;
            case LeIUnless:
                branch(a, r[b].i <= r[c].i);
                break;
            case LessFUnless:
                branch(a, r[b].f < r[c].f);
                break;
            case LeFUnless:
                branch(a, r[b].f <= r[c].f);
                break;
            case NotUnless:
                branch(a, !r[b].i);
                break;
            case GetGet:
                get();
                second();
                get();
                break;
            case GetMove:
                get();
                second();
                move();
                break;
            case MoveGet:
                move();
                second();
                get();
                break;
            case MoveMove:
                move();
                second();
                move();
                break;
            case LoadMove:
                r[a] = detail::item(r[b], r[c].i);
                second();
                move();
                break;
            default:
                throw std::runtime_error("invalid opcode");
            }
        }
    } catch (...) {
        if constexpr (!observed) {
            // Native code may have left its own frame, with its own location, on the stack.
            if (step->op != int(Op::External) && step->op != int(Op::Builtin)) publish();
            ctx.ticks += ticks;
        }
        throw;
    }
}
} // namespace rook
