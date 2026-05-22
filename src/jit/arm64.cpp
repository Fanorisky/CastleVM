#if defined(__aarch64__) && !defined(_WIN32) && !defined(__APPLE__)
#include "machine.hpp"
#include <bit>
#include <cstring>
#include <map>

namespace rook::jit {
namespace {
constexpr int none = -1, zero = 31, sp = 31; // The instruction decides which one 31 is.
constexpr int link = 30, context = 28, record = 27;
constexpr int vec(int i) {
    return firstFloat + i;
}
constexpr int scratch = 16, second = 17, scratchFloat = vec(31), secondFloat = vec(30);
constexpr int foreignInts = 8;
constexpr Mask range(int first, int last) {
    Mask m = 0;
    for (int r = first; r <= last; ++r)
        m |= bit(r);
    return m;
}
constexpr Mask preservedInts = range(19, 26), preserved = preservedInts | range(vec(8), vec(15));
constexpr Mask volatiles = range(0, 15) | range(vec(0), vec(7)) | range(vec(16), vec(29));

struct Address {
    int base = none, index = none, scale = 0;
    int64_t disp = 0;
};
int bytesOf(Mem m) {
    return m == Mem::U8 ? 1 : m == Mem::I32 || m == Mem::S ? 4 : 8;
}
// The fields N, immr and imms of a logical instruction, for the constants that it can hold.
bool logical(uint64_t v, uint32_t& fields) {
    if (!v || !~v) return false;
    int width = 64;
    while (width > 2) {
        const int half = width / 2;
        const uint64_t mask = (uint64_t(1) << half) - 1;
        if ((v & mask) != (v >> half & mask)) break;
        width = half;
    }
    const uint64_t mask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
    const uint64_t part = v & mask;
    auto turn = [&](int by) { return by ? (part >> by | part << (width - by)) & mask : part; };
    const int ones = std::popcount(part);
    const uint64_t low = (uint64_t(1) << ones) - 1;
    for (int by = 0; by < width; ++by)
        if (turn(by) == low) {
            const uint32_t size = width == 64 ? 0 : uint32_t(-width * 2) & 63;
            fields = uint32_t(width == 64) << 22 | uint32_t((width - by) % width) << 16 |
                     (size | uint32_t(ones - 1)) << 10;
            return true;
        }
    return false;
}

struct Assembler {
    std::vector<uint8_t>& out;
    const uint8_t* origin = nullptr;
    std::vector<int64_t> labels{};
    enum Reach { Near, Far };
    struct Fixup {
        size_t at;
        int label;
        Reach reach;
    };
    std::vector<Fixup> fixups{};

    void word(uint32_t v) {
        const size_t at = out.size();
        out.resize(at + 4);
        std::memcpy(&out[at], &v, 4);
    }
    static uint32_t n(int r) { return uint32_t(r & 31); }
    void three(uint32_t code, int d, int a, int b) { word(code | n(b) << 16 | n(a) << 5 | n(d)); }
    void two(uint32_t code, int d, int a) { word(code | n(a) << 5 | n(d)); }

    int label() {
        labels.push_back(-1);
        return int(labels.size()) - 1;
    }
    void bind(int l) { labels[size_t(l)] = int64_t(out.size()); }
    void patch() {
        for (auto [at, l, reach] : fixups) {
            const int64_t delta = (labels[size_t(l)] - int64_t(at)) / 4;
            const int bits = reach == Far ? 26 : 19;
            if (delta < -(int64_t(1) << (bits - 1)) || delta >= int64_t(1) << (bits - 1))
                throw Unsupported{"function too large"};
            uint32_t code;
            std::memcpy(&code, &out[at], 4);
            const uint32_t field = uint32_t(delta) & ((uint32_t(1) << bits) - 1);
            code |= reach == Far ? field : field << 5;
            std::memcpy(&out[at], &code, 4);
        }
    }
    void jump(int l) {
        fixups.push_back({out.size(), l, Far});
        word(0x14000000);
    }
    void jump(int condition, int l) {
        fixups.push_back({out.size(), l, Near});
        word(0x54000000 | uint32_t(condition));
    }
    void jumpZero(int r, bool isZero, int l, bool narrow = false) {
        fixups.push_back({out.size(), l, Near});
        word((narrow ? 0x34000000u : 0xb4000000u) | (isZero ? 0 : 1u << 24) | n(r));
    }
    // A jump to other code in the same memory.
    void jump(const uint8_t* to, bool linked = false) {
        const int64_t delta =
            int64_t(uintptr_t(to)) - int64_t(uintptr_t(origin)) - int64_t(out.size());
        word((linked ? 0x94000000u : 0x14000000u) | (uint32_t(delta / 4) & 0x3ffffff));
    }
    void call(const void* to) {
        const int64_t delta =
            int64_t(uintptr_t(to)) - int64_t(uintptr_t(origin)) - int64_t(out.size());
        if (origin && delta >= -(int64_t(1) << 27) && delta < int64_t(1) << 27)
            return jump(static_cast<const uint8_t*>(to), true);
        set(scratch, int64_t(uintptr_t(to)));
        two(0xd63f0000, 0, scratch);
    }

    void mov(int d, int a) {
        if (d != a) three(0xaa000000, d, zero, a);
    }
    void movf(int d, int a) {
        if (d != a) two(0x1e604000, d, a);
    }
    void set(int d, int64_t value) {
        const auto v = uint64_t(value);
        int zeros = 0, ones = 0;
        for (int i = 0; i < 4; ++i) {
            const auto part = uint16_t(v >> 16 * i);
            zeros += part == 0;
            ones += part == 0xffff;
        }
        uint32_t fields;
        if (zeros < 3 && ones < 3 && logical(v, fields))
            return word(0xb2000000 | fields | n(zero) << 5 | n(d));
        const bool inverted = ones > zeros;
        const uint16_t skip = inverted ? 0xffff : 0;
        bool first = true;
        for (int i = 0; i < 4; ++i) {
            const auto part = uint16_t(v >> 16 * i);
            if (part == skip && !(first && i == 3)) continue;
            const uint32_t code = !first ? 0xf2800000u : inverted ? 0x92800000u : 0xd2800000u;
            word(code | uint32_t(i) << 21 |
                 uint32_t(first && inverted ? uint16_t(~part) : part) << 5 | n(d));
            first = false;
        }
    }
    // Adds a constant. Both registers can be the stack pointer.
    void add(int d, int a, int64_t v, int temporary = scratch) {
        const uint64_t u = v < 0 ? 0 - uint64_t(v) : uint64_t(v);
        const uint32_t code = v < 0 ? 0xd1000000 : 0x91000000;
        if (u < 4096) {
            if (u || d != a) two(code | uint32_t(u) << 10, d, a);
        } else if (u < 4096 * 4096) {
            two(code | 1u << 22 | uint32_t(u >> 12) << 10, d, a);
            if (u & 4095) two(code | uint32_t(u & 4095) << 10, d, d);
        } else {
            set(temporary, v);
            three(0x8b206000, d, a, temporary);
        }
    }
    void compare(int a, int64_t v, int temporary) {
        if (v >= 0 && v < 4096) return two(0xf1000000 | uint32_t(v) << 10, zero, a);
        if (v < 0 && v > -4096) return two(0xb1000000 | uint32_t(-v) << 10, zero, a);
        set(temporary, v);
        three(0xeb000000, zero, a, temporary);
    }
    // The address of data in the same memory.
    void page(int d, const uint8_t* to) {
        const auto here = (uintptr_t(origin) + out.size()) >> 12, there = uintptr_t(to) >> 12;
        const auto delta = uint32_t(int64_t(there) - int64_t(here));
        word(0x90000000 | (delta & 3) << 29 | (delta >> 2 & 0x7ffff) << 5 | n(d));
        add(d, d, int64_t(uintptr_t(to) & 4095));
    }

    enum Way { Write, Read, Extend };
    // Reads or writes memory. The scratch register can take part of the address.
    void access(Way way, int bytes, int r, Address m) {
        const int shift = std::countr_zero(unsigned(bytes));
        const uint32_t code = uint32_t(shift) << 30 | 0x38000000 |
                              (r >= firstFloat ? 1u << 26 : 0) | uint32_t(way) << 22;
        if (m.index != none && (m.disp || (m.scale && m.scale != shift))) {
            if (m.disp)
                add(scratch, m.base, m.disp, scratch);
            else
                three(0x8b206000 | uint32_t(m.scale) << 10, scratch, m.base, m.index),
                    m.index = none;
            m.base = scratch;
            m.disp = 0;
            if (m.index != none && m.scale && m.scale != shift) {
                three(0x8b206000 | uint32_t(m.scale) << 10, scratch, scratch, m.index);
                m.index = none;
            }
        }
        if (m.index != none)
            return three(code | 0x00206800 | (m.scale ? 1u << 12 : 0), r, m.base, m.index);
        if (m.disp >= 0 && m.disp % bytes == 0 && m.disp / bytes < 4096)
            return two(code | 1u << 24 | uint32_t(m.disp / bytes) << 10, r, m.base);
        if (m.disp >= -256 && m.disp < 256)
            return two(code | (uint32_t(m.disp) & 511) << 12, r, m.base);
        add(scratch, m.base, m.disp, scratch);
        two(code | 1u << 24, r, scratch);
    }
    void load(int r, const Address& m) { access(Read, 8, r, m); }
    void store(int r, const Address& m) { access(Write, 8, r, m); }
};

int code(Cond c) {
    constexpr int table[]{0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
    return table[int(c)];
}

void needs(const Graph& g, const Node& n, Needs& out) {
    auto reg = [&](int v) {
        if (v >= 0) out.uses.push_back({v, true, false, none});
    };
    auto any = [&](int v, int hint) { out.uses.push_back({v, false, false, hint}); };
    switch (n.code) {
    case Code::Call:
    case Code::CallVirtual:
    case Code::CallInterface:
    case Code::Runtime: {
        int ints = 0, floats = 0;
        for (int v : n.args) {
            const bool f = v >= 0 && floating(g[v].type);
            const int index = f ? floats++ : ints++;
            if (v >= 0) any(v, index >= 8 ? none : f ? vec(index) : index);
        }
        out.clobbers = volatiles;
        out.hint = floating(n.type) ? vec(0) : 0;
        if (collects(n)) {
            // Callers keep values in the registers, which are then in the frame.
            out.clobbers |= preservedInts;
            out.exact = true;
        }
        break;
    }
    case Code::MulHigh:
        reg(n.a);
        break;
    case Code::Return:
        if (n.a >= 0) any(n.a, floating(g[n.a].type) ? vec(0) : 0);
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
const Target machine = [] {
    std::vector<int> ints, floats;
    for (int r = 0; r < 16; ++r)
        ints.push_back(r);
    for (int r = 19; r < 27; ++r)
        ints.push_back(r);
    for (int r = 0; r < 8; ++r)
        floats.push_back(vec(r));
    for (int r = 16; r < 30; ++r)
        floats.push_back(vec(r));
    for (int r = 8; r < 16; ++r)
        floats.push_back(vec(r));
    return Target{ints, floats, preserved, needs};
}();

struct Generator : Assembler, Layout {
    std::map<uint64_t, int> pool{};
    struct Slow {
        int label, back;
        int node;
        Mask live;
        Place a, b;
        int result;
    };
    std::vector<Slow> slow{};
    // The frame, from the stack pointer up: arguments, local buffers, slots, saved registers.
    int64_t arguments = 0, buffers = 0, slots = 0, saves = 0, keep = 0, size = 0;
    std::vector<int> pushed{};

    Generator(std::vector<uint8_t>& code, const Request& r)
        : Assembler{code, r.address}, Layout(r, machine) {}

    Address slotAddress(int64_t slot) const { return {sp, none, 0, slots + 8 * slot}; }
    Address incoming(int64_t index) const { return {sp, none, 0, size + 8 * index}; }

    // Moves between places.
    void load(Type t, int to, const Place& from) {
        switch (from.kind) {
        case Place::Register:
            return floating(t) ? movf(to, int(from.value)) : mov(to, int(from.value));
        case Place::Slot:
            return Assembler::load(to, slotAddress(from.value));
        case Place::Constant:
            if (!floating(t)) return set(to, from.value);
            if (!from.value) return two(0x9e670000, to, zero);
            {
                auto [it, fresh] = pool.emplace(uint64_t(from.value), 0);
                if (fresh) it->second = label();
                fixups.push_back({out.size(), it->second, Near});
                return word(0x5c000000 | n(to));
            }
        case Place::Address:
            return add(to, sp, buffers + from.value);
        default:
            return;
        }
    }
    void store(const Address& to, const Place& from) {
        if (from.kind == Place::Register) return Assembler::store(int(from.value), to);
        if (from.kind == Place::Constant && !from.value) return Assembler::store(zero, to);
        load(Type::I, scratch, from);
        Assembler::store(scratch, to);
    }
    void move(const Move& m) {
        if (m.to.kind == Place::Register)
            load(m.type, int(m.to.value), m.from);
        else
            store(slotAddress(m.to.value), m.from);
    }
    void swap(const Move& m) {
        const bool a = m.from.kind == Place::Register, b = m.to.kind == Place::Register;
        if (a && b) {
            const bool f = floating(m.type);
            const int x = int(m.from.value), y = int(m.to.value), free = f ? scratchFloat : scratch;
            load(m.type, free, m.to);
            load(m.type, y, m.from);
            load(m.type, x, {Place::Register, free});
        } else if (a || b) {
            const auto& reg = a ? m.from : m.to;
            const auto memory = slotAddress((a ? m.to : m.from).value);
            Assembler::load(scratch, memory);
            store(memory, reg);
            if (floating(m.type))
                two(0x9e670000, int(reg.value), scratch);
            else
                mov(int(reg.value), scratch);
        } else {
            Assembler::load(scratch, slotAddress(m.from.value));
            Assembler::load(second, slotAddress(m.to.value));
            Assembler::store(second, slotAddress(m.from.value));
            Assembler::store(scratch, slotAddress(m.to.value));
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
        if (p.kind == Place::Constant && !p.value && !floating(t)) return zero;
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
            m.base = sp;
            m.disp += buffers + g[n.a].imm;
        } else {
            const auto& p = (*operands)[0];
            m.base = p.kind == Place::Register ? int(p.value) : scratch;
            if (m.base == scratch) load(Type::I, scratch, p);
        }
        if (n.b >= 0) m.index = reg((*operands)[n.a >= 0 ? 1 : 0], Type::I, second);
        return m;
    }

    void addition(bool subtract, int d, const Place& a, const Place& b) {
        const int x = a.kind == Place::Constant && !a.value ? int(zero) : reg(a, Type::I, second);
        if (b.kind == Place::Constant && x != zero) {
            const int64_t v = subtract ? int64_t(0 - uint64_t(b.value)) : b.value;
            if (v > -4096 * 4096 && v < 4096 * 4096) return v ? add(d, x, v) : mov(d, x);
        }
        three(subtract ? 0xcb000000 : 0x8b000000, d, x, reg(b, Type::I, scratch));
    }
    void logic(uint32_t kind, int d, const Place& a, const Place& b) {
        const int x = reg(a, Type::I, second);
        uint32_t fields;
        if (b.kind == Place::Constant && logical(uint64_t(b.value), fields))
            return two(0x92000000 | kind | fields, d, x);
        three(0x8a000000 | kind, d, x, reg(b, Type::I, scratch));
    }
    void shift(Code kind, int d, const Place& a, const Place& b) {
        const int x = reg(a, Type::I, second);
        if (b.kind == Place::Constant) {
            const auto k = uint32_t(b.value & 63);
            if (kind == Code::Shl)
                return two(0xd3400000 | ((64 - k) & 63) << 16 | (63 - k) << 10, d, x);
            return two((kind == Code::Shr ? 0xd340fc00 : 0x9340fc00) | k << 16, d, x);
        }
        const uint32_t code = kind == Code::Shl   ? 0x9ac02000
                              : kind == Code::Shr ? 0x9ac02400
                                                  : 0x9ac02800;
        three(code, d, x, reg(b, Type::I, scratch));
    }
    static uint32_t precision(Type t) { return t == Type::D ? 1u << 22 : 0; }
    void floatBinary(Type t, uint32_t operation, int d, const Place& a, const Place& b) {
        const int x = reg(a, t, scratchFloat), y = reg(b, t, secondFloat);
        three(operation | precision(t), d, x, y);
    }
    // Sets the flags, and returns the condition code.
    int compare(const Node& n, const Place& a, const Place& b) {
        const Type t = g[n.a].type;
        if (floating(t)) {
            // Comparisons with an unordered operand are false, but for inequality.
            constexpr int table[]{0, 1, 4, 9, 12, 10};
            const int x = reg(a, t, scratchFloat);
            if (b.kind == Place::Constant && !b.value)
                two(0x1e202008 | precision(t), 0, x);
            else
                three(0x1e202000 | precision(t), 0, x, reg(b, t, secondFloat));
            return table[int(n.cond)] ^ int(n.negate);
        }
        if (a.kind == Place::Constant && b.kind == Place::Register) {
            Assembler::compare(int(b.value), a.value, second);
            return code(swapped(n.cond));
        }
        const int x = reg(a, Type::I, second);
        if (b.kind == Place::Constant && x != zero)
            Assembler::compare(x, b.value, scratch);
        else
            three(0xeb000000, zero, x, reg(b, Type::I, scratch));
        return code(n.cond);
    }
    void jumpIf(const Node& n, const Place& a, const Place& b, bool holds, int to) {
        if (!floating(g[n.a].type) && n.cond <= Cond::Ne && b.kind == Place::Constant && !b.value)
            return jumpZero(reg(a, Type::I, second), (n.cond == Cond::Eq) == holds, to);
        jump(compare(n, a, b) ^ int(!holds), to);
    }
    void branch(const Node& n, const Place& a, const Place& b, int yes, int no, int following) {
        if (following == yes) return jumpIf(n, a, b, false, no);
        jumpIf(n, a, b, true, yes);
        if (following != no) jump(no);
    }

    // Publish where the code is, for a trace or a collection.
    void sites(const Node& n) {
        auto put = [&](int level, uint32_t site) {
            set(scratch, site);
            access(Write, 4, scratch, {record, none, 0, 16 * level});
        };
        put(depth(n), n.site);
        for (int f = n.frame; f; f = g.frames[size_t(f)].parent)
            put(g.frames[size_t(f)].depth - 1, g.frames[size_t(f)].site);
    }
    void publish(const Node& n) {
        sites(n);
        int from = record;
        if (depth(n)) {
            add(scratch, record, 16 * depth(n));
            from = scratch;
        }
        Assembler::store(from, {context, none, 0, offsetof(CvHot, top)});
    }
    void result(const Node& n, int d) {
        if (n.type == Type::None || d == none) return;
        if (floating(n.type))
            movf(d, vec(0));
        else
            mov(d, 0);
    }
    void place(const Node& n) {
        std::vector<Move> list;
        int ints = 0, floats = 0, stacked = 0, contextAt = none;
        size_t use = 0;
        for (int v : n.args) {
            const bool f = v >= 0 && floating(g[v].type);
            const int index = f ? floats++ : ints++;
            if (v < 0) {
                contextAt = index;
                continue;
            }
            const auto& p = (*operands)[use++];
            if (index < 8)
                list.push_back({p, {Place::Register, f ? vec(index) : index}, g[v].type});
            else
                store({sp, none, 0, 8 * stacked++}, p);
        }
        moves(list);
        if (contextAt != none) mov(contextAt, context);
    }
    void rookCall(const Node& n, int d) {
        place(n);
        sites(n);
        const int64_t advance = 16 * (depth(n) + 1);
        add(record, record, advance);
        if (n.code == Code::Call) {
            if (const auto* known = request.entry(request.engine, n.imm)) {
                jump(known, true);
            } else {
                page(scratch, request.shared.table + 8 * n.imm);
                Assembler::load(scratch, {scratch, none, 0, 0});
                two(0xd63f0000, 0, scratch);
            }
        } else {
            page(scratch,
                 n.code == Code::CallVirtual ? request.shared.classes : request.shared.interfaces);
            access(Read, 4, second, {0, none, 0, offsetof(CvHeader, cls)});
            Assembler::load(second, {scratch, second, 3, 0});
            Assembler::load(scratch, {second, none, 0, 8 * n.imm});
            two(0xd63f0000, 0, scratch);
        }
        add(record, record, -advance);
        result(n, d);
    }
    // Drop values out of use, which the collector would take for references.
    void sweep(const Allocation::Step& step) {
        add(1, sp, 0);
        for (int s : step.idle)
            Assembler::store(zero, slotAddress(s));
        for (int64_t at = saves; at < keep; at += 8)
            Assembler::store(zero, {sp, none, 0, at});
    }
    void runtimeCall(const Node& n, int d) {
        place(n);
        if (n.imm) publish(n);
        call(n.target);
        result(n, d);
    }

    void instruction(const Allocation::Step& step, int following) {
        const auto& n = g[step.node];
        operands = &alloc.operands[step.node];
        const auto& at = *operands;
        const auto& home = alloc.places[step.node];
        const int d = home.kind == Place::Register ? int(home.value) : none;
        const Place a = at.size() > 0 ? at[0] : Place{}, b = at.size() > 1 ? at[1] : Place{};
        auto unary = [&](uint32_t code) {
            two(code | precision(n.type), d, reg(a, n.type, scratchFloat));
        };
        switch (n.code) {
        case Code::Add:
            return addition(false, d, a, b);
        case Code::Sub:
            return addition(true, d, a, b);
        case Code::And:
            return logic(0, d, a, b);
        case Code::Or:
            return logic(0x20000000, d, a, b);
        case Code::Xor:
            return logic(0x40000000, d, a, b);
        case Code::Mul:
            return three(0x9b007c00, d, reg(a, Type::I, second), reg(b, Type::I, scratch));
        case Code::MulHigh:
            set(scratch, g[n.b].imm);
            return three(0x9b407c00, d, reg(a, Type::I, second), scratch);
        case Code::Div:
            return three(0x9ac00c00, d, reg(a, Type::I, second), reg(b, Type::I, scratch));
        case Code::Mod: {
            const int x = reg(a, Type::I, second), y = reg(b, Type::I, scratch);
            // One of the operands is in a register of its own.
            const int quotient = x == second ? int(link) : int(second);
            three(0x9ac00c00, quotient, x, y);
            return three(0x9b008000 | n_(x) << 10, d, quotient, y);
        }
        case Code::Shl:
        case Code::Sar:
        case Code::Shr:
            return shift(n.code, d, a, b);
        case Code::Neg:
            return three(0xcb000000, d, zero, reg(a, Type::I, scratch));
        case Code::FAdd:
            return floatBinary(n.type, 0x1e202800, d, a, b);
        case Code::FSub:
            return floatBinary(n.type, 0x1e203800, d, a, b);
        case Code::FMul:
            return floatBinary(n.type, 0x1e200800, d, a, b);
        case Code::FDiv:
            return floatBinary(n.type, 0x1e201800, d, a, b);
        case Code::FMin:
        case Code::FMax: {
            const int x = reg(a, n.type, scratchFloat), y = reg(b, n.type, secondFloat);
            three(0x1e202000 | precision(n.type), 0, x, y);
            return three(0x1e200c00 | precision(n.type) | (n.code == Code::FMin ? 4u : 12u) << 12,
                         d, x, y);
        }
        case Code::FNeg:
            return unary(0x1e214000);
        case Code::FAbs:
            return unary(0x1e20c000);
        case Code::FSqrt:
            return unary(0x1e21c000);
        case Code::FFloor:
            return unary(0x1e254000);
        case Code::FCeil:
            return unary(0x1e24c000);
        case Code::FTrunc:
            return unary(0x1e25c000);
        case Code::IntToFloat:
            return two(0x9e620000, d, reg(a, Type::I, scratch));
        case Code::Widen:
            return two(0x1e22c000, d, reg(a, Type::S, scratchFloat));
        case Code::Narrow:
            return two(0x1e624000, d, reg(a, Type::D, scratchFloat));
        case Code::Bits:
            return two(0x9e670000, d, reg(a, Type::I, scratch));
        case Code::Compare: {
            const int cc = compare(n, a, b);
            return word(0x9a9f07e0 | uint32_t(cc ^ 1) << 12 | n_(d));
        }
        case Code::Load: {
            const auto m = address(n);
            return access(n.mem == Mem::I32 ? Extend : Read, bytesOf(n.mem), d, m);
        }
        case Code::Store: {
            const auto& value = at.back();
            auto m = address(n);
            if (value.kind == Place::Register)
                return access(Write, bytesOf(n.mem), int(value.value), m);
            if (value.kind == Place::Constant && !value.value)
                return access(Write, bytesOf(n.mem), zero, m);
            // The address moves into one temporary, and the value into the other.
            if (m.index != none) {
                three(0x8b206000 | uint32_t(m.scale) << 10, scratch, m.base, m.index);
                m = {scratch, none, 0, m.disp};
            }
            if (m.disp < 0 || m.disp > 4095 || m.disp % 8) {
                add(scratch, m.base, m.disp);
                m = {scratch, none, 0, 0};
            }
            load(Type::I, second, value);
            return access(Write, bytesOf(n.mem), second, m);
        }
        case Code::ToInt: {
            const int x = reg(a, Type::D, scratchFloat);
            two(0x9e780000, d, x);
            slow.push_back({label(), label(), step.node, step.live, {Place::Register, x}, {}, d});
            // Results at the ends of the range are suspicious, and not a number becomes zero.
            three(0x1e602000, 0, x, x);
            word(0xba407001 | n_(d) << 16 | n_(d) << 5);
            jump(6, slow.back().label);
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
                Assembler::load(to, {context, none, 0, cells});
                Assembler::load(scratch, {context, none, 0, cells + ends});
                three(0xeb000000, zero, scratch, to);
                jump(0, slow.back().label);
                Assembler::add(scratch, to, width);
                Assembler::store(scratch, {context, none, 0, cells});
            }
            return bind(slow.back().back);
        }
        case Code::Grow: {
            const int x = reg(a, Type::I, scratch), y = reg(b, Type::I, second);
            Assembler::load(scratch, {x, none, 0, offsetof(CvArray, capacity)});
            three(0xeb000000, zero, scratch, y);
            slow.push_back(
                {label(), label(), step.node, step.live, {Place::Register, x}, {}, none});
            jump(0, slow.back().label);
            return bind(slow.back().back);
        }
        case Code::StopCheck:
            Assembler::load(scratch, {context, none, 0, offsetof(CvHot, stop)});
            access(Read, 1, scratch, {scratch, none, 0, 0});
            slow.push_back({label(), label(), step.node, 0, {}, {}, none});
            return jumpZero(scratch, false, slow.back().label, true);
        case Code::Check: {
            const int trap = label();
            slow.push_back({trap, -1, step.node, 0, a, b, none});
            return jumpIf(n, a, b, false, trap);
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
                load(t, floating(t) ? vec(0) : 0, a);
            }
            for (size_t i = 0; i < pushed.size(); ++i)
                Assembler::load(pushed[i], {sp, none, 0, keep + 8 * int64_t(i)});
            add(sp, sp, size);
            return word(0xd65f03c0);
        default:
            throw Unsupported{"unknown node"};
        }
    }
    static uint32_t n_(int r) { return uint32_t(r & 31); }
    void leave(int to, int following) {
        const int l = target(to);
        if (following < 0 || target(following) != l) jump(l);
    }
    void stub(const Slow& s) {
        bind(s.label);
        const auto& n = g[s.node];
        if (n.code == Code::Check || n.code == Code::StopCheck) {
            if (n.code == Code::Check && !floating(g[n.a].type))
                moves({{s.a, {Place::Register, 3}, Type::I}, {s.b, {Place::Register, 4}, Type::I}});
            publish(n);
            mov(0, context);
            if (n.code == Code::StopCheck)
                return call(reinterpret_cast<const void*>(rook_jit_stopped));
            add(1, record, 16 * depth(n));
            set(2, int(n.trap));
            return call(reinterpret_cast<const void*>(rook_jit_trap));
        }
        // Keep the registers that hold values of other instructions.
        const Mask kept = s.live & volatiles & ~(s.result == none ? 0 : bit(s.result));
        int64_t at = saves;
        for (Mask m = kept; m; m &= m - 1, at += 8)
            Assembler::store(std::countr_zero(m), {sp, none, 0, at});
        if (n.code == Code::Grow) {
            mov(1, int(s.a.value));
            set(2, n.imm);
        } else if (n.code == Code::New) {
            set(1, n.imm);
        } else {
            movf(vec(0), int(s.a.value));
        }
        publish(n);
        mov(0, context);
        call(n.code == Code::Grow  ? reinterpret_cast<const void*>(rook_jit_grow)
             : n.code == Code::New ? reinterpret_cast<const void*>(rook_jit_cell)
                                   : reinterpret_cast<const void*>(rook_jit_to_int));
        if (s.result != none)
            mov(s.result, 0);
        else if (n.code == Code::New)
            mov(second, 0);
        at = saves;
        for (Mask m = kept; m; m &= m - 1, at += 8)
            Assembler::load(std::countr_zero(m), {sp, none, 0, at});
        jump(s.back);
    }
    void run() {
        // Lay out the frame.
        bool calls = false;
        size_t kept = 0;
        for (auto& part : alloc.parts)
            for (auto& step : part.steps) {
                const auto& n = g[step.node];
                switch (n.code) {
                case Code::Call:
                case Code::CallVirtual:
                case Code::CallInterface:
                case Code::Runtime: {
                    int ints = 0, floats = 0;
                    for (int v : n.args)
                        ++(v >= 0 && floating(g[v].type) ? floats : ints);
                    if (n.code == Code::Runtime && ints > foreignInts)
                        throw Unsupported{"too many arguments"};
                    arguments = std::max<int64_t>(
                        arguments, 8 * (std::max(0, ints - 8) + std::max(0, floats - 8)));
                    calls = true;
                    break;
                }
                case Code::Mod: // Uses the link register.
                    calls = true;
                    break;
                case Code::New:
                case Code::Grow:
                case Code::ToInt:
                    calls = true;
                    kept = std::max(kept, size_t(std::popcount(step.live & volatiles)));
                    break;
                default:
                    break;
                }
            }
        for (Mask m = alloc.used & preserved; m; m &= m - 1)
            pushed.push_back(std::countr_zero(m));
        if (calls) pushed.push_back(link);
        buffers = (arguments + 15) / 16 * 16;
        slots = buffers + int64_t(g.stack + 15) / 16 * 16;
        saves = slots + 8 * int64_t(alloc.slots);
        keep = saves + 8 * int64_t(kept);
        size = (keep + 8 * int64_t(pushed.size()) + 15) / 16 * 16;
        if (size + 8 * int64_t(g.params.size()) >= 4096 * 8) throw Unsupported{"frame too large"};

        blockLabels = int(labels.size());
        for (size_t i = 0; i < g.blocks.size(); ++i)
            label();
        findTargets();
        const int overflow = label(), boundary = label();
        if (!g.kernel) {
            int top = record;
            if (g.headroom) add(top = second, record, 16 * g.headroom);
            Assembler::load(scratch, {context, none, 0, offsetof(CvHot, limit)});
            three(0xeb000000, zero, top, scratch);
            jump(2, g.headroom ? boundary : overflow);
            int low = sp;
            if (size > 4096) add(low = second, sp, -size);
            Assembler::load(scratch, {context, none, 0, offsetof(CvHot, stackLimit)});
            three(0xeb206000, zero, low, scratch);
            jump(3, overflow);
        }
        // Touch each page of a large frame in order, because the system extends the stack so.
        for (int64_t page = 4096; page < size; page += 4096) {
            add(scratch, sp, -page);
            Assembler::store(zero, {scratch, none, 0, 0});
        }
        add(sp, sp, -size);
        for (size_t i = 0; i < pushed.size(); ++i)
            Assembler::store(pushed[i], {sp, none, 0, keep + 8 * int64_t(i)});
        arrivals();
        dropEmpty();
        for (size_t i = 0; i < alloc.parts.size(); ++i) {
            const auto& part = alloc.parts[i];
            const int following = i + 1 < alloc.parts.size() ? alloc.parts[i + 1].block : -1;
            const auto& block = g.blocks[size_t(part.block)];
            if (block.loop == part.block && i)
                while (out.size() % 16)
                    word(0xd503201f);
            bind(blockLabels + part.block);
            if (i) moves(part.entry);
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
            mov(0, context);
            mov(1, record);
            call(reinterpret_cast<const void*>(rook_jit_overflow));
            if (g.headroom) {
                bind(boundary);
                set(scratch, g.function);
                jump(request.shared.interpret);
            }
        }
        if (out.size() % 8) word(0xd4200000);
        for (auto& [value, l] : pool) {
            bind(l);
            word(uint32_t(value));
            word(uint32_t(value >> 32));
        }
        patch();
    }
    // Parameters move from where the caller put them. Those on the stack come last.
    void arrivals() {
        std::vector<Move> list, memory;
        for (auto m : alloc.parts[0].entry) {
            int ints = 0, floats = 0, stacked = 0;
            const int64_t last = m.from.value;
            for (int64_t i = 0; i <= last; ++i) {
                const bool f = floating(g.params[size_t(i)]);
                const int index = f ? floats++ : ints++;
                if (i < last) {
                    stacked += index >= 8;
                } else if (index < 8) {
                    m.from = {Place::Register, f ? vec(index) : index};
                    list.push_back(m);
                } else {
                    m.from.value = stacked;
                    memory.push_back(m);
                }
            }
        }
        moves(list);
        for (auto& m : memory) {
            const int to = m.to.kind == Place::Register ? int(m.to.value) : int(scratch);
            Assembler::load(to, incoming(m.from.value));
            if (to == scratch) Assembler::store(scratch, slotAddress(m.to.value));
        }
    }
};
} // namespace

bool supported() {
    return true;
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
            a.word(0xd4200000);
    };
    std::vector<int> saved;
    for (int r = 19; r <= 30; ++r)
        saved.push_back(r);
    for (int r = 8; r < 16; ++r)
        saved.push_back(vec(r));
    constexpr int room = 176, block = 160; // Keeps the address of the registers.
    // enter(ctx, record, code, registers)
    s.enter = code.size();
    a.add(sp, sp, -room);
    for (size_t i = 0; i < saved.size(); ++i)
        a.store(saved[i], {sp, none, 0, 8 * int64_t(i)});
    a.store(3, {sp, none, 0, block});
    a.mov(context, 0);
    a.mov(record, 1);
    a.mov(scratch, 2);
    a.mov(second, 3);
    a.add(9, sp, 0);
    a.store(9, {context, none, 0, offsetof(CvHot, frame)});
    // Copy the arguments that travel in memory.
    a.load(9, {second, none, 0, offsetof(Registers, count)});
    a.load(11, {second, none, 0, offsetof(Registers, stack)});
    a.add(10, 9, 1);
    a.two(0xd341fc00, 10, 10);
    a.three(0xcb206000 | 4u << 10, sp, sp, 10);
    const int loop = a.label(), done = a.label();
    a.bind(loop);
    a.jumpZero(9, true, done);
    a.add(9, 9, -1);
    a.load(12, {11, 9, 3, 0});
    a.store(12, {sp, 9, 3, 0});
    a.jump(loop);
    a.bind(done);
    auto arguments = [&](Assembler::Way way, int base, int64_t at) {
        for (int i = 0; i < 8; ++i) {
            a.access(way, 8, vec(i),
                     {base, none, 0, at + int64_t(offsetof(Registers, floats)) + 8 * i});
            a.access(way, 8, i, {base, none, 0, at + 8 * i});
        }
    };
    arguments(Assembler::Read, second, 0);
    a.two(0xd63f0000, 0, scratch);
    a.load(9, {context, none, 0, offsetof(CvHot, frame)});
    a.add(sp, 9, 0);
    a.load(10, {sp, none, 0, block});
    a.store(vec(0), {10, none, 0, offsetof(Registers, floats)});
    a.store(0, {10, none, 0, 0});
    const int restore = a.label();
    a.bind(restore);
    for (size_t i = 0; i < saved.size(); ++i)
        a.load(saved[i], {sp, none, 0, 8 * int64_t(i)});
    a.add(sp, sp, room);
    a.word(0xd65f03c0);
    align();
    // leave(ctx) returns from the innermost enter after a failure.
    s.leave = code.size();
    a.load(9, {0, none, 0, offsetof(CvHot, frame)});
    a.add(sp, 9, 0);
    a.jump(restore);
    align();
    // Both save the argument registers. The number of the function is in the scratch register.
    constexpr int registers = (int(sizeof(Registers)) + 15) / 16 * 16, frame = registers + 16;
    auto spill = [&] {
        a.add(sp, sp, -frame);
        a.store(link, {sp, none, 0, registers});
        arguments(Assembler::Write, sp, 0);
    };
    s.lazy = code.size();
    spill();
    a.mov(0, context);
    a.mov(1, record);
    a.mov(2, scratch);
    a.call(reinterpret_cast<const void*>(rook_jit_compile));
    a.mov(scratch, 0);
    arguments(Assembler::Read, sp, 0);
    a.load(link, {sp, none, 0, registers});
    a.add(sp, sp, frame);
    a.two(0xd61f0000, 0, scratch);
    align();
    s.interpret = code.size();
    spill();
    a.add(9, sp, frame);
    a.store(9, {sp, none, 0, offsetof(Registers, stack)});
    a.mov(0, context);
    a.mov(1, record);
    a.mov(2, scratch);
    a.add(3, sp, 0);
    a.call(reinterpret_cast<const void*>(rook_jit_interpret));
    a.two(0x9e670000, vec(0), 0);
    a.load(link, {sp, none, 0, registers});
    a.add(sp, sp, frame);
    a.word(0xd65f03c0);
    align();
    a.patch();
    return s;
}
size_t lazyEntry(std::vector<uint8_t>& code, const uint8_t* address, const uint8_t* lazy,
                 int index) {
    Assembler a{code, address};
    const size_t at = code.size();
    a.set(scratch, index);
    a.jump(lazy);
    return at;
}
} // namespace rook::jit
#endif
