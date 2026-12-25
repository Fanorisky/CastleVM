#if defined(__x86_64__) || defined(_M_X64)
#include "machine.hpp"
#include <cpuid.h>
#include <cstring>
#include <map>

namespace rook::jit {
namespace {
enum Reg { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15 };
constexpr int none = -1;
constexpr int context = r15, record = r14;
constexpr int xmm(int i) {
    return firstFloat + i;
}
constexpr int scratch = r11, second = r10, scratchFloat = xmm(15), secondFloat = xmm(14);
constexpr int argument[]{rdi, rsi, rdx, rcx, r8, r9};
#ifdef _WIN32
constexpr int foreign[]{rcx, rdx, r8, r9};
constexpr int shadow = 32;
#else
constexpr int foreign[]{rdi, rsi, rdx, rcx, r8, r9};
constexpr int shadow = 0;
#endif
constexpr Mask preserved = bit(rbx) | bit(rbp) | bit(r12) | bit(r13);
constexpr Mask everything = [] {
    Mask m = 0;
    for (int r = 0; r < 16; ++r)
        m |= bit(r) | bit(xmm(r));
    return m;
}();
constexpr Mask volatiles = everything & ~preserved & ~bit(rsp) & ~bit(r14) & ~bit(r15);
constexpr auto top = offsetof(CvHot, top);

bool small(int64_t v) {
    return v == int32_t(v);
}
struct Features {
    bool sse41 = false, bmi2 = false;
    Features() {
        unsigned a, b, c, d;
        if (__get_cpuid(1, &a, &b, &c, &d)) sse41 = c & bit_SSE4_1;
        if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) bmi2 = b & bit_BMI2;
    }
};
const Features features;

// A memory operand.
struct Address {
    int base = none; // None addresses relative to the code.
    int index = none;
    int scale = 0;
    int64_t disp = 0;
};
struct Assembler {
    std::vector<uint8_t>& out;
    const uint8_t* origin = nullptr;

    void byte(int v) { out.push_back(uint8_t(v)); }
    void word(int64_t v) {
        for (int i = 0; i < 4; ++i)
            byte(int(v >> (8 * i)));
    }
    void quad(int64_t v) {
        word(v);
        word(v >> 32);
    }
    // Prefix, REX, escape bytes and opcode, followed by the operands.
    void op(int prefix, bool wide, int code, int reg, int rm, int force = 0) {
        reg &= 31, rm &= 31;
        if (prefix) byte(prefix);
        const int rex = (wide ? 8 : 0) | (reg > 7 ? 4 : 0) | (rm > 7 ? 1 : 0);
        if (rex || force) byte(0x40 | rex);
        escape(code);
        byte(0xc0 | (reg & 7) << 3 | (rm & 7));
    }
    void escape(int code) {
        if (code > 0xffff) byte(code >> 16);
        if (code > 0xff) byte(code >> 8);
        byte(code);
    }
    void op(int prefix, bool wide, int code, int reg, const Address& m, int force = 0,
            int trailing = 0) {
        reg &= 31;
        if (prefix) byte(prefix);
        const int base = m.base, index = m.index;
        const int rex = (wide ? 8 : 0) | (reg > 7 ? 4 : 0) | (index != none && index > 7 ? 2 : 0) |
                        (base != none && base > 7 ? 1 : 0);
        if (rex || force) byte(0x40 | rex);
        escape(code);
        const int r = (reg & 7) << 3;
        if (base == none) {
            byte(r | 5);
            word(m.disp - int64_t(uintptr_t(origin)) - int64_t(out.size()) - 4 - trailing);
            return;
        }
        const bool sib = index != none || (base & 7) == rsp;
        const int mode = !m.disp && (base & 7) != rbp ? 0 : m.disp == int8_t(m.disp) ? 1 : 2;
        byte(mode << 6 | r | (sib ? 4 : base & 7));
        if (sib) byte(m.scale << 6 | (index == none ? 4 : index & 7) << 3 | (base & 7));
        if (mode == 1) byte(int(m.disp));
        if (mode == 2) word(m.disp);
    }

    void mov(int to, int from) {
        if (to != from) op(0, true, 0x8b, to, from);
    }
    void mov(int to, const Address& m) { op(0, true, 0x8b, to, m); }
    void mov(const Address& m, int from) { op(0, true, 0x89, from, m); }
    void set(int to, int64_t v) {
        if (!v) {
            op(0, false, 0x33, to, to);
        } else if (v == int64_t(uint32_t(v))) {
            if (to > 7) byte(0x41);
            byte(0xb8 | (to & 7));
            word(v);
        } else if (small(v)) {
            op(0, true, 0xc7, 0, to);
            word(v);
        } else {
            byte(0x48 | (to > 7));
            byte(0xb8 | (to & 7));
            quad(v);
        }
    }
    void setKeepingFlags(int to, int64_t v) {
        if (v)
            set(to, v);
        else {
            if (to > 7) byte(0x41);
            byte(0xb8 | (to & 7));
            word(0);
        }
    }
    // The arithmetic group: 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp.
    void group(int kind, int to, int64_t v) {
        if (v == int8_t(v)) {
            op(0, true, 0x83, kind, to);
            byte(int(v));
        } else {
            op(0, true, 0x81, kind, to);
            word(v);
        }
    }
    void group(int kind, int to, int from) { op(0, true, kind << 3 | 3, to, from); }
    void group(int kind, int to, const Address& m) { op(0, true, kind << 3 | 3, to, m); }
    void lea(int to, const Address& m) { op(0, true, 0x8d, to, m); }
    // Moves of floats.
    void movf(int to, int from) {
        if (to != from) op(0, false, 0x0f28, to, from);
    }
    void movf(Type t, int to, const Address& m) {
        op(t == Type::S ? 0xf3 : 0xf2, false, 0x0f10, to, m);
    }
    void movf(Type t, const Address& m, int from) {
        op(t == Type::S ? 0xf3 : 0xf2, false, 0x0f11, from, m);
    }
    void floatOp(Type t, int code, int to, int from) {
        op(t == Type::S ? 0xf3 : 0xf2, false, code, to, from);
    }
    void floatOp(Type t, int code, int to, const Address& m) {
        op(t == Type::S ? 0xf3 : 0xf2, false, code, to, m);
    }

    // Jumps to labels. A label is an index into a table of positions.
    std::vector<int64_t> labels{};
    std::vector<std::pair<size_t, int>> fixups{};
    int label() {
        labels.push_back(-1);
        return int(labels.size()) - 1;
    }
    void bind(int l) { labels[size_t(l)] = int64_t(out.size()); }
    void jump(int l) {
        byte(0xe9);
        fixups.push_back({out.size(), l});
        word(0);
    }
    void jump(int cc, int l) {
        byte(0x0f);
        byte(0x80 | cc);
        fixups.push_back({out.size(), l});
        word(0);
    }
    // For targets a few bytes ahead.
    size_t shortJump(int code) {
        byte(code);
        byte(0);
        return out.size();
    }
    void land(size_t from) { out[from - 1] = uint8_t(out.size() - from); }
    void patch() {
        for (auto [at, l] : fixups) {
            const auto delta = int32_t(labels[size_t(l)] - int64_t(at) - 4);
            std::memcpy(&out[at], &delta, 4);
        }
    }
    void call(const void* target) {
        const auto delta =
            int64_t(uintptr_t(target)) - int64_t(uintptr_t(origin)) - int64_t(out.size()) - 5;
        if (origin && small(delta)) {
            byte(0xe8);
            word(delta);
            return;
        }
        set(rax, int64_t(uintptr_t(target)));
        op(0, false, 0xff, 2, rax);
    }
};
// Condition codes: 2 b, 3 ae, 4 e, 5 ne, 6 be, 7 a, 10 p, 11 np, 12 l, 13 ge, 14 le, 15 g.
int code(Cond c) {
    constexpr int table[]{4, 5, 12, 14, 15, 13, 2, 6, 7, 3};
    return table[int(c)];
}

void needs(const Graph& g, const Node& n, Needs& out) {
    auto reg = [&](int v, bool late = false, int hint = none) {
        if (v >= 0) out.uses.push_back({v, true, late, hint});
    };
    auto any = [&](int v, int hint = none) { out.uses.push_back({v, false, false, hint}); };
    int64_t k;
    switch (n.code) {
    case Code::Div:
    case Code::Mod:
        reg(n.a, false, rax);
        reg(n.b, true);
        out.clobbers = bit(rax) | bit(rdx);
        out.hint = n.code == Code::Div ? rax : rdx;
        break;
    case Code::MulHigh:
        reg(n.a);
        out.clobbers = bit(rax) | bit(rdx);
        out.hint = rdx;
        break;
    case Code::Shl:
    case Code::Sar:
    case Code::Shr:
        reg(n.a);
        reg(n.b, false, g.constant(n.b, k) || features.bmi2 ? none : int(rcx));
        break;
    case Code::Call:
    case Code::CallVirtual:
    case Code::CallInterface: {
        int ints = 0, floats = 0;
        for (int v : n.args) {
            const bool f = floating(g[v].type);
            const int index = f ? floats++ : ints++;
            any(v, f ? (index < floatArguments ? xmm(index) : none)
                     : (index < intArguments ? argument[index] : none));
        }
        out.clobbers = volatiles;
        out.hint = floating(n.type) ? xmm(0) : int(rax);
        break;
    }
    case Code::Runtime: {
        int ints = 0, floats = 0;
        for (size_t i = 0; i < n.args.size(); ++i) {
            const int v = n.args[i];
            const bool f = v >= 0 && floating(g[v].type);
            [[maybe_unused]] const int index = f ? floats++ : ints++;
#ifdef _WIN32
            const int place = int(i);
#else
            const int place = index;
#endif
            if (v < 0) continue;
            any(v, f ? xmm(place) : place < int(std::size(foreign)) ? foreign[place] : none);
        }
        out.clobbers = volatiles;
        out.hint = floating(n.type) ? xmm(0) : int(rax);
        if (collects(n)) {
            // Callers keep values in the registers, which are then in the frame.
            out.clobbers |= preserved;
            out.exact = true;
        }
        break;
    }
    case Code::Return:
        if (n.a >= 0) any(n.a, floating(g[n.a].type) ? xmm(0) : int(rax));
        break;
    case Code::New:
    case Code::StopCheck:
        out.slow = true;
        break;
    case Code::Grow:
    case Code::ToInt:
        out.slow = true;
        reg(n.a);
        reg(n.b);
        break;
    default:
        reg(n.a);
        reg(n.b);
        reg(n.c);
        break;
    }
}
const Target machine{{rdi, rsi, rax, rcx, rdx, r8, r9, rbx, rbp, r12, r13},
                     {xmm(0), xmm(1), xmm(2), xmm(3), xmm(4), xmm(5), xmm(6), xmm(7), xmm(8),
                      xmm(9), xmm(10), xmm(11), xmm(12), xmm(13)},
                     preserved,
                     needs};

struct Generator : Assembler, Layout {
    std::map<std::pair<uint64_t, uint64_t>, int> pool{}; // 16 byte constants.
    struct Slow {
        int label, back;
        int node;
        Mask live;
        Place a, b;
        int result;
    };
    std::vector<Slow> slow{};
    // The frame, from the stack pointer up: arguments, local buffers, slots, saved registers.
    int64_t arguments = 0, buffers = 0, slots = 0, saves = 0, size = 0;
    std::vector<int> pushed{};

    Generator(std::vector<uint8_t>& code, const Request& r)
        : Assembler{code, r.address}, Layout(r, machine) {}

    Address slotAddress(int64_t slot) const { return {rsp, none, 0, slots + 8 * slot}; }
    Address stackAddress(int64_t offset) const { return {rsp, none, 0, buffers + offset}; }
    Address incoming(int64_t index) const {
        return {rsp, none, 0, size + 8 * int64_t(pushed.size()) + 8 + 8 * index};
    }
    // Constants are placed after the code, so their displacement is patched.
    template <class F> void withConstant(uint64_t low, uint64_t high, F emit) {
        auto [it, fresh] = pool.emplace(std::pair(low, high), 0);
        if (fresh) it->second = label();
        emit(Address{});
        fixups.push_back({out.size() - 4, it->second});
    }

    // Moves between places.
    void load(Type t, int to, const Place& from) {
        if (floating(t)) {
            switch (from.kind) {
            case Place::Register:
                return movf(to, int(from.value));
            case Place::Slot:
                return movf(t, to, slotAddress(from.value));
            case Place::Constant:
                if (!from.value)
                    op(0, false, 0x0f57, to, to);
                else
                    withConstant(uint64_t(from.value), 0, [&](Address m) { movf(t, to, m); });
                return;
            default:
                return;
            }
        }
        switch (from.kind) {
        case Place::Register:
            return mov(to, int(from.value));
        case Place::Slot:
            return mov(to, slotAddress(from.value));
        case Place::Constant:
            return setKeepingFlags(to, from.value);
        case Place::Address:
            return lea(to, stackAddress(from.value));
        default:
            return;
        }
    }
    void store(Type t, const Address& to, const Place& from) {
        if (from.kind == Place::Register) {
            if (floating(t))
                movf(t, to, int(from.value));
            else
                mov(to, int(from.value));
        } else if (from.kind == Place::Constant && small(from.value)) {
            op(0, true, 0xc7, 0, to, 0, 4);
            word(from.value);
        } else {
            load(Type::I, scratch, from);
            mov(to, scratch);
        }
    }
    void move(const Move& m) {
        if (m.to.kind == Place::Register)
            load(m.type, int(m.to.value), m.from);
        else
            store(m.type, slotAddress(m.to.value), m.from);
    }
    void swap(const Move& m) {
        const bool a = m.from.kind == Place::Register, b = m.to.kind == Place::Register;
        if (a && b && !floating(m.type)) {
            op(0, true, 0x87, int(m.from.value), int(m.to.value));
        } else if (a && b) {
            movf(scratchFloat, int(m.to.value));
            movf(int(m.to.value), int(m.from.value));
            movf(int(m.from.value), scratchFloat);
        } else if (a || b) {
            const auto& reg = a ? m.from : m.to;
            const auto memory = slotAddress((a ? m.to : m.from).value);
            mov(scratch, memory);
            store(m.type, memory, reg);
            if (floating(m.type))
                op(0x66, true, 0x0f6e, int(reg.value), scratch);
            else
                mov(int(reg.value), scratch);
        } else {
            mov(scratch, slotAddress(m.from.value));
            mov(second, slotAddress(m.to.value));
            mov(slotAddress(m.from.value), second);
            mov(slotAddress(m.to.value), scratch);
        }
    }
    void moves(const std::vector<Move>& list) {
        if (list.empty()) return;
        parallel(list, [&](const Move& m) { move(m); }, [&](const Move& m) { swap(m); });
    }

    // Operands of the current instruction.
    const std::vector<Place>* operands = nullptr;
    int reg(const Place& p, Type t, int temporary) {
        if (p.kind == Place::Register) return int(p.value);
        load(t, temporary, p);
        return temporary;
    }
    Address address(const Node& n) {
        Address m;
        m.scale = n.scale;
        m.disp = n.imm;
        if (n.a == -1)
            m.base = context;
        else if (n.a == -2)
            m.base = record;
        else if (g[n.a].code == Code::StackAddress) {
            m.base = rsp;
            m.disp += buffers + g[n.a].imm;
        } else {
            m.base = reg((*operands)[0], Type::I, scratch);
        }
        if (n.b >= 0) {
            const auto& p = (*operands)[n.a >= 0 ? 1 : 0];
            if (p.kind == Place::Address) {
                lea(second, stackAddress(p.value));
                m.index = second;
            } else {
                m.index = reg(p, Type::I, second);
            }
        }
        return m;
    }

    void binary(int kind, bool commutes, int d, const Place& a, const Place& b) {
        if (b.kind == Place::Constant && small(b.value)) {
            load(Type::I, d, a);
            group(kind, d, b.value);
            return;
        }
        const int y = reg(b, Type::I, scratch);
        if (a.kind == Place::Register && a.value == d) {
            group(kind, d, y);
        } else if (y == d && commutes) {
            group(kind, d, reg(a, Type::I, second));
        } else if (y == d) {
            mov(scratch, y);
            load(Type::I, d, a);
            group(kind, d, scratch);
        } else {
            load(Type::I, d, a);
            group(kind, d, y);
        }
    }
    void add(int d, const Place& a, const Place& b) {
        if (a.kind == Place::Address && b.kind == Place::Register) {
            auto m = stackAddress(a.value);
            m.index = int(b.value);
            return lea(d, m);
        }
        if (b.kind == Place::Constant && small(b.value)) {
            const int x = reg(a, Type::I, d);
            if (x == d)
                group(0, d, b.value);
            else
                lea(d, {x, none, 0, b.value});
            return;
        }
        const int x = reg(a, Type::I, second), y = reg(b, Type::I, scratch);
        if (x == d)
            group(0, d, y);
        else if (y == d)
            group(0, d, x);
        else
            lea(d, {x, y, 0, 0});
    }
    void multiply(int d, const Place& a, const Place& b) {
        if (b.kind == Place::Constant) {
            const int x = reg(a, Type::I, second);
            if (b.value == 3 || b.value == 5 || b.value == 9) {
                lea(d, {x, x, b.value == 3 ? 1 : b.value == 5 ? 2 : 3, 0});
            } else if (small(b.value)) {
                op(0, true, b.value == int8_t(b.value) ? 0x6b : 0x69, d, x);
                if (b.value == int8_t(b.value))
                    byte(int(b.value));
                else
                    word(b.value);
            } else {
                set(scratch, b.value);
                op(0, true, 0x0faf, scratch, x);
                mov(d, scratch);
            }
            return;
        }
        const int x = reg(a, Type::I, second), y = reg(b, Type::I, scratch);
        if (y == d)
            op(0, true, 0x0faf, d, x);
        else {
            mov(d, x);
            op(0, true, 0x0faf, d, y);
        }
    }
    void shift(Code kind, int d, const Place& a, const Place& b) {
        const int extension = kind == Code::Shl ? 4 : kind == Code::Shr ? 5 : 7;
        if (b.kind == Place::Constant) {
            const int k = int(b.value & 63);
            if (kind == Code::Shl && k == 1 && !(a.kind == Place::Register && a.value == d)) {
                const int x = reg(a, Type::I, second);
                return lea(d, {x, x, 0, 0});
            }
            load(Type::I, d, a);
            op(0, true, 0xc1, extension, d);
            byte(k);
            return;
        }
        const int x = reg(a, Type::I, second), y = reg(b, Type::I, scratch);
        if (features.bmi2) {
            // VEX.LZ.0F38.W1 F7 /r with the count in vvvv.
            byte(0xc4);
            byte((d > 7 ? 0 : 0x80) | 0x40 | (x > 7 ? 0 : 0x20) | 2);
            byte(0x80 | (~y & 15) << 3 | (kind == Code::Shl ? 1 : kind == Code::Shr ? 3 : 2));
            byte(0xf7);
            byte(0xc0 | (d & 7) << 3 | (x & 7));
            return;
        }
        op(0x66, true, 0x0f6e, scratchFloat, rcx);
        mov(second, x);
        mov(rcx, y);
        op(0, true, 0xd3, extension, second);
        op(0x66, true, 0x0f7e, scratchFloat, rcx);
        mov(d, second);
    }
    void divide(const Node& n, int d, const Place& a, const Place& b) {
        const int y = reg(b, Type::I, scratch);
        load(Type::I, rax, a);
        const bool rest = n.code == Code::Mod;
        // Most numbers are small, and a narrow division takes a fraction of the time.
        mov(second, rax);
        group(1, second, y);
        op(0, true, 0xc1, 5, second);
        byte(32);
        const size_t wide = shortJump(0x75);
        op(0, false, 0x33, rdx, rdx);
        op(0, false, 0xf7, 6, y);
        const size_t done = shortJump(0xeb);
        land(wide);
        group(7, y, int64_t(-1));
        const size_t ordinary = shortJump(0x75);
        op(0, true, 0xf7, 3, rax);
        op(0, false, 0x33, rdx, rdx);
        const size_t negated = shortJump(0xeb);
        land(ordinary);
        byte(0x48);
        byte(0x99);
        op(0, true, 0xf7, 7, y);
        land(done);
        land(negated);
        mov(d, rest ? rdx : rax);
    }
    void floatBinary(Type t, int operation, bool commutes, int d, const Place& a, const Place& b) {
        if (b.kind == Place::Constant) {
            load(t, d, a);
            withConstant(uint64_t(b.value), 0, [&](Address m) { floatOp(t, operation, d, m); });
            return;
        }
        const int y = int(b.value);
        if (y == d && !(a.kind == Place::Register && a.value == d)) {
            if (commutes) return floatOp(t, operation, d, reg(a, t, scratchFloat));
            movf(scratchFloat, y);
            load(t, d, a);
            return floatOp(t, operation, d, scratchFloat);
        }
        load(t, d, a);
        floatOp(t, operation, d, y);
    }
    // Sets the flags, and returns the condition code. Equality of floats needs parity as well.
    int compare(const Node& n, const Place& a, const Place& b, bool& parity) {
        parity = false;
        const Type t = g[n.a].type;
        if (!floating(t)) {
            if (a.kind == Place::Constant && b.kind == Place::Register) {
                Node other;
                other.a = n.b;
                other.cond = swapped(n.cond);
                return compare(other, b, a, parity);
            }
            const int x = reg(a, Type::I, second);
            if (b.kind == Place::Constant && small(b.value)) {
                if (!b.value && n.cond <= Cond::Ge) {
                    op(0, true, 0x85, x, x);
                } else {
                    group(7, x, b.value);
                }
            } else {
                group(7, x, reg(b, Type::I, scratch));
            }
            return code(n.cond);
        }
        const int x = reg(a, t, scratchFloat), y = reg(b, t, secondFloat);
        const int prefix = t == Type::S ? 0 : 0x66;
        const bool swap = n.cond == Cond::Lt || n.cond == Cond::Le;
        op(prefix, false, 0x0f2e, swap ? y : x, swap ? x : y);
        parity = n.cond == Cond::Eq || n.cond == Cond::Ne;
        const bool negate = n.negate != (n.cond == Cond::Ne);
        if (parity) return negate ? 5 : 4;
        const bool strict = n.cond == Cond::Lt || n.cond == Cond::Gt;
        return strict ? (negate ? 6 : 7) : (negate ? 2 : 3);
    }
    void branch(const Node& n, const Place& a, const Place& b, int yes, int no, int following) {
        bool parity;
        const int cc = compare(n, a, b, parity);
        if (parity) {
            // Unordered counts as different.
            const bool equal = cc == 4;
            jump(10, equal ? no : yes);
            if (following == yes && equal) return jump(5, no);
            jump(cc, yes);
            if (following != no) jump(no);
            return;
        }
        if (following == yes) return jump(cc ^ 1, no);
        jump(cc, yes);
        if (following != no) jump(no);
    }

    // Publish where the code is, for a trace or a collection.
    void sites(const Node& n) {
        auto put = [&](int level, uint32_t site) {
            op(0, false, 0xc7, 0, Address{record, none, 0, 16 * level}, 0, 4);
            word(int32_t(site));
        };
        put(depth(n), n.site);
        for (int f = n.frame; f; f = g.frames[size_t(f)].parent)
            put(g.frames[size_t(f)].depth - 1, g.frames[size_t(f)].site);
    }
    void publish(const Node& n) {
        sites(n);
        int from = record;
        if (depth(n)) {
            lea(scratch, {record, none, 0, 16 * depth(n)});
            from = scratch;
        }
        mov(Address{context, none, 0, top}, from);
    }
    void result(const Node& n, int d) {
        if (n.type == Type::None || d == none) return;
        if (floating(n.type))
            movf(d, xmm(0));
        else
            mov(d, rax);
    }
    void rookCall(const Node& n, int d) {
        std::vector<Move> list;
        int ints = 0, floats = 0, stacked = 0;
        for (size_t i = 0; i < n.args.size(); ++i) {
            const Type t = g[n.args[i]].type;
            const bool f = floating(t);
            const int index = f ? floats++ : ints++;
            if (index < (f ? floatArguments : intArguments))
                list.push_back(
                    {(*operands)[i], {Place::Register, f ? xmm(index) : argument[index]}, t});
            else
                store(t, {rsp, none, 0, 8 * stacked++}, (*operands)[i]);
        }
        moves(list);
        sites(n);
        const int64_t advance = 16 * (depth(n) + 1);
        group(0, record, advance);
        if (n.code == Code::Call) {
            const auto* known = request.entry(request.engine, n.imm);
            if (known) {
                call(known);
            } else {
                op(0, false, 0xff, 2,
                   Address{none, none, 0, int64_t(uintptr_t(request.shared.table)) + 8 * n.imm});
            }
        } else {
            const auto* tables =
                n.code == Code::CallVirtual ? request.shared.classes : request.shared.interfaces;
            op(0, false, 0x8b, rax, Address{argument[0], none, 0, offsetof(CvHeader, cls)});
            lea(scratch, {none, none, 0, int64_t(uintptr_t(tables))});
            mov(rax, Address{scratch, rax, 3, 0});
            op(0, false, 0xff, 2, Address{rax, none, 0, 8 * n.imm});
        }
        group(5, record, advance);
        result(n, d);
    }
    // Drop values out of use, which the collector would take for references.
    void sweep(const Allocation::Step& step) {
        mov(foreign[1], rsp);
        for (int s : step.idle)
            store(Type::I, slotAddress(s), {Place::Constant, 0});
        for (int64_t at = saves; at < size; at += 8)
            store(Type::I, {rsp, none, 0, at}, {Place::Constant, 0});
    }
    void runtimeCall(const Node& n, int d) {
        std::vector<Move> list;
        int ints = 0, floats = 0;
        size_t use = 0;
        int contextAt = none;
        for (size_t i = 0; i < n.args.size(); ++i) {
            const bool f = n.args[i] >= 0 && floating(g[n.args[i]].type);
            int index = f ? floats++ : ints++;
#ifdef _WIN32
            index = int(i);
#endif
            if (n.args[i] < 0) {
                contextAt = foreign[index];
                continue;
            }
            const auto& p = (*operands)[use++];
            const Type t = g[n.args[i]].type;
            if (!f && index >= int(std::size(foreign)))
                store(t, {rsp, none, 0, shadow + 8 * (index - int(std::size(foreign)))}, p);
            else
                list.push_back({p, {Place::Register, f ? xmm(index) : foreign[index]}, t});
        }
        moves(list);
        if (contextAt != none) mov(contextAt, context);
        if (n.imm) publish(n);
        call(n.target);
        result(n, d);
    }

    void instruction(const Allocation::Step& step, int following) {
        const auto& n = g[step.node];
        operands = &alloc.operands[step.node];
        const auto& at = *operands;
        const auto& place = alloc.places[step.node];
        const int d = place.kind == Place::Register ? int(place.value) : none;
        const Place a = at.size() > 0 ? at[0] : Place{}, b = at.size() > 1 ? at[1] : Place{};
        switch (n.code) {
        case Code::Add:
            return add(d, a, b);
        case Code::Sub:
            return binary(5, false, d, a, b);
        case Code::And:
            if (b.kind == Place::Constant && b.value == 0xffffffff)
                return op(0, false, 0x8b, d, reg(a, Type::I, scratch));
            return binary(4, true, d, a, b);
        case Code::Or:
            return binary(1, true, d, a, b);
        case Code::Xor:
            return binary(6, true, d, a, b);
        case Code::Mul:
            return multiply(d, a, b);
        case Code::MulHigh: {
            const int x = reg(a, Type::I, scratch);
            const int other = x == rax ? rdx : rax;
            set(other, g[n.b].imm);
            op(0, true, 0xf7, 5, x == rax ? rdx : x);
            return mov(d, rdx);
        }
        case Code::Div:
        case Code::Mod:
            return divide(n, d, a, b);
        case Code::Shl:
        case Code::Sar:
        case Code::Shr:
            return shift(n.code, d, a, b);
        case Code::Neg:
            load(Type::I, d, a);
            return op(0, true, 0xf7, 3, d);
        case Code::FAdd:
            return floatBinary(n.type, 0x0f58, true, d, a, b);
        case Code::FSub:
            return floatBinary(n.type, 0x0f5c, false, d, a, b);
        case Code::FMul:
            return floatBinary(n.type, 0x0f59, true, d, a, b);
        case Code::FDiv:
            return floatBinary(n.type, 0x0f5e, false, d, a, b);
        case Code::FMin:
            return floatBinary(n.type, 0x0f5d, false, d, a, b);
        case Code::FMax:
            return floatBinary(n.type, 0x0f5f, false, d, a, b);
        case Code::FNeg:
        case Code::FAbs: {
            load(n.type, d, a);
            const bool negate = n.code == Code::FNeg;
            const uint64_t sign = n.type == Type::S ? 0x80000000u : uint64_t(1) << 63;
            const uint64_t mask = negate ? sign : n.type == Type::S ? 0x7fffffffu : ~sign;
            return withConstant(mask, 0,
                                [&](Address m) { op(0, false, negate ? 0x0f57 : 0x0f54, d, m); });
        }
        case Code::FSqrt: {
            const int x = reg(a, n.type, scratchFloat);
            if (x != d) op(0, false, 0x0f57, d, d);
            return floatOp(n.type, 0x0f51, d, x);
        }
        case Code::FFloor:
        case Code::FCeil:
        case Code::FTrunc: {
            const int x = reg(a, n.type, scratchFloat);
            op(0x66, false, 0x0f3a0b, d, x);
            return byte(n.code == Code::FFloor ? 9 : n.code == Code::FCeil ? 10 : 11);
        }
        case Code::IntToFloat: {
            const int x = reg(a, Type::I, scratch);
            op(0, false, 0x0f57, d, d);
            return op(0xf2, true, 0x0f2a, d, x);
        }
        case Code::Widen:
            return op(0xf3, false, 0x0f5a, d, reg(a, Type::S, scratchFloat));
        case Code::Narrow:
            return op(0xf2, false, 0x0f5a, d, reg(a, Type::D, scratchFloat));
        case Code::Bits:
            return op(0x66, n.type == Type::D, 0x0f6e, d, reg(a, Type::I, scratch));
        case Code::Compare: {
            bool parity;
            const int cc = compare(n, a, b, parity);
            op(0, false, 0x0f90 | cc, 0, scratch, 1);
            if (parity) {
                op(0, false, 0x0f90 | (cc == 4 ? 11 : 10), 0, second, 1);
                op(0, false, cc == 4 ? 0x23 : 0x0b, scratch, second);
            }
            return op(0, false, 0x0fb6, d, scratch, 1);
        }
        case Code::Load: {
            const auto m = address(n);
            switch (n.mem) {
            case Mem::I64:
            case Mem::P:
                return mov(d, m);
            case Mem::I32:
                return op(0, true, 0x63, d, m);
            case Mem::U8:
                return op(0, false, 0x0fb6, d, m);
            case Mem::D:
                return movf(Type::D, d, m);
            case Mem::S:
                return movf(Type::S, d, m);
            }
            return;
        }
        case Code::Store: {
            const auto& value = at.back();
            auto m = address(n);
            if (value.kind == Place::Register) {
                const int v = int(value.value);
                if (n.mem == Mem::D) return movf(Type::D, m, v);
                if (n.mem == Mem::S) return movf(Type::S, m, v);
                if (n.mem == Mem::U8) return op(0, false, 0x88, v, m, 1);
                return op(0, n.mem == Mem::I64, 0x89, v, m);
            }
            const int64_t k = value.value;
            if (value.kind == Place::Constant) {
                if (n.mem == Mem::U8) {
                    op(0, false, 0xc6, 0, m, 0, 1);
                    return byte(int(k));
                }
                if (n.mem == Mem::S || n.mem == Mem::I32 || small(k)) {
                    op(0, n.mem != Mem::S && n.mem != Mem::I32, 0xc7, 0, m, 0, 4);
                    return word(k);
                }
            }
            // Both temporaries can already hold the address.
            if (m.base == scratch && m.index == second) {
                lea(scratch, m);
                m = {scratch, none, 0, 0};
            }
            const int free = m.base == scratch || m.index == scratch ? second : scratch;
            load(Type::I, free, value);
            return mov(m, free);
        }
        case Code::ToInt: {
            const int x = reg(a, Type::D, scratchFloat);
            op(0xf2, true, 0x0f2c, d, x);
            group(7, d, int64_t(1));
            slow.push_back({label(), label(), step.node, step.live, {Place::Register, x}, {}, d});
            jump(0, slow.back().label);
            return bind(slow.back().back);
        }
        case Code::New: {
            const int64_t cells =
                int64_t(offsetof(CvHot, cells)) + 8 * cv_size_class(size_t(n.imm));
            constexpr int64_t ends = offsetof(CvHot, ends) - offsetof(CvHot, cells);
            const auto width = int64_t(cv_cell_size(cv_size_class(size_t(n.imm))));
            const int to = d == none ? int(second) : d;
            slow.push_back({label(), label(), step.node, step.live, {}, {}, d});
            if (n.imm > CV_MAX_CELL) {
                jump(slow.back().label);
            } else {
                mov(to, Address{context, none, 0, cells});
                group(7, to, Address{context, none, 0, cells + ends});
                jump(4, slow.back().label);
                lea(scratch, Address{to, none, 0, width});
                mov(Address{context, none, 0, cells}, scratch);
            }
            return bind(slow.back().back);
        }
        case Code::Grow: {
            const int x = reg(a, Type::I, scratch), y = reg(b, Type::I, second);
            group(7, y, Address{x, none, 0, offsetof(CvArray, capacity)});
            slow.push_back(
                {label(), label(), step.node, step.live, {Place::Register, x}, {}, none});
            jump(4, slow.back().label);
            return bind(slow.back().back);
        }
        case Code::StopCheck:
            mov(scratch, Address{context, none, 0, offsetof(CvHot, stop)});
            op(0, false, 0x83, 7, Address{scratch, none, 0, 0}, 0, 1);
            byte(0);
            slow.push_back({label(), label(), step.node, 0, {}, {}, none});
            return jump(5, slow.back().label);
        case Code::Check: {
            const int trap = label();
            slow.push_back({trap, -1, step.node, 0, a, b, none});
            bool parity;
            const int cc = compare(n, a, b, parity);
            if (parity) {
                // The condition is an inequality, which holds for unordered operands.
                const size_t unordered = shortJump(0x7a);
                jump(cc ^ 1, trap);
                return land(unordered);
            }
            return jump(cc ^ 1, trap);
        }
        case Code::Call:
        case Code::CallVirtual:
        case Code::CallInterface:
            return rookCall(n, d);
        case Code::Runtime:
            if (collects(n)) sweep(step);
            return runtimeCall(n, d);
        case Code::Jump:
            moves(step.after);
            return leave(g.blocks[size_t(n.block)].succs[0], following);
        case Code::Branch: {
            const auto& succs = g.blocks[size_t(n.block)].succs;
            const int yes = target(succs[0]), no = target(succs[1]);
            const int next = following < 0 ? -1 : target(following);
            if (alloc.fused[size_t(n.a)]) return branch(g[n.a], a, b, yes, no, next);
            Node test;
            test.code = Code::Compare;
            test.cond = Cond::Ne;
            test.a = n.a;
            return branch(test, a, {Place::Constant, 0}, yes, no, next);
        }
        case Code::Return:
            if (n.a >= 0) {
                const Type t = g[n.a].type;
                load(t, floating(t) ? xmm(0) : int(rax), a);
            }
            if (size) group(0, rsp, size);
            for (size_t i = pushed.size(); i-- > 0;) {
                if (pushed[i] > 7) byte(0x41);
                byte(0x58 | (pushed[i] & 7));
            }
            return byte(0xc3);
        default:
            throw Unsupported{"unknown node"};
        }
    }
    void leave(int to, int following) {
        const int l = target(to);
        if (following < 0 || target(following) != l) jump(l);
    }
    void stub(const Slow& s) {
        bind(s.label);
        const auto& n = g[s.node];
        if (n.code == Code::Check || n.code == Code::StopCheck) {
            if (n.code == Code::Check) {
                const Type t = g[n.a].type;
                std::vector<Move> list;
                if (!floating(t)) {
                    list.push_back({s.a, {Place::Register, foreign[3]}, Type::I});
#ifndef _WIN32
                    list.push_back({s.b, {Place::Register, foreign[4]}, Type::I});
#else
                    store(Type::I, {rsp, none, 0, 32}, s.b);
#endif
                }
                moves(list);
            }
            publish(n);
            mov(foreign[0], context);
            if (n.code == Code::StopCheck)
                return call(reinterpret_cast<const void*>(rook_jit_stopped));
            if (depth(n))
                lea(foreign[1], {record, none, 0, 16 * depth(n)});
            else
                mov(foreign[1], record);
            set(foreign[2], int(n.trap));
            return call(reinterpret_cast<const void*>(rook_jit_trap));
        }
        // Keep the registers that hold values of other instructions.
        const Mask keep = s.live & volatiles & ~(s.result == none ? 0 : bit(s.result));
        int64_t at = saves;
        for (Mask m = keep; m; m &= m - 1, at += 8) {
            const int r = std::countr_zero(m);
            if (r >= firstFloat)
                movf(Type::D, Address{rsp, none, 0, at}, r);
            else
                mov(Address{rsp, none, 0, at}, r);
        }
        if (n.code == Code::Grow) {
            mov(foreign[1], int(s.a.value));
            set(foreign[2], n.imm);
        } else if (n.code == Code::New) {
            set(foreign[1], n.imm);
        } else {
#ifdef _WIN32
            movf(xmm(1), int(s.a.value));
#else
            movf(xmm(0), int(s.a.value));
#endif
        }
        publish(n);
        mov(foreign[0], context);
        call(n.code == Code::Grow  ? reinterpret_cast<const void*>(rook_jit_grow)
             : n.code == Code::New ? reinterpret_cast<const void*>(rook_jit_cell)
                                   : reinterpret_cast<const void*>(rook_jit_to_int));
        if (s.result != none) mov(s.result, rax);
        at = saves;
        for (Mask m = keep; m; m &= m - 1, at += 8) {
            const int r = std::countr_zero(m);
            if (r >= firstFloat)
                movf(Type::D, r, Address{rsp, none, 0, at});
            else
                mov(r, Address{rsp, none, 0, at});
        }
        if (n.code == Code::New && s.result == none) mov(second, rax);
        jump(s.back);
    }
    void run() {
        // Lay out the frame.
        bool keeps = false;
        size_t kept = 0;
        for (auto& part : alloc.parts)
            for (auto& step : part.steps) {
                const auto& n = g[step.node];
                if (n.code == Code::Call || n.code == Code::CallVirtual ||
                    n.code == Code::CallInterface) {
                    int ints = 0, floats = 0;
                    for (int v : n.args)
                        ++(floating(g[v].type) ? floats : ints);
                    arguments =
                        std::max<int64_t>(arguments, 8 * (std::max(0, ints - intArguments) +
                                                          std::max(0, floats - floatArguments)));
                } else if (n.code == Code::Runtime) {
                    arguments = std::max<int64_t>(
                        arguments,
                        shadow + 8 * std::max(0, int(n.args.size()) - int(std::size(foreign))));
                } else if (n.code == Code::New || n.code == Code::Grow || n.code == Code::ToInt ||
                           n.code == Code::Check || n.code == Code::StopCheck) {
                    keeps = true;
                    kept = std::max(kept, size_t(std::popcount(step.live & volatiles)));
                }
            }
        if (keeps) arguments = std::max<int64_t>(arguments, shadow ? shadow + 8 : 0);
        for (int r : {int(rbx), int(rbp), int(r12), int(r13)})
            if (alloc.used & bit(r)) pushed.push_back(r);
        buffers = (arguments + 15) / 16 * 16;
        slots = buffers + int64_t(g.stack + 15) / 16 * 16;
        saves = slots + 8 * int64_t(alloc.slots);
        size = saves + 8 * int64_t(kept);
        // The return address and the saved registers are on the stack as well.
        if ((size + 8 + 8 * int64_t(pushed.size())) % 16) size += 8;

        blockLabels = int(labels.size());
        for (size_t i = 0; i < g.blocks.size(); ++i)
            label();
        findTargets();
        const int overflow = label(), boundary = label();
        if (!g.kernel) {
            if (g.headroom) {
                lea(scratch, {record, none, 0, 16 * g.headroom});
                group(7, scratch, Address{context, none, 0, offsetof(CvHot, limit)});
                jump(3, boundary);
            } else {
                group(7, record, Address{context, none, 0, offsetof(CvHot, limit)});
                jump(3, overflow);
            }
            int low = rsp;
            if (size > 4096) {
                lea(scratch, {rsp, none, 0, -size});
                low = scratch;
            }
            group(7, low, Address{context, none, 0, offsetof(CvHot, stackLimit)});
            jump(2, overflow);
        }
        for (int r : pushed) {
            if (r > 7) byte(0x41);
            byte(0x50 | (r & 7));
        }
        // Touch each page of a large frame in order, because the system extends the stack so.
        for (int64_t page = 4096; page < size; page += 4096)
            op(0, false, 0x85, rax, Address{rsp, none, 0, -page});
        if (size) group(5, rsp, size);
        auto entry = arrivals();
        dropEmpty();
        for (size_t i = 0; i < alloc.parts.size(); ++i) {
            const auto& part = alloc.parts[i];
            const int following = i + 1 < alloc.parts.size() ? alloc.parts[i + 1].block : -1;
            const auto& block = g.blocks[size_t(part.block)];
            if (block.loop == part.block && i)
                while (out.size() % 16)
                    nop();
            bind(blockLabels + part.block);
            moves(i ? part.entry : entry);
            for (auto& m : part.stores)
                move(m);
            for (auto& step : part.steps) {
                moves(step.before);
                instruction(step, following);
                if (!terminator(g[step.node].code))
                    for (auto& m : step.after)
                        move(m);
            }
        }
        for (size_t i = 0; i < slow.size(); ++i)
            stub(slow[i]);
        if (!g.kernel) {
            bind(overflow);
            mov(foreign[0], context);
            mov(foreign[1], record);
            group(4, rsp, int64_t(-16));
            if (shadow) group(5, rsp, int64_t(shadow));
            call(reinterpret_cast<const void*>(rook_jit_overflow));
            if (g.headroom) {
                bind(boundary);
                set(scratch, g.function);
                byte(0xe9);
                word(int64_t(uintptr_t(request.shared.interpret)) - int64_t(uintptr_t(origin)) -
                     int64_t(out.size()) - 4);
            }
        }
        while (out.size() % 16)
            byte(0xcc);
        for (auto& [value, l] : pool) {
            bind(l);
            quad(int64_t(value.first));
            quad(int64_t(value.second));
        }
        patch();
    }
    void nop() {
        const size_t rest = 16 - out.size() % 16;
        static constexpr uint8_t table[8][8]{{0x90},
                                             {0x66, 0x90},
                                             {0x0f, 0x1f, 0x00},
                                             {0x0f, 0x1f, 0x40, 0x00},
                                             {0x0f, 0x1f, 0x44, 0x00, 0x00},
                                             {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
                                             {0x0f, 0x1f, 0x80, 0, 0, 0, 0},
                                             {0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0}};
        const size_t n = std::min<size_t>(rest, 8);
        out.insert(out.end(), table[n - 1], table[n - 1] + n);
    }
    // Parameters move from where the caller put them. Those on the stack come last.
    std::vector<Move> arrivals() {
        std::vector<Move> list;
        std::vector<Move> memory;
        for (auto m : alloc.parts[0].entry) {
            int ints = 0, floats = 0, stacked = 0;
            const int64_t last = m.from.value;
            for (int64_t i = 0; i <= last; ++i) {
                const bool f = floating(g.params[size_t(i)]);
                const int index = f ? floats++ : ints++;
                const bool fits = index < (f ? floatArguments : intArguments);
                if (i < last) {
                    stacked += !fits;
                    continue;
                }
                if (fits) {
                    m.from = {Place::Register, f ? xmm(index) : argument[index]};
                    list.push_back(m);
                } else {
                    m.from.value = stacked;
                    memory.push_back(m);
                }
            }
        }
        moves(list);
        for (auto& m : memory) {
            if (m.to.kind == Place::Register) {
                if (floating(m.type))
                    movf(m.type, int(m.to.value), incoming(m.from.value));
                else
                    mov(int(m.to.value), incoming(m.from.value));
            } else {
                mov(scratch, incoming(m.from.value));
                mov(slotAddress(m.to.value), scratch);
            }
        }
        return {};
    }
};
} // namespace

bool supported() {
    return features.sse41;
}
std::vector<uint8_t> generate(const Request& request) {
    std::vector<uint8_t> code;
    Generator(code, request).run();
    return code;
}
Stubs stubs(std::vector<uint8_t>& code) {
    Assembler a{code};
    Stubs s{};
    auto align = [&] {
        while (code.size() % 16)
            a.byte(0xcc);
    };
    auto push = [&](int r) {
        if (r > 7) a.byte(0x41);
        a.byte(0x50 | (r & 7));
    };
    auto pop = [&](int r) {
        if (r > 7) a.byte(0x41);
        a.byte(0x58 | (r & 7));
    };
#ifdef _WIN32
    const std::vector<int> saved{rbx, rbp, rdi, rsi, r12, r13, r14, r15};
    constexpr int vectors = 160;
#else
    const std::vector<int> saved{rbx, rbp, r12, r13, r14, r15};
    constexpr int vectors = 0;
#endif
    // enter(ctx, record, code, registers)
    s.enter = code.size();
    for (int r : saved)
        push(r);
    constexpr int room = vectors + 24; // Keeps the block address, and aligns the stack.
    a.group(5, rsp, int64_t(room));
#ifdef _WIN32
    for (int i = 0; i < 10; ++i)
        a.op(0, false, 0x0f29, 6 + i, Address{rsp, none, 0, 16 * i});
#endif
    a.mov(context, foreign[0]);
    a.mov(record, foreign[1]);
    a.mov(r10, foreign[3]);
    a.mov(r11, foreign[2]);
    a.mov(Address{rsp, none, 0, vectors}, r10);
    a.mov(Address{context, none, 0, offsetof(CvHot, frame)}, rsp);
    // Copy the arguments that travel in memory.
    a.mov(rax, Address{r10, none, 0, offsetof(Registers, count)});
    a.mov(rcx, rax);
    a.group(0, rcx, int64_t(1));
    a.group(4, rcx, int64_t(-2));
    a.op(0, true, 0xc1, 4, rcx);
    a.byte(3);
    a.group(5, rsp, int(rcx));
    a.mov(rcx, Address{r10, none, 0, offsetof(Registers, stack)});
    const size_t loop = code.size();
    a.group(5, rax, int64_t(1));
    const size_t done = a.shortJump(0x78);
    a.mov(rdx, Address{rcx, rax, 3, 0});
    a.mov(Address{rsp, rax, 3, 0}, rdx);
    a.byte(0xeb);
    a.byte(int(loop) - int(code.size()) - 1);
    a.land(done);
    for (int i = 0; i < floatArguments; ++i)
        a.movf(Type::D, xmm(i),
               Address{r10, none, 0, int64_t(offsetof(Registers, floats)) + 8 * i});
    for (int i = 0; i < intArguments; ++i)
        a.mov(argument[i], Address{r10, none, 0, 8 * i});
    a.op(0, false, 0xff, 2, r11);
    a.mov(rsp, Address{context, none, 0, offsetof(CvHot, frame)});
    a.mov(r10, Address{rsp, none, 0, vectors});
    a.movf(Type::D, Address{r10, none, 0, offsetof(Registers, floats)}, xmm(0));
    a.mov(Address{r10, none, 0, 0}, rax);
    const size_t restore = code.size();
#ifdef _WIN32
    for (int i = 0; i < 10; ++i)
        a.op(0, false, 0x0f28, 6 + i, Address{rsp, none, 0, 16 * i});
#endif
    a.group(0, rsp, int64_t(room));
    for (size_t i = saved.size(); i-- > 0;)
        pop(saved[i]);
    a.byte(0xc3);
    align();
    // leave(ctx) returns from the innermost enter after a failure.
    s.leave = code.size();
    a.mov(rsp, Address{foreign[0], none, 0, offsetof(CvHot, frame)});
    a.byte(0xe9);
    a.word(int64_t(restore) - int64_t(code.size()) - 4);
    align();
    // Both save the argument registers. The number of the function is in the scratch register.
    constexpr int block = shadow, frame = (shadow + int(sizeof(Registers)) + 15) / 16 * 16 + 8;
    auto spill = [&] {
        a.group(5, rsp, int64_t(frame));
        for (int i = 0; i < intArguments; ++i)
            a.mov(Address{rsp, none, 0, block + 8 * i}, argument[i]);
        for (int i = 0; i < floatArguments; ++i)
            a.movf(Type::D,
                   Address{rsp, none, 0, block + int64_t(offsetof(Registers, floats)) + 8 * i},
                   xmm(i));
    };
    s.lazy = code.size();
    spill();
    a.mov(foreign[0], context);
    a.mov(foreign[1], record);
    a.mov(foreign[2], scratch);
    a.call(reinterpret_cast<const void*>(rook_jit_compile));
    a.mov(scratch, rax);
    for (int i = 0; i < intArguments; ++i)
        a.mov(argument[i], Address{rsp, none, 0, block + 8 * i});
    for (int i = 0; i < floatArguments; ++i)
        a.movf(Type::D, xmm(i),
               Address{rsp, none, 0, block + int64_t(offsetof(Registers, floats)) + 8 * i});
    a.group(0, rsp, int64_t(frame));
    a.op(0, false, 0xff, 4, scratch);
    align();
    s.interpret = code.size();
    spill();
    a.lea(rax, {rsp, none, 0, frame + 8});
    a.mov(Address{rsp, none, 0, block + int64_t(offsetof(Registers, stack))}, rax);
    a.mov(foreign[0], context);
    a.mov(foreign[1], record);
    a.mov(foreign[2], scratch);
    a.lea(foreign[3], {rsp, none, 0, block});
    a.call(reinterpret_cast<const void*>(rook_jit_interpret));
    a.op(0x66, true, 0x0f6e, xmm(0), rax);
    a.group(0, rsp, int64_t(frame));
    a.byte(0xc3);
    align();
    return s;
}
size_t lazyEntry(std::vector<uint8_t>& code, const uint8_t* address, const uint8_t* lazy,
                 int index) {
    Assembler a{code, address};
    const size_t at = code.size();
    a.byte(0x41);
    a.byte(0xb8 | (scratch & 7));
    a.word(index);
    a.byte(0xe9);
    a.word(int64_t(uintptr_t(lazy)) - int64_t(uintptr_t(address)) - int64_t(code.size()) - 4);
    return at;
}
} // namespace rook::jit
#endif
