#include "rook/program.hpp"
#include "rook/castle.h"
#include "rook/plugin_contract.hpp"
#include <algorithm>
#include <deque>
#include <optional>
#include <set>
#include <string_view>

namespace rook {
namespace {
struct Verifier {
    const Program& p;
    std::string context;
    [[noreturn]] void fail(const std::string& s) const {
        throw std::runtime_error("invalid bytecode" + context + ": " + s);
    }
    void check(bool ok, const char* s) const {
        if (!ok) fail(s);
    }
    template <class T> void index(int64_t i, const T& table) const {
        check(i >= 0 && uint64_t(i) < table.size(), "index out of range");
    }
    void loc(Loc l) const {
        index(l.file, p.files);
        check(l.line > 0 && l.column > 0, "bad source location");
    }
    void type(const std::string& t) const {
        std::string_view name = t;
        while (name.size() >= 3 && name.front() == '[' && name.back() == ']') {
            name.remove_prefix(1);
            name.remove_suffix(1);
        }
        check(name == "Int" || name == "Bool" || name == "String" || name == "Float" ||
                  (name == "Float32" && p.inputVersion >= 4) ||
                  (name == "Bytes" && p.inputVersion >= 6) ||
                  (p.inputVersion >= 7 && plugin::handle(name)) || p.classId(std::string(name)) >= 0,
              "invalid type");
    }
    void header(const Function& f, bool external) const {
        loc(f.loc);
        check(f.regs.size() <= 65536 && f.params >= 0 && size_t(f.params) <= f.regs.size(),
              "bad frame size");
        check(f.code.size() <= 1000000 && f.code.empty() == external, "bad function body");
        if (f.result != "Void") type(f.result);
        for (auto& slot : f.regs)
            type(slot.type);
        if (external) check(size_t(f.params) == f.regs.size(), "bad external");
    }
    static bool sameSignature(const Function& a, const Function& b) {
        if (a.result != b.result || a.params != b.params) return false;
        for (int j = 1; j < a.params; ++j)
            if (a.regs[j].type != b.regs[j].type) return false;
        return true;
    }
    void classes() const {
        std::set<std::string> seen;
        for (auto& cls : p.classes) {
            auto& name = cls.name;
            check(!name.empty() && name != "Void" && name != "Int" && name != "Float" &&
                      name != "Float32" && name != "Bytes" && name != "String" &&
                      name != "Bool" && name != "*" &&
                      !arrayType(name) && !plugin::handle(name) && seen.insert(name).second,
                  "invalid class name");
            if (cls.abstract)
                check(cls.fields.empty() && cls.base == -1 && cls.contracts.empty(),
                      "invalid interface layout");
            int base = cls.base;
            for (size_t depth = 0; base != -1; ++depth) {
                index(base, p.classes);
                check(!p.classes[base].abstract, "cannot inherit interface layout");
                check(depth < p.classes.size(), "inheritance cycle");
                base = p.classes[base].base;
            }
            for (auto& slot : cls.fields)
                type(slot.type);
            for (int m : cls.methods) {
                index(m, p.functions);
                auto& fn = p.functions[m];
                check(fn.code.empty() == cls.abstract, "invalid abstract method");
                check(fn.params > 0 && p.assignable(name, fn.regs[0].type),
                      "invalid method receiver");
            }
        }
        for (auto& cls : p.classes) {
            std::set<int> contracts;
            for (auto& impl : cls.contracts) {
                index(impl.id, p.classes);
                const auto& contract = p.classes[impl.id];
                check(contract.abstract && contracts.insert(impl.id).second &&
                          impl.slots.size() == contract.methods.size(),
                      "invalid interface table");
                for (size_t j = 0; j < impl.slots.size(); ++j) {
                    index(impl.slots[j], cls.methods);
                    auto& signature = p.functions[contract.methods[j]];
                    auto& target = p.functions[cls.methods[impl.slots[j]]];
                    check(sameSignature(signature, target), "incompatible interface method");
                }
            }
            if (cls.base >= 0) {
                const auto& inherited = p.classes[cls.base].contracts;
                check(cls.contracts.size() >= inherited.size() &&
                          std::equal(inherited.begin(), inherited.end(), cls.contracts.begin()),
                      "incompatible inherited contracts");
            }
        }
        for (auto& cls : p.classes)
            if (cls.base >= 0) {
                auto& base = p.classes[cls.base];
                check(cls.fields.size() >= base.fields.size() &&
                          cls.methods.size() >= base.methods.size(),
                      "incomplete subclass");
                for (size_t i = 0; i < base.fields.size(); ++i)
                    check(cls.fields[i].type == base.fields[i].type,
                          "incompatible inherited field");
                for (size_t i = 0; i < base.methods.size(); ++i) {
                    auto& a = p.functions[base.methods[i]];
                    auto& b = p.functions[cls.methods[i]];
                    check(a.params == b.params && a.result == b.result, "incompatible method");
                    for (int j = 1; j < a.params; ++j)
                        check(a.regs[j].type == b.regs[j].type, "incompatible method parameter");
                }
            }
    }
    struct Access {
        int dst = -1;
        std::vector<int> src;
    };
    Access instruction(const Function& f, const Ins& i) const {
        loc(i.loc);
        Access use;
        auto read = [&](int r, const std::string& want = "*") -> const std::string& {
            index(r, f.regs);
            auto& t = f.regs[r].type;
            if (want != "*" && !p.assignable(t, want)) fail("expected " + want + ", got " + t);
            use.src.push_back(r);
            return t;
        };
        auto write = [&](const std::string& t) {
            if (t == "Void") {
                check(i.a == -1, "unexpected destination");
                return;
            }
            index(i.a, f.regs);
            check(f.regs[i.a].type == t, "wrong destination type");
            use.dst = i.a;
        };
        auto pair = [&](const std::string& t, const std::string& result) {
            read(i.b, t);
            read(i.c, t);
            write(result);
        };
        auto array = [&](int r) {
            const auto& t = read(r);
            check(arrayType(t), "expected array");
            return element(t);
        };
        auto field = [&](int r) {
            int id = p.classId(read(r));
            index(id, p.classes);
            auto& fields = p.classes[id].fields;
            index(i.imm, fields);
            return fields[i.imm].type;
        };
        auto call = [&](const Function& fn) {
            check(size_t(fn.params) == i.args.size(), "wrong arity");
            for (int j = 0; j < fn.params; ++j)
                read(i.args[j], fn.regs[j].type);
            write(fn.result);
        };
        check(i.args.size() <= 65536, "too many arguments");
        if (!i.args.empty()) {
            check(i.op == Op::New || i.op == Op::Extend || i.op == Op::Array || i.op == Op::Call ||
                      i.op == Op::Virtual || i.op == Op::Dispatch || i.op == Op::Builtin ||
                      i.op == Op::External,
                  "unexpected argument list");
        }
        switch (i.op) {
        case Op::Int:
            write("Int");
            break;
        case Op::Bool:
            check(i.imm == 0 || i.imm == 1, "bad boolean");
            write("Bool");
            break;
        case Op::Float:
            write("Float");
            break;
        case Op::Float32:
            check(uint64_t(i.imm) <= UINT32_MAX, "bad Float32 literal");
            write("Float32");
            break;
        case Op::String:
            index(i.imm, p.strings);
            write("String");
            break;
        case Op::Move:
            index(i.a, f.regs);
            read(i.b, f.regs[i.a].type);
            use.dst = i.a;
            break;
        case Op::Widen:
            read(i.b, "Int");
            write("Float");
            break;
        case Op::WidenF32:
            read(i.b, "Float32");
            write("Float");
            break;
        case Op::NegF32:
            read(i.b, "Float32");
            write("Float32");
            break;
        case Op::Not:
            read(i.b, "Bool");
            write("Bool");
            break;
        case Op::NegI:
            read(i.b, "Int");
            write("Int");
            break;
        case Op::NegF:
            read(i.b, "Float");
            write("Float");
            break;
        case Op::AddI:
        case Op::SubI:
        case Op::MulI:
        case Op::DivI:
        case Op::ModI:
        case Op::AndI:
        case Op::OrI:
        case Op::XorI:
        case Op::ShlI:
        case Op::ShrI:
            pair("Int", "Int");
            break;
        case Op::AddF:
        case Op::SubF:
        case Op::MulF:
        case Op::DivF:
            pair("Float", "Float");
            break;
        case Op::AddF32:
        case Op::SubF32:
        case Op::MulF32:
        case Op::DivF32:
            pair("Float32", "Float32");
            break;
        case Op::Concat:
            pair("String", "String");
            break;
        case Op::Equal:
            read(i.b);
            read(i.c);
            write("Bool");
            break;
        case Op::LessI:
        case Op::LeI:
            pair("Int", "Bool");
            break;
        case Op::LessF:
        case Op::LeF:
            pair("Float", "Bool");
            break;
        case Op::LessF32:
        case Op::LeF32:
            pair("Float32", "Bool");
            break;
        case Op::Unless:
            read(i.a, "Bool");
            [[fallthrough]];
        case Op::Jump:
            index(i.imm, f.code);
            break;
        case Op::Dispatch:
            index(i.imm, p.functions);
            check(p.functions[i.imm].code.empty(), "expected interface signature");
            call(p.functions[i.imm]);
            break;
        case Op::Call:
            index(i.imm, p.functions);
            check(!p.functions[i.imm].code.empty(), "direct call of abstract method");
            call(p.functions[i.imm]);
            break;
        case Op::External:
            index(i.imm, p.externals);
            call(p.externals[i.imm]);
            break;
        case Op::Virtual: {
            check(!i.args.empty(), "missing receiver");
            int id = p.classId(read(i.args[0]));
            index(id, p.classes);
            check(!p.classes[id].abstract, "virtual call requires concrete receiver");
            auto& methods = p.classes[id].methods;
            index(i.imm, methods);
            call(p.functions[methods[i.imm]]);
            break;
        }
        case Op::Builtin: {
            index(i.imm, builtins());
            check(p.inputVersion >= 5 || i.imm < CV_StdArgs, "application builtin requires RBC 5");
            check(p.inputVersion >= 7 || i.imm < CV_StdProcessStart,
                  "asynchronous process builtins require RBC 7");
            check(p.inputVersion >= 8 || i.imm <= CV_StdTaskIdle, "builtin requires RBC 8");
            check(p.inputVersion >= 9 || i.imm < CV_StdHash, "builtin requires RBC 9");
            auto& b = builtins()[i.imm];
            check(b.params.size() == i.args.size(), "wrong builtin arity");
            for (size_t j = 0; j < i.args.size(); ++j)
                read(i.args[j], b.params[j]);
            if (i.imm == CV_StdThreadStart) {
                // The runtime calls the first method and returns the first field.
                const int id = p.classId(f.regs[i.args[0]].type);
                check(id >= 0 && !p.classes[id].abstract && !p.classes[id].fields.empty() &&
                          !p.classes[id].methods.empty(),
                      "invalid worker class");
                auto& entry = p.functions[p.classes[id].methods[0]];
                check(entry.params == 1 && entry.result == "Void", "invalid worker method");
            }
            write(b.result);
            break;
        }
        case Op::Return:
            if (f.result == "Void")
                check(i.a == -1, "unexpected return value");
            else
                read(i.a, f.result);
            break;
        case Op::New:
        case Op::Extend: {
            index(i.imm, p.classes);
            auto& cls = p.classes[i.imm];
            check(!cls.abstract, "cannot instantiate interface");
            size_t inherited = 0;
            if (i.op == Op::Extend) {
                check(cls.base >= 0, "extend requires a base class");
                auto& parent = p.classes[cls.base];
                check(read(i.b) == parent.name, "expected exact constructor base");
                inherited = parent.fields.size();
            }
            check(i.args.size() + inherited == cls.fields.size(), "missing field");
            for (size_t j = 0; j < i.args.size(); ++j)
                read(i.args[j], cls.fields[inherited + j].type);
            write(cls.name);
            break;
        }
        case Op::Get:
            write(field(i.b));
            break;
        case Op::Set:
            read(i.b, field(i.a));
            break;
        case Op::Array: {
            index(i.a, f.regs);
            auto& t = f.regs[i.a].type;
            check(arrayType(t), "expected array result");
            for (int a : i.args)
                read(a, element(t));
            write(t);
            break;
        }
        case Op::Load:
            write(array(i.b));
            read(i.c, "Int");
            break;
        case Op::Store:
            read(i.c, array(i.a));
            read(i.b, "Int");
            break;
        case Op::Length: {
            auto& t = read(i.b);
            check(t == "String" || t == "Bytes" || arrayType(t), "invalid length");
            write("Int");
            break;
        }
        case Op::Push:
            read(i.b, array(i.a));
            break;
        case Op::Pop:
            write(array(i.b));
            break;
        case Op::Remove:
            array(i.a);
            read(i.b, "Int");
            break;
        case Op::Clear:
            array(i.a);
            break;
        default:
            fail("unknown opcode");
        }
        return use;
    }
    void body(const Function& f) {
        std::vector<Access> access;
        access.reserve(f.code.size());
        for (auto& ins : f.code)
            access.push_back(instruction(f, ins));
        // A register is definitely initialized only when all incoming edges define it.
        // Store sets only at entry and jump targets, not for each instruction.
        using Bits = std::vector<uint64_t>;
        std::vector<bool> target(f.code.size());
        target[0] = true;
        for (auto& ins : f.code)
            if (ins.op == Op::Jump || ins.op == Op::Unless) target[ins.imm] = true;
        size_t words = (f.regs.size() + 63) / 64;
        if (size_t(std::count(target.begin(), target.end(), true)) * words > 8000000)
            fail("function too complex");
        std::vector<std::optional<Bits>> incoming(f.code.size());
        std::deque<size_t> work{0};
        auto mark = [](Bits& bits, int r) { bits[r / 64] |= uint64_t(1) << (r % 64); };
        incoming[0] = Bits(words);
        for (int j = 0; j < f.params; ++j)
            mark(*incoming[0], j);
        while (!work.empty()) {
            size_t pc = work.front();
            work.pop_front();
            Bits bits = *incoming[pc];
            auto merge = [&](size_t next) {
                auto& in = incoming[next];
                bool changed = !in;
                if (!in)
                    in = bits;
                else
                    for (size_t k = 0; k < words; ++k) {
                        if ((*in)[k] & ~bits[k]) changed = true;
                        (*in)[k] &= bits[k];
                    }
                if (changed) work.push_back(next);
            };
            for (;;) {
                auto& use = access[pc];
                auto& ins = f.code[pc];
                for (int r : use.src)
                    if (!(bits[r / 64] & (uint64_t(1) << (r % 64)))) fail("uninitialized register");
                if (use.dst >= 0) mark(bits, use.dst);
                if (ins.op == Op::Return) break;
                if (ins.op == Op::Jump || ins.op == Op::Unless) merge(ins.imm);
                if (ins.op == Op::Jump) break;
                if (++pc == f.code.size()) fail("function falls off end");
                if (target[pc]) {
                    merge(pc);
                    break;
                }
            }
        }
    }
    void run() {
        check(p.classes.size() <= 4096 && p.functions.size() <= 65536 &&
                  p.externals.size() <= 65536,
              "too many declarations");
        index(p.entry, p.functions);
        auto& main = p.functions[p.entry];
        check(main.params == 0 && (main.result == "Void" || main.result == "Int"),
              "invalid entry point");
        std::set<int> abstract;
        for (auto& cls : p.classes)
            if (cls.abstract) abstract.insert(cls.methods.begin(), cls.methods.end());
        for (size_t j = 0; j < p.functions.size(); ++j)
            header(p.functions[j], abstract.contains(int(j)));
        std::set<std::string> plugins;
        for (auto& f : p.externals) {
            header(f, true);
            if (f.name.starts_with(plugin::prefix)) {
                check(p.inputVersion >= 7 && plugins.insert(f.name).second, "duplicate or legacy plugin binding");
                try {
                    plugin::signature(f);
                } catch (const std::runtime_error& e) { fail(e.what()); }
            }
        }
        classes();
        for (auto& f : p.functions) {
            context = " in " + displayName(f.name);
            if (!f.code.empty()) body(f);
        }
    }
};
} // namespace
void verify(const Program& p) {
    Verifier{p, {}}.run();
}
} // namespace rook
