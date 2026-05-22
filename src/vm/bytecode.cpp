#include "rook/castle.h"
#include "rook/program.hpp"
#include <bit>
#include <iomanip>
#include <istream>
#include <ostream>
#include <type_traits>

namespace rook {
namespace {
// The wire format is little-endian, independent of host padding and pointer size.
constexpr char magic[] = {'R', 'B', 'C', '\0', bytecodeVersion, 0, 0, 0};
struct Writer {
    std::ostream& s;
    template <typename T> void number(T value) {
        using U = std::make_unsigned_t<T>;
        for (size_t i = 0; i < sizeof(T); ++i)
            s.put(char(U(value) >> (8 * i)));
    }
    void count(size_t len) {
        if (len > UINT32_MAX) throw std::runtime_error("bytecode table too large");
        number(uint32_t(len));
    }
    void string(const std::string& str) {
        count(str.size());
        s.write(str.data(), str.size());
    }
    void location(Loc loc) {
        number(int32_t(loc.file));
        number(int32_t(loc.line));
        number(int32_t(loc.column));
    }
    void slots(const std::vector<Slot>& list) {
        count(list.size());
        for (auto& slot : list) {
            string(slot.type);
            string(slot.name);
        }
    }
    void indices(const std::vector<int>& v) {
        count(v.size());
        for (int i : v)
            number(int32_t(i));
    }
    void functions(const std::deque<Function>& fs) {
        count(fs.size());
        for (auto& f : fs) {
            string(f.name);
            string(f.result);
            number(int32_t(f.params));
            location(f.loc);
            slots(f.regs);
            count(f.code.size());
            for (auto& ins : f.code) {
                number(uint8_t(ins.op));
                location(ins.loc);
                number(int32_t(ins.a));
                number(int32_t(ins.b));
                number(int32_t(ins.c));
                number(ins.imm);
                indices(ins.args);
            }
        }
    }
};
struct Reader {
    std::istream& s;
    int version = 0;
    size_t remaining = 128 * 1024 * 1024;
    [[noreturn]] void bad() { throw std::runtime_error("invalid or truncated Castle bytecode"); }
    template <typename T = int32_t> T number() {
        using U = std::make_unsigned_t<T>;
        U value = 0;
        for (size_t i = 0; i < sizeof(T); ++i) {
            int b = s.get();
            if (b < 0) bad();
            value |= U(b) << (i * 8);
        }
        return std::bit_cast<T>(value);
    }
    size_t count(size_t bytes, size_t limit) {
        auto n = number<uint32_t>();
        if (n > limit || n > remaining / bytes) bad();
        remaining -= n * bytes;
        return n;
    }
    std::string string() {
        std::string str(count(1, 16 * 1024 * 1024), 0);
        if (!s.read(str.data(), str.size()) || str.find('\0') != std::string::npos) bad();
        return str;
    }
    Loc location() { return {number(), number(), number()}; }
    void slots(std::vector<Slot>& list) {
        list.resize(count(sizeof(Slot), 65536));
        for (auto& slot : list) {
            slot.type = string();
            slot.name = string();
        }
    }
    void indices(std::vector<int>& v) {
        v.resize(count(sizeof(int), 65536));
        for (auto& i : v)
            i = number();
    }
    void functions(std::deque<Function>& fs) {
        fs.resize(count(sizeof(Function), 65536));
        for (auto& f : fs) {
            f.name = string();
            f.result = string();
            f.params = number();
            f.loc = location();
            slots(f.regs);
            f.code.resize(count(sizeof(Ins), 1000000));
            for (auto& ins : f.code) {
                ins.op = Op(number<uint8_t>());
                if ((version < 8 && ins.op >= Op::AndI) ||
                    (version < 4 && ins.op >= Op::Float32) ||
                    (version < 3 && ins.op >= Op::Extend) ||
                    (version < 2 && ins.op >= Op::Dispatch))
                    bad();
                ins.loc = location();
                ins.a = number();
                ins.b = number();
                ins.c = number();
                ins.imm = number<int64_t>();
                if (ins.op == Op::Builtin &&
                    ((version < 4 && ins.imm >= CV_ToFloat32) ||
                     (version < 5 && ins.imm >= CV_StdArgs) ||
                     (version < 6 && ins.imm >= CV_StdBytesFromArray)))
                    bad();
                indices(ins.args);
            }
        }
    }
};
} // namespace
void save(const Program& p, std::ostream& out) {
    verify(p);
    Writer w{out};
    out.write(magic, sizeof magic);
    w.number(int32_t(p.entry));
    w.count(p.files.size());
    for (auto& file : p.files)
        w.string(file);
    w.count(p.strings.size());
    for (auto& str : p.strings)
        w.string(str);
    w.count(p.classes.size());
    for (auto& cl : p.classes) {
        w.string(cl.name);
        w.number(int32_t(cl.base));
        w.slots(cl.fields);
        w.indices(cl.methods);
        w.number(uint8_t(cl.abstract));
        w.count(cl.contracts.size());
        for (auto& contract : cl.contracts) {
            w.number(int32_t(contract.id));
            w.indices(contract.slots);
        }
    }
    w.functions(p.functions);
    w.functions(p.externals);
    if (!out) throw std::runtime_error("writing bytecode failed");
}
Program load(std::istream& in) {
    Reader r{in};
    for (size_t i = 0; i < sizeof magic; ++i) {
        int b = in.get();
        if (i == 4 && b >= 1 && b <= bytecodeVersion) {
            r.version = b;
            continue;
        }
        if (i == 4 || b != magic[i])
            throw std::runtime_error("bad Castle bytecode header or version");
    }
    Program p;
    p.inputVersion = r.version;
    p.entry = r.number();
    p.files.resize(r.count(sizeof(std::string), 1024));
    for (auto& file : p.files)
        file = r.string();
    p.strings.resize(r.count(sizeof(std::string), 1000000));
    for (auto& str : p.strings)
        str = r.string();
    p.classes.resize(r.count(sizeof(Class), 4096));
    for (auto& cl : p.classes) {
        cl.name = r.string();
        cl.base = r.number();
        r.slots(cl.fields);
        r.indices(cl.methods);
        if (r.version >= 2) {
            auto flag = r.number<uint8_t>();
            if (flag > 1) r.bad();
            cl.abstract = flag != 0;
            cl.contracts.resize(r.count(sizeof(Contract), 4096));
            for (auto& contract : cl.contracts) {
                contract.id = r.number();
                r.indices(contract.slots);
            }
        }
    }
    r.functions(p.functions);
    r.functions(p.externals);
    if (in.peek() != EOF) throw std::runtime_error("trailing bytes after Castle bytecode");
    verify(p);
    return p;
}
void disassemble(const Program& p, std::ostream& out) {
    out << "Castle bytecode v" << p.inputVersion << ", entry f" << p.entry << "\n";
    for (size_t i = 0; i < p.functions.size(); ++i) {
        auto& f = p.functions[i];
        out << "\nf" << i << " " << displayName(f.name) << "(";
        for (int a = 0; a < f.params; ++a)
            out << (a ? ", " : "") << displayName(f.regs[a].type);
        out << ") -> " << displayName(f.result) << " [" << f.regs.size() << " registers]\n";
        int pc = 0;
        for (auto& ins : f.code) {
            out << "  " << std::setw(4) << pc++ << "  L" << std::setw(4) << ins.loc.line << "  "
                << opname(ins.op);
            for (int r : {ins.a, ins.b, ins.c})
                if (r >= 0) out << " r" << r;
            switch (ins.op) {
            case Op::String:
                out << " " << std::quoted(p.strings[ins.imm]);
                break;
            case Op::Float:
                out << " " << std::bit_cast<double>(ins.imm);
                break;
            case Op::Float32:
                out << " " << std::bit_cast<float>(uint32_t(ins.imm));
                break;
            case Op::Builtin:
                out << " " << builtins()[ins.imm].name;
                break;
            case Op::Call:
                out << " " << displayName(p.functions[ins.imm].name);
                break;
            case Op::External:
                out << " " << displayName(p.externals[ins.imm].name);
                break;
            case Op::New:
            case Op::Extend:
                out << " " << displayName(p.classes[ins.imm].name);
                break;
            case Op::Int:
            case Op::Bool:
            case Op::Dispatch:
            case Op::Virtual:
            case Op::Get:
            case Op::Set:
            case Op::Jump:
            case Op::Unless:
                out << " " << ins.imm;
                break;
            default:
                break;
            }
            for (int r : ins.args)
                out << " r" << r;
            out << "\n";
        }
    }
}
} // namespace rook
