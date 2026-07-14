#include "rook/vm.hpp"
#include "../jit/engine.hpp"
#include "../runtime/values.hpp"
#include "../runtime/plugin.hpp"
#include "../runtime/threads.hpp"
#include "rook/plugin_contract.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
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
        const auto& frame = ctx.stack.back();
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
                        frame.written[i])
                        std::cerr << fn.regs[i].name << " = "
                                  << display(ctx, boxed(frame.regs[i], tagFor(fn.regs[i].type)))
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
    LoadMove,
    // Operations specialized by type.
    EqualF,
    EqualF32,
    EqualText,
    EqualBytes,
    Never,
    LoadF32,
    LoadBool,
    StoreF32,
    StoreBool,
    PushF32,
    PushBool,
    PopF32,
    PopBool,
    TextLength,
    BytesLength,
    Copy
};
// An instruction prepared for execution. The bytecode stays the source of every operand,
// so a pair keeps the second instruction in place for jumps to it.
struct Step {
    int op, a, b, c;
    int64_t k;
    const int* args;
    int count;
    uint32_t site;
    uint8_t tag, result; // The type of an element or a value, and of the result.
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
    std::vector<CvClass> classes;
    std::vector<std::vector<int>> dispatch;
    std::vector<std::vector<uint8_t>> fields;
    std::vector<CvSite> sites;
    std::vector<uint32_t> first; // Site of each function.
    std::vector<CvText> strings;
    std::vector<std::vector<uint8_t>> tags; // By function and register.
    std::vector<std::vector<int>> references;
    std::vector<std::vector<Step>> code;
    // Shared by the threads that run this image. A program that can be replaced has an
    // engine of its own.
    mutable std::shared_ptr<jit::Engine> engine;
    mutable std::mutex lock;
    CvModule module() const {
        return {files.data(), functions.data(), classes.data(),
                sites.data(), int(functions.size()), int(classes.size())};
    }
    // Compiled code that is still active keeps the sites of the previous image.
    Image(Program program, bool pairs, const Image* previous = nullptr) : p(std::move(program)) {
        if (previous) sites = previous->sites;
        for (auto& s : p.files)
            files.push_back(s.c_str());
        for (auto& s : p.strings)
            strings.push_back({s.data(), s.size()});
        for (auto& f : p.functions) {
            functions.push_back({f.name.c_str(), int(f.regs.size()), f.params, taskMethod(f)});
            auto& types = tags.emplace_back();
            auto& refs = references.emplace_back();
            for (size_t i = 0; i < f.regs.size(); ++i) {
                types.push_back(uint8_t(tagFor(f.regs[i].type)));
                if (managed(types.back())) refs.push_back(int(i));
            }
        }
        const auto reserve = p.reservedFields();
        for (size_t i = 0; i < p.classes.size(); ++i) {
            auto& c = p.classes[i];
            dispatch.push_back(p.dispatchTable(c));
            auto& types = fields.emplace_back();
            for (auto& field : c.fields)
                types.push_back(uint8_t(tagFor(field.type)));
            classes.push_back({c.name.c_str(), c.methods.data(), dispatch.back().data(),
                               types.data(), int(types.size()), reserve[i]});
        }
        code.reserve(p.functions.size());
        for (size_t i = 0; i < p.functions.size(); ++i) {
            auto& fn = p.functions[i];
            auto& steps = code.emplace_back();
            first.push_back(uint32_t(sites.size()));
            steps.reserve(fn.code.size());
            for (auto& ins : fn.code) {
                steps.push_back(prepare(ins, i));
                sites.push_back({int(i), ins.loc.file, ins.loc.line, ins.loc.column});
            }
            // Front to back, so that each second instruction is still in its original form.
            if (pairs)
                for (size_t j = 0; j + 1 < steps.size(); ++j)
                    fuse(steps[j], steps[j + 1]);
        }
    }

  private:
    Step prepare(const Ins& ins, size_t function) const {
        const auto& f = p.functions[function];
        const auto tag = [&](int r) { return r < 0 ? uint8_t(CV_VOID) : tags[function][r]; };
        Step step{int(ins.op), ins.a, ins.b, ins.c, ins.imm, ins.args.data(),
                  int(ins.args.size()), uint32_t(sites.size()), 0, tag(ins.a)};
        const auto specialize = [&](int array, int narrow, int boolean) {
            step.tag = uint8_t(tagFor(element(f.regs[array].type)));
            if (step.tag == CV_FLOAT32) step.op = narrow;
            if (step.tag == CV_BOOL) step.op = boolean;
        };
        switch (ins.op) {
        case Op::Equal: {
            const int type = tag(ins.b);
            step.op = type != tag(ins.c)    ? Never
                      : type == CV_FLOAT   ? EqualF
                      : type == CV_FLOAT32 ? EqualF32
                      : type == CV_STRING  ? EqualText
                      : type == CV_BYTES   ? EqualBytes
                                           : int(Op::Equal);
            break;
        }
        case Op::Load:
            specialize(ins.b, LoadF32, LoadBool);
            break;
        case Op::Store:
            specialize(ins.a, StoreF32, StoreBool);
            break;
        case Op::Push:
            specialize(ins.a, PushF32, PushBool);
            break;
        case Op::Pop:
            specialize(ins.b, PopF32, PopBool);
            break;
        case Op::Array:
            step.tag = uint8_t(tagFor(element(f.regs[ins.a].type)));
            break;
        case Op::Length:
            if (tag(ins.b) == CV_STRING) step.op = TextLength;
            if (tag(ins.b) == CV_BYTES) step.op = BytesLength;
            break;
        case Op::External:
            step.result = uint8_t(tagFor(p.externals[ins.imm].result));
            break;
        case Op::Call:
            if (const int cls = p.recordCopy(p.functions[ins.imm]); cls >= 0) {
                step.op = Copy;
                step.b = ins.args[0];
                step.c = cls;
            }
            break;
        default:
            break;
        }
        return step;
    }
};
struct VM::Host final : jit::Host {
    VM& vm;
    std::shared_ptr<jit::Engine> shared;
    Host(VM& vm, std::shared_ptr<jit::Engine> engine) : vm(vm), shared(std::move(engine)) {}
    CvSlot interpret(CvCall* record, int function, const CvSlot* arguments) override {
        vm.ctx.top = record - 1;
        return vm.execute<false>(function, arguments);
    }
    void presented() override {
        if (vm.reload) vm.reloadAtFrame();
    }
    jit::Engine& engine() override { return *shared; }
    const Program& program() const override { return vm.image->p; }
};
struct VM::Worker final : rook::Worker {
    VM vm;
    Worker(std::shared_ptr<const Image> image, const Options& options)
        : vm(std::move(image), options) {}
    CvContext& context() override { return vm.ctx; }
    void call(int function, CvValue self) override { vm.start(function, self.obj); }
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
    ctx.turns = int64_t(ctx.options.turns);
    ctx.load(image->module(), image->strings.data(), image->strings.size());
    ctx.references = image->references;
    ctx.makeWorker = [shared = image](const Options& options) -> std::unique_ptr<rook::Worker> {
        return std::make_unique<Worker>(shared, options);
    };
}
// Sessions that observe every instruction stay in the interpreter.
void VM::translate() {
    if (host || counted(ctx.options) || ctx.options.interpret) return;
#ifndef __EMSCRIPTEN__
    if (ctx.options.turns) return; // Only WebAssembly code counts them.
#endif
    std::shared_ptr<jit::Engine> engine;
    if (reload) {
        engine = jit::Engine::create(image->p, image->first, true, ctx.options);
    } else {
        std::lock_guard guard(image->lock);
        if (!image->engine)
            image->engine = jit::Engine::create(image->p, image->first, false, ctx.options);
        engine = image->engine;
    }
    if (!engine) return;
    host = std::make_unique<Host>(*this, std::move(engine));
    ctx.machine = static_cast<jit::Host*>(host.get());
    ready = host->shared->ready();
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
    if (name.starts_with(frame)) {
        size_t factory = 0;
        auto parsed = std::from_chars(name.data() + frame.size(),
                                      name.data() + name.size(), factory);
        if (parsed.ec == std::errc{} && factory < p.functions.size())
            return "coroutine " + displayName(p.functions[factory].name);
        if (auto pos = name.find(task); pos != name.npos)
            return "coroutine " + displayName(name.substr(pos + task.size()));
    }
    return kind + " " + displayName(name);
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
            if (!displayName(item.name).starts_with("$")) return &item.name;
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
std::string blockedBy(const Program& a, const Program& b, CvContext& ctx) {
    std::map<int, const char*> live;
    for (int i = 0; i < ctx.depth(); ++i)
        live.emplace(ctx.site(i).function, " is active");
    // A suspended coroutine has left the stack, but still owns a continuation
    // in its resume method. The first field is the compiler-generated state.
    ctx.collect();
    ctx.heap.each([&](HeapObject* obj) {
        if (obj->head.kind != CV_OBJECT_CELL) return;
        auto& cls = a.classes[obj->head.cls];
        if (cls.name.starts_with("$frame") && !cls.methods.empty() && !cls.fields.empty() &&
            cls.fields[0].type == "Int" && fields(obj)[0].i > 0)
            live.emplace(cls.methods.front(), " is suspended");
    });
    for (auto [index, state] : live)
        if (!sameCode(a, b, index)) return label(a, "function", a.functions[index].name) + state;
    return {};
}
} // namespace
// Active code keeps using the numbers of its string constants.
void keepStrings(Program& next, const Program& current) {
    const auto offset = int64_t(current.strings.size());
    next.strings.insert(next.strings.begin(), current.strings.begin(), current.strings.end());
    for (auto& f : next.functions)
        for (auto& i : f.code)
            if (i.op == Op::String) i.imm += offset;
}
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
        if (host) keepStrings(pending->program, image->p);
        auto next = std::make_shared<Image>(std::move(pending->program), !counted(ctx.options),
                                            host ? image.get() : nullptr);
        install(next);
        if (host) host->shared->replace(image->p, image->first);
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
        ctx.externals.clear();
        const int entry = image->p.entry;
        const auto result = start(entry, nullptr);
        detail::stopThreads(ctx);
        ctx.finish();
        return image->p.functions[entry].result == "Int" ? int(result.i) : 0;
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
constexpr int turnsAtOnce = 20000;
CvSlot VM::start(int function, void* self) {
    CvSlot argument;
    argument.obj = self;
    translate();
    if (counted(ctx.options)) return execute<true>(function, &argument);
    if (!host) return execute<false>(function, &argument);
    ctx.enterThread();
    auto* const outer = ctx.top;
    const auto result = host->shared->call(ctx, outer + 1, function, &argument);
    ctx.top = outer;
    return result;
}
template <bool observed> CvSlot VM::execute(int entry, const CvSlot* arguments) {
    ctx.stack.reserve(256);
    Position at{entry};
    at.callers.reserve(64);
    auto* registers = enter<observed>(entry);
    for (int i = 0; i < image->functions[entry].params; ++i) registers[i] = arguments[i];
    if (image->functions[entry].params) ctx.top->self = registers[0].obj;
    if constexpr (observed) cv_profile_enter(&ctx, ctx.top, entry);
    CvSlot result;
    result.i = 0;
    // A WebAssembly engine only switches to optimized code when a function is entered,
    // so a program has to leave the loop now and then.
    while (!resume<observed>(at, result)) {
        detail::checkStopped(ctx);
        if (ctx.options.turns && (ctx.turns -= turnsAtOnce) < 0)
            throw std::runtime_error("instruction limit exceeded");
    }
    return result;
}
// Reserve cleared registers. The caller has checked the depth and fills in the arguments.
template <bool observed> CASTLE_INLINE inline CvSlot* VM::enter(int target) {
    const auto& fn = image->functions[target];
    if (ctx.top + 1 >= ctx.limit || ctx.registers.slots + size_t(fn.registers) > 4194304)
        [[unlikely]]
        throw std::runtime_error("stack overflow");
    int segment;
    auto* regs = ctx.registers.push(size_t(fn.registers), segment);
    std::memset(static_cast<void*>(regs), 0, size_t(fn.registers) * sizeof(CvSlot));
    ctx.stack.push_back({target, regs, segment});
    (++ctx.top)->site = 0;
    if (observed && ctx.options.debug) {
        auto& written = ctx.stack.back().written;
        written.assign(size_t(fn.registers), false);
        std::fill_n(written.begin(), fn.params, true);
    }
    return regs;
}
template <bool observed> bool VM::resume(Position& at, CvSlot& output) {
    auto& callers = at.callers;
    int function = at.function;
    auto* r = ctx.stack.back().regs;
    const Step* steps = image->code[function].data();
    const Step* next = steps + at.next;
    const Step* step = next;
    int budget = turnsAtOnce;
    uint64_t ticks = 0;
    CvValue local[8];
    std::vector<CvValue> overflow;
    bool outside = false; // In compiled code, which has records of its own.

    // Locations are only needed for errors and nested calls.
    auto publish = [&]() CASTLE_INLINE { ctx.top->site = step->site; };
    auto second = [&]() CASTLE_INLINE {
        step = next++;
        ++ticks;
    };
    auto get = [&]() CASTLE_INLINE {
        r[step->a] = static_cast<CvObject*>(r[step->b].obj)->fields[step->k];
    };
    auto move = [&]() CASTLE_INLINE { r[step->a] = r[step->b]; };
    auto branch = [&](int slot, bool condition) CASTLE_INLINE {
        r[slot].i = condition;
        ++ticks;
        next = condition ? next + 1 : steps + step->k;
    };
    auto constant = [&]() CASTLE_INLINE {
        ++ticks;
        ++next;
        return r[step->a].i = step->k;
    };
    auto array = [&](int slot) CASTLE_INLINE { return static_cast<CvArray*>(r[slot].obj); };
    // The address of a checked element.
    auto item = [&](int slot, int index) CASTLE_INLINE {
        auto* a = array(slot);
        const int64_t i = r[index].i;
        if (uint64_t(i) >= uint64_t(a->length)) [[unlikely]]
            cv_bounds_error(i, a->length);
        return std::pair(a->data, i);
    };
    auto append = [&](int slot, int tag) CASTLE_INLINE {
        auto* a = array(slot);
        if (a->length == a->capacity) [[unlikely]] {
            publish();
            cv_grow(&ctx, a, tag);
        }
        return std::pair(a->data, a->length++);
    };
    auto last = [&](int slot) CASTLE_INLINE {
        auto* a = array(slot);
        if (!a->length) [[unlikely]]
            cv_pop_error();
        return std::pair(a->data, --a->length);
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
        const auto* tags = image->tags[function].data();
        for (int j = 0; j < step->count; ++j)
            data[j] = boxed(r[step->args[j]], tags[step->args[j]]);
        return data;
    };
    auto object = [&](int cls, const CvSlot* values, const int* args, int first, int count)
                      CASTLE_INLINE {
        publish();
        const size_t bytes =
            sizeof(CvHeader) + size_t(image->classes[cls].reserve) * sizeof(CvSlot);
        auto* cell =
            static_cast<CvObject*>(observed ? ctx.cell(bytes) : cv_allocate(&ctx, bytes));
        cell->head = {CV_OBJECT_CELL, 0, 0, 0, cls};
        for (int j = 0; j < count; ++j)
            cell->fields[first + j] = args ? r[args[j]] : values[j];
        return cell;
    };
    auto invoke = [&](int target) CASTLE_INLINE {
        publish();
        const int destination = step->a;
        if constexpr (!observed)
            if (ready && ready[target]) [[unlikely]] {
                auto* const outer = ctx.top;
                std::vector<CvSlot> values(size_t(step->count) + 1);
                for (int j = 0; j < step->count; ++j)
                    values[size_t(j)] = r[step->args[j]];
                outside = true;
                const auto value = host->shared->call(ctx, outer + 1, target, values.data());
                outside = false;
                ctx.top = outer;
                if (destination >= 0) r[destination] = value;
                return;
            }
        const auto* source = r;
        auto* registers = enter<observed>(target);
        for (int j = 0; j < step->count; ++j)
            registers[j] = source[step->args[j]];
        if (step->count) ctx.top->self = registers[0].obj;
        r = registers;
        if constexpr (observed) cv_profile_enter(&ctx, ctx.top, target);
        callers.push_back({function, destination, size_t(next - steps)});
        function = target;
        next = steps = image->code[target].data();
    };
    try {
        while (true) {
            step = next++;
            if constexpr (observed) {
                cv_tick(&ctx, ctx.top, step->site);
                if (debugger) {
                    debugger->visit(image->p, ctx, image->p.functions[function].code[size_t(step - steps)].loc);
                    if (step->a >= 0) ctx.stack.back().written[step->a] = true;
                }
            } else {
                ++ticks;
            }
            const int a = step->a, b = step->b, c = step->c;
            const auto k = step->k;
            switch (step->op) {
            case int(Op::Int):
            case int(Op::Float):
            case int(Op::Bool):
                r[a].i = k;
                break;
            case int(Op::Float32):
                r[a].f32 = std::bit_cast<float>(uint32_t(k));
                break;
            case int(Op::String):
                r[a].obj = ctx.strings[k];
                break;
            case int(Op::Move):
                move();
                break;
            case int(Op::Widen):
                r[a].f = double(r[b].i);
                break;
            case int(Op::WidenF32):
                r[a].f = double(r[b].f32);
                break;
            case int(Op::AddI):
                r[a].i = int64_t(uint64_t(r[b].i) + uint64_t(r[c].i));
                break;
            case int(Op::SubI):
                r[a].i = int64_t(uint64_t(r[b].i) - uint64_t(r[c].i));
                break;
            case int(Op::MulI):
                r[a].i = int64_t(uint64_t(r[b].i) * uint64_t(r[c].i));
                break;
            case int(Op::DivI):
                if (!r[c].i) [[unlikely]]
                    cv_division_error(0);
                r[a].i = r[c].i == -1 ? int64_t(0 - uint64_t(r[b].i)) : r[b].i / r[c].i;
                break;
            case int(Op::ModI):
                if (!r[c].i) [[unlikely]]
                    cv_division_error(1);
                r[a].i = r[c].i == -1 ? 0 : r[b].i % r[c].i;
                break;
            case int(Op::AndI):
                r[a].i = r[b].i & r[c].i;
                break;
            case int(Op::OrI):
                r[a].i = r[b].i | r[c].i;
                break;
            case int(Op::XorI):
                r[a].i = r[b].i ^ r[c].i;
                break;
            case int(Op::ShlI):
                if (uint64_t(r[c].i) > 63) [[unlikely]]
                    cv_shift_error(r[c].i);
                r[a].i = int64_t(uint64_t(r[b].i) << r[c].i);
                break;
            case int(Op::ShrI):
                if (uint64_t(r[c].i) > 63) [[unlikely]]
                    cv_shift_error(r[c].i);
                r[a].i = r[b].i >> r[c].i;
                break;
            case int(Op::NegI):
                r[a].i = int64_t(0 - uint64_t(r[b].i));
                break;
            case int(Op::AddF):
                r[a].f = r[b].f + r[c].f;
                break;
            case int(Op::AddF32):
                r[a].f32 = r[b].f32 + r[c].f32;
                break;
            case int(Op::SubF):
                r[a].f = r[b].f - r[c].f;
                break;
            case int(Op::SubF32):
                r[a].f32 = r[b].f32 - r[c].f32;
                break;
            case int(Op::MulF):
                r[a].f = r[b].f * r[c].f;
                break;
            case int(Op::MulF32):
                r[a].f32 = r[b].f32 * r[c].f32;
                break;
            case int(Op::DivF):
                if (!r[c].f) [[unlikely]]
                    cv_division_error(0);
                r[a].f = r[b].f / r[c].f;
                break;
            case int(Op::DivF32):
                if (!r[c].f32) [[unlikely]]
                    cv_division_error(0);
                r[a].f32 = r[b].f32 / r[c].f32;
                break;
            case int(Op::NegF):
                r[a].f = -r[b].f;
                break;
            case int(Op::NegF32):
                r[a].f32 = -r[b].f32;
                break;
            case int(Op::Concat):
                publish();
                r[a].obj = cv_join(&ctx, r[b].obj, r[c].obj);
                break;
            case int(Op::Equal):
                r[a].i = r[b].i == r[c].i;
                break;
            case EqualF:
                r[a].i = r[b].f == r[c].f;
                break;
            case EqualF32:
                r[a].i = r[b].f32 == r[c].f32;
                break;
            case EqualText:
                r[a].i = cv_same_text(r[b].obj, r[c].obj);
                break;
            case EqualBytes:
                r[a].i = cv_same_bytes(r[b].obj, r[c].obj);
                break;
            case Never:
                r[a].i = 0;
                break;
            case int(Op::LessI):
                r[a].i = r[b].i < r[c].i;
                break;
            case int(Op::LeI):
                r[a].i = r[b].i <= r[c].i;
                break;
            case int(Op::LessF):
                r[a].i = r[b].f < r[c].f;
                break;
            case int(Op::LessF32):
                r[a].i = r[b].f32 < r[c].f32;
                break;
            case int(Op::LeF):
                r[a].i = r[b].f <= r[c].f;
                break;
            case int(Op::LeF32):
                r[a].i = r[b].f32 <= r[c].f32;
                break;
            case int(Op::Not):
                r[a].i = !r[b].i;
                break;
            case int(Op::Jump):
                next = steps + k;
                if (next <= step && pause()) {
                    publish();
                    return false;
                }
                break;
            case int(Op::Unless):
                if (!r[a].i) next = steps + k;
                break;
            case int(Op::Return): {
                CvSlot value;
                value.i = 0;
                if (a >= 0) value = r[a];
                if constexpr (observed)
                    cv_profile_leave(&ctx, ctx.top, step->result == CV_BOOL && value.i);
                auto& frame = ctx.stack.back();
                ctx.registers.pop(size_t(image->functions[function].registers), frame.regs,
                                  frame.segment);
                ctx.stack.pop_back();
                --ctx.top;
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
                r = ctx.stack.back().regs;
                if (caller.result >= 0) r[caller.result] = value;
                if (pause()) return false;
                break;
            }
            case int(Op::Get):
                get();
                break;
            case int(Op::Set):
                static_cast<CvObject*>(r[a].obj)->fields[k] = r[b];
                break;
            case int(Op::Load): {
                const auto [data, i] = item(b, c);
                r[a] = static_cast<CvSlot*>(data)[i];
                break;
            }
            case LoadF32: {
                const auto [data, i] = item(b, c);
                r[a].f32 = static_cast<float*>(data)[i];
                break;
            }
            case LoadBool: {
                const auto [data, i] = item(b, c);
                r[a].i = static_cast<uint8_t*>(data)[i];
                break;
            }
            case int(Op::Store): {
                const auto [data, i] = item(a, b);
                static_cast<CvSlot*>(data)[i] = r[c];
                break;
            }
            case StoreF32: {
                const auto [data, i] = item(a, b);
                static_cast<float*>(data)[i] = r[c].f32;
                break;
            }
            case StoreBool: {
                const auto [data, i] = item(a, b);
                static_cast<uint8_t*>(data)[i] = uint8_t(r[c].i);
                break;
            }
            case int(Op::Length):
                r[a].i = array(b)->length;
                break;
            case TextLength:
                r[a].i = cv_text_length(r[b].obj);
                break;
            case BytesLength:
                r[a].i = cv_bytes_length(r[b].obj);
                break;
            case int(Op::Push): {
                const auto [data, i] = append(a, step->tag);
                static_cast<CvSlot*>(data)[i] = r[b];
                break;
            }
            case PushF32: {
                const auto [data, i] = append(a, step->tag);
                static_cast<float*>(data)[i] = r[b].f32;
                break;
            }
            case PushBool: {
                const auto [data, i] = append(a, step->tag);
                static_cast<uint8_t*>(data)[i] = uint8_t(r[b].i);
                break;
            }
            case int(Op::Pop): {
                const auto [data, i] = last(b);
                r[a] = static_cast<CvSlot*>(data)[i];
                break;
            }
            case PopF32: {
                const auto [data, i] = last(b);
                r[a].f32 = static_cast<float*>(data)[i];
                break;
            }
            case PopBool: {
                const auto [data, i] = last(b);
                r[a].i = static_cast<uint8_t*>(data)[i];
                break;
            }
            case int(Op::Remove):
                cv_remove_at(array(a), r[b].i);
                break;
            case int(Op::Clear):
                array(a)->length = 0;
                break;
            case Copy:
                if constexpr (!observed) {
                    if (ctx.top + 1 < ctx.limit &&
                        ctx.registers.slots + size_t(image->functions[k].registers) <= 4194304) {
                        const int count = image->classes[c].count;
                        auto* copy = object(c, nullptr, nullptr, 0, 0);
                        std::copy_n(static_cast<CvObject*>(r[b].obj)->fields, count, copy->fields);
                        ticks += image->code[k].size();
                        r[a].obj = copy;
                        break;
                    }
                }
                invoke(int(k));
                break;
            case int(Op::Call):
                invoke(int(k));
                break;
            case int(Op::Dispatch):
                publish();
                invoke(cv_find_method(&ctx, r[step->args[0]].obj, int(k)));
                break;
            case int(Op::Virtual):
                invoke(image->classes[static_cast<CvHeader*>(r[step->args[0]].obj)->cls].methods[k]);
                break;
            case int(Op::Builtin): {
                publish();
                const auto result = cv_builtin(&ctx, int(k), gather());
                if (a >= 0) r[a] = slot(result);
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
                const auto result = cv_external(&ctx, int(k), image->p.externals[k].name.c_str(),
                                                CvTag(step->result), gather(), step->count);
                if (a >= 0) r[a] = slot(result);
                break;
            }
            case int(Op::New):
                r[a].obj = object(int(k), nullptr, step->args, 0, step->count);
                break;
            case int(Op::Extend): {
                auto* cell = static_cast<CvObject*>(r[b].obj);
                if (cell->head.cls != image->p.classes[k].base)
                    cv_layout_error();
                const int first = image->classes[k].count - step->count;
                for (int j = 0; j < step->count; ++j)
                    cell->fields[first + j] = r[step->args[j]];
                cell->head.cls = int32_t(k);
                r[a].obj = cell;
                break;
            }
            case int(Op::Array): {
                publish();
                auto* created = cv_new_array(&ctx, step->tag, step->count);
                const Elements values(*created);
                for (int j = 0; j < step->count; ++j)
                    values.set(size_t(j), boxed(r[step->args[j]], step->tag));
                r[a].obj = created;
                break;
            }
            case IntAdd:
                r[c].i = int64_t(uint64_t(r[b].i) + uint64_t(constant()));
                break;
            case IntSub:
                r[c].i = int64_t(uint64_t(r[b].i) - uint64_t(constant()));
                break;
            case IntMul:
                r[c].i = int64_t(uint64_t(r[b].i) * uint64_t(constant()));
                break;
            case IntLess:
                r[c].i = r[b].i < constant();
                break;
            case IntLe:
                r[c].i = r[b].i <= constant();
                break;
            case IntWiden:
                r[b].f = double(constant());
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
            case LoadMove: {
                const auto [data, i] = item(b, c);
                r[a] = static_cast<CvSlot*>(data)[i];
                second();
                move();
                break;
            }
            default:
                throw std::runtime_error("invalid opcode");
            }
        }
    } catch (...) {
        if constexpr (!observed) ctx.ticks += ticks;
        // Host code may have left a record of its own, with its own site.
        if (!outside && step->op != int(Op::External) && step->op != int(Op::Builtin)) publish();
        throw;
    }
}
} // namespace rook
