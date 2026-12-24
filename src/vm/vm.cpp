#include "rook/vm.hpp"
#include "../runtime/values.hpp"
#include "../runtime/plugin.hpp"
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
VM::VM(Program program, Options opts) : p(std::move(program)) {
    verify(p);
    if (opts.headless && !opts.frames) opts.frames = 1;
    ctx.options = std::move(opts);
    for (const auto& fn : p.externals)
        if (fn.name.starts_with(plugin::prefix))
            cv_plugin_require(&ctx, fn.name.c_str(), plugin::signature(fn).c_str());
    if (ctx.options.debug) debugger = std::make_unique<Debugger>();
    refreshMetadata();
}
void VM::refreshMetadata() {
    files.clear();
    functions.clear();
    copyClasses.clear();
    classes.clear();
    for (auto& s : p.files)
        files.push_back(s.c_str());
    for (auto& f : p.functions) {
        functions.push_back({f.name.c_str(), int(f.regs.size()), f.params});
        copyClasses.push_back(p.recordCopy(f));
    }
    dispatch.clear();
    for (auto& c : p.classes) {
        dispatch.push_back(p.dispatchTable(c));
        classes.push_back({c.name.c_str(), c.methods.data(), dispatch.back().data()});
    }
    ctx.module = {files.data(), functions.data(), classes.data()};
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
            requireLayout(p, *candidate);
            pending = std::make_unique<PendingReload>(std::move(*candidate));
        } else if (!pending || std::chrono::steady_clock::now() < pending->retry)
            return;
        if (auto blocked = blockedBy(p, pending->program, ctx); !blocked.empty()) {
            pending->retry = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
            // The main loop never leaves the stack, so report each candidate only once.
            if (!pending->reported)
                std::cerr << "[rook] keeping current code: " << blocked << ", will retry\n";
            pending->reported = true;
            return;
        }
        p = std::move(pending->program);
        pending.reset();
        refreshMetadata();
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
        ~Shutdown() { detail::stopPlugins(ctx); }
    } shutdown{ctx};
    try {
        detail::startPlugins(ctx);
        bool observed = debugger || ctx.options.limit || ctx.options.profile;
        CvValue result = observed ? call<true>(p.entry, nullptr) : call<false>(p.entry, nullptr);
        ctx.finish();
        return result.tag == CV_INT ? int(result.i) : 0;
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("runtime error: ") + e.what() + ctx.trace());
    }
}
template <bool observed> CvValue VM::call(int id, const CvValue* args) {
    auto* r = cv_enter(&ctx, id, args);
    const Ins* code = p.functions[id].code.data();
    size_t pc = 0;
    CvValue local[8];
    std::vector<CvValue> overflow;
    while (true) {
        auto& ins = code[pc++];
        if constexpr (observed) {
            ctx.tick(ins.loc);
            if (debugger) debugger->visit(p, ctx, ins.loc);
        } else {
            ++ctx.ticks;
        }
        // Publish only where an operation can fail, enter the host or nest a call.
        // The ordinary arithmetic and branch paths need no second opcode test.
        auto publish = [&] {
            if constexpr (!observed) ctx.stack.back().loc = ins.loc;
        };
        int a = ins.a, b = ins.b, c = ins.c;
        auto k = ins.imm;
        // A nested call may reload and release the caller's old instructions.
        const auto op = ins.op;
        switch (op) {
        case Op::Int:
            r[a] = cv_int(k);
            break;
        case Op::Float:
            r[a] = cv_float(std::bit_cast<double>(k));
            break;
        case Op::Float32:
            r[a] = cv_float32(std::bit_cast<float>(uint32_t(k)));
            break;
        case Op::Bool:
            r[a] = cv_bool(int(k));
            break;
        case Op::String:
            publish();
            r[a] = cv_string(&ctx, p.strings[k].c_str());
            break;
        case Op::Move:
            r[a] = r[b];
            break;
        case Op::Widen:
            r[a] = cv_float(double(r[b].i));
            break;
        case Op::WidenF32:
            r[a] = cv_float(double(r[b].f32));
            break;
        case Op::AddI:
            r[a] = cv_add(r[b], r[c]);
            break;
        case Op::SubI:
            r[a] = cv_sub(r[b], r[c]);
            break;
        case Op::MulI:
            r[a] = cv_mul(r[b], r[c]);
            break;
        case Op::DivI:
            publish();
            r[a] = detail::divide(r[b], r[c]);
            break;
        case Op::ModI:
            publish();
            r[a] = detail::remainder(r[b], r[c]);
            break;
        case Op::AndI:
            r[a] = cv_and(r[b], r[c]);
            break;
        case Op::OrI:
            r[a] = cv_or(r[b], r[c]);
            break;
        case Op::XorI:
            r[a] = cv_xor(r[b], r[c]);
            break;
        case Op::ShlI:
            publish();
            r[a] = detail::shiftLeft(r[b], r[c]);
            break;
        case Op::ShrI:
            publish();
            r[a] = detail::shiftRight(r[b], r[c]);
            break;
        case Op::NegI:
            r[a] = cv_sub(cv_int(0), r[b]);
            break;
        case Op::AddF:
            r[a] = cv_float(r[b].f + r[c].f);
            break;
        case Op::AddF32:
            r[a] = cv_float32(r[b].f32 + r[c].f32);
            break;
        case Op::SubF:
            r[a] = cv_float(r[b].f - r[c].f);
            break;
        case Op::SubF32:
            r[a] = cv_float32(r[b].f32 - r[c].f32);
            break;
        case Op::MulF:
            r[a] = cv_float(r[b].f * r[c].f);
            break;
        case Op::MulF32:
            r[a] = cv_float32(r[b].f32 * r[c].f32);
            break;
        case Op::DivF:
            publish();
            r[a] = cv_fdiv(r[b], r[c]);
            break;
        case Op::DivF32:
            publish();
            r[a] = cv_fdiv32(r[b], r[c]);
            break;
        case Op::NegF:
            r[a] = cv_float(-r[b].f);
            break;
        case Op::NegF32:
            r[a] = cv_float32(-r[b].f32);
            break;
        case Op::Concat:
            publish();
            r[a] = cv_concat(&ctx, r[b], r[c]);
            break;
        case Op::Equal:
            publish();
            r[a] = cv_equal(r[b], r[c]);
            break;
        case Op::LessI:
            r[a] = cv_bool(r[b].i < r[c].i);
            break;
        case Op::LeI:
            r[a] = cv_bool(r[b].i <= r[c].i);
            break;
        case Op::LessF:
            r[a] = cv_bool(r[b].f < r[c].f);
            break;
        case Op::LessF32:
            r[a] = cv_bool(r[b].f32 < r[c].f32);
            break;
        case Op::LeF:
            r[a] = cv_bool(r[b].f <= r[c].f);
            break;
        case Op::LeF32:
            r[a] = cv_bool(r[b].f32 <= r[c].f32);
            break;
        case Op::Not:
            r[a] = cv_bool(!r[b].i);
            break;
        case Op::Jump:
            pc = k;
            break;
        case Op::Unless:
            if (!r[a].i) pc = k;
            break;
        case Op::Return:
            return cv_leave(&ctx, a < 0 ? cv_void() : r[a]);
        case Op::Get:
            publish();
            r[a] = detail::item(r[b], k);
            break;
        case Op::Set:
            publish();
            detail::item(r[a], k) = r[b];
            break;
        case Op::Load:
            publish();
            r[a] = detail::item(r[b], r[c].i);
            break;
        case Op::Store:
            publish();
            detail::item(r[a], r[b].i) = r[c];
            break;
        case Op::Length:
            publish();
            r[a] = detail::length(r[b]);
            break;
        case Op::Push:
            publish();
            cv_push(r[a], r[b]);
            break;
        case Op::Pop:
            publish();
            r[a] = cv_pop(r[b]);
            break;
        case Op::Remove:
            publish();
            cv_remove(r[a], r[b].i);
            break;
        case Op::Clear:
            publish();
            cv_clear(r[a]);
            break;
        case Op::Call:
        case Op::Dispatch:
        case Op::Virtual:
        case Op::Builtin:
        case Op::External:
        case Op::New:
        case Op::Extend:
        case Op::Array: {
            publish();
            const int n = int(ins.args.size());
            auto* data = local;
            if (ins.args.size() > std::size(local)) {
                overflow.resize(ins.args.size());
                data = overflow.data();
            }
            for (int j = 0; j < n; ++j)
                data[j] = r[ins.args[j]];
            CvValue result;
            if (op == Op::Call || op == Op::Dispatch || op == Op::Virtual) {
                int target = int(k);
                if (op == Op::Dispatch)
                    target = cv_dispatch(&ctx, data[0], target);
                else if (op == Op::Virtual)
                    target = cv_method(&ctx, data[0], target);
                int cls = copyClasses[target];
                if (!observed && cls >= 0 && ctx.canEnter(target) && data[0].tag == CV_OBJECT &&
                    data[0].obj &&
                    static_cast<HeapObject*>(data[0].obj)->values.size() >=
                        p.classes[cls].fields.size()) {
                    // The caller still roots the source during allocation. The
                    // copy is a distinct object, even when identity is observed.
                    auto& fields = static_cast<HeapObject*>(data[0].obj)->values;
                    result = cv_new(&ctx, cls, int(p.classes[cls].fields.size()), fields.data());
                    ctx.ticks += p.functions[target].code.size();
                } else {
                    result = call<observed>(target, data);
                    // A presentation in a nested call can replace the program.
                    code = p.functions[id].code.data();
                }
            } else if (op == Op::Builtin)
                result = cv_builtin(&ctx, int(k), data);
            else if (op == Op::External) {
                const auto& fn = p.externals[k];
                result = cv_external(&ctx, fn.name.c_str(), tagFor(fn.result), data, n);
            } else if (op == Op::New)
                result = cv_new(&ctx, int(k), n, data);
            else if (op == Op::Extend)
                result = cv_extend(r[b], p.classes[k].base, int(k), n, data);
            else
                result = cv_array(&ctx, n, data);
            if (a >= 0) r[a] = result;
            if (reload && op == Op::Builtin && k == CV_Present) {
                reloadAtFrame();
                code = p.functions[id].code.data();
            }
            break;
        }
        default:
            throw std::runtime_error("invalid opcode");
        }
    }
}
} // namespace rook
