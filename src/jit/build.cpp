#include "../native/flow.hpp"
#include "../runtime/values.hpp"
#include "ir.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <unordered_map>

#ifdef CASTLE_JIT
namespace rook::jit {
namespace {
// Control flow of a function, with loops tested at the bottom and known conditions resolved.
struct Flow {
    struct Part {
        std::vector<int> code; // Instructions in order, without the final jump.
        int condition = -1;    // Register, or -1 for a jump.
        int yes = -1, no = -1; // Successors, or -1 after a return.
        bool stop = false;     // Look for a stop request before leaving.
    };
    std::vector<Part> parts;
    std::vector<int> order, expected;
    bool loops = false;

    Flow(const Function& f, const Info& info) {
        const int size = int(f.code.size());
        std::vector<int> start(size, -1);
        std::vector<bool> leader(size);
        leader[0] = true;
        for (int pc = 0; pc < size; ++pc) {
            const auto& i = f.code[pc];
            if (i.op != Op::Jump && i.op != Op::Unless && i.op != Op::Return) continue;
            if (i.op != Op::Return) leader[i.imm] = true;
            if (pc + 1 < size) leader[pc + 1] = true;
        }
        std::vector<int> first;
        for (int pc = 0; pc < size; ++pc)
            if (leader[pc]) {
                start[pc] = int(parts.size());
                first.push_back(pc);
                parts.emplace_back();
            }
        first.push_back(size);
        std::vector<std::pair<int, int>> latches;
        for (int b = 0; b + 1 < int(first.size()); ++b) {
            auto& part = parts[b];
            for (int pc = first[b]; pc < first[b + 1]; ++pc)
                part.code.push_back(pc);
            const int last = part.code.back();
            const auto& i = f.code[last];
            if (i.op == Op::Return) continue;
            if (i.op == Op::Jump) {
                part.code.pop_back();
                part.yes = start[i.imm];
                part.stop = info.limited ? i.imm <= last : info.plan.stopPoint(f, size_t(last));
                if (part.yes <= b) latches.push_back({b, part.yes});
            } else if (i.op == Op::Unless) {
                part.code.pop_back();
                part.condition = i.a;
                part.yes = start[last + 1];
                part.no = start[i.imm];
                if (part.no <= b) loops = true;
            } else {
                part.yes = start[last + 1];
            }
        }
        if (!latches.empty()) loops = true;
        const auto original = parts;
        for (auto [latch, head] : latches) {
            const auto& test = original[head];
            if (test.condition < 0 || test.code.size() > 10 || latch == head) continue;
            auto& part = parts[latch];
            part.code.insert(part.code.end(), test.code.begin(), test.code.end());
            part.condition = test.condition;
            part.yes = test.yes;
            part.no = test.no;
        }
        const int count = int(parts.size());
        for (int b = 0; b < count; ++b)
            if (parts[b].condition >= 0) {
                thread(f, b, true);
                thread(f, b, false);
            }
        sort();
    }

  private:
    // After a branch the condition is known, and often decides the next branch as well.
    void thread(const Function& f, int from, bool taken) {
        std::unordered_map<int, int> number;
        std::unordered_map<int, bool> known;
        std::vector<std::pair<int, int>> negated;
        int next = 0;
        auto value = [&](int r) {
            auto [it, fresh] = number.emplace(r, next);
            if (fresh) ++next;
            return it->second;
        };
        for (int pc : parts[from].code) {
            const auto& i = f.code[pc];
            if (!native::writes(i.op) || i.a < 0) continue;
            if (i.op == Op::Move) {
                const int copied = value(i.b);
                number[i.a] = copied;
            } else if (i.op == Op::Not) {
                const int source = value(i.b);
                number[i.a] = next;
                negated.push_back({next++, source});
            } else {
                number[i.a] = next++;
            }
        }
        const int condition = value(parts[from].condition);
        std::unordered_map<int, bool> values{{condition, taken}};
        for (auto [result, source] : negated) {
            if (result == condition)
                values[source] = !taken;
            else if (source == condition)
                values[result] = !taken;
        }
        for (auto [r, n] : number)
            if (auto it = values.find(n); it != values.end()) known[r] = it->second;

        int target = taken ? parts[from].yes : parts[from].no;
        std::vector<int> copied;
        bool found = false;
        for (int steps = 0; steps < 4 && target > from; ++steps) {
            const auto& part = parts[target];
            if (part.stop || part.yes < 0 || copied.size() + part.code.size() > 12) break;
            auto facts = known;
            bool simple = true;
            for (int pc : part.code) {
                const auto& i = f.code[pc];
                auto source = facts.find(i.b);
                if (i.op == Op::Bool)
                    facts[i.a] = i.imm != 0;
                else if ((i.op == Op::Move || i.op == Op::Not) && source != facts.end())
                    facts[i.a] = source->second != (i.op == Op::Not);
                else {
                    simple = false;
                    break;
                }
            }
            if (!simple) break;
            int decided = part.yes;
            if (part.condition >= 0) {
                auto it = facts.find(part.condition);
                if (it == facts.end()) break;
                if (!it->second) decided = part.no;
                found = true;
            }
            copied.insert(copied.end(), part.code.begin(), part.code.end());
            known = std::move(facts);
            target = decided;
        }
        if (!found) return;
        Part edge;
        edge.code = std::move(copied);
        edge.yes = target;
        parts.push_back(std::move(edge));
        (taken ? parts[from].yes : parts[from].no) = int(parts.size()) - 1;
    }
    void sort() {
        std::vector<uint8_t> state(parts.size());
        std::vector<std::pair<int, int>> stack{{0, 0}};
        state[0] = 1;
        while (!stack.empty()) {
            auto& [b, step] = stack.back();
            const int next = step == 0 ? parts[b].no : step == 1 ? parts[b].yes : -1;
            if (step++ > 1) {
                order.push_back(b);
                stack.pop_back();
            } else if (next >= 0 && !state[next]) {
                state[next] = 1;
                stack.push_back({next, 0});
            }
        }
        std::ranges::reverse(order);
        expected.assign(parts.size(), 0);
        for (int b : order)
            for (int next : {parts[b].yes, parts[b].no})
                if (next >= 0) ++expected[next];
    }
};

// Where the value of a bytecode register lives.
struct Place {
    enum Kind { None, Scalar, Record, Pointer, Array } kind = None;
    int var = -1; // A variable, or the first of one per field.
    int cls = -1;
};
struct Buffer {
    int offset = 0;          // Of a fixed buffer.
    int data = -1, cap = -1; // Variables of a growing one.
    int alias = 0;
};
struct Frame {
    const Function* f;
    const native::FunctionPlan* plan;
    int id = 0; // In Graph::frames.
    int function = 0;
    std::vector<Place> places{};
    std::map<int, Buffer> buffers{};
    Place result{};
    int exit = -1;
    const Frame* parent = nullptr;
};

struct Builder {
    const Info& info;
    const Program& p;
    Graph g{};
    std::vector<Type> vars{};
    struct State {
        int expected = 0;
        bool sealed = false;
        std::vector<std::pair<int, int>> incomplete{};
        std::unordered_map<int, int> defs{};
    };
    std::vector<State> state{};
    int current = 0;
    size_t emitted = 0, boxes = 0, outgoing = 0;
    int boxesNode = -1, outgoingNode = -1;
    int localBuffers = 0;
    const Frame* frame = nullptr;
    uint32_t site = 0;

    // Variables and SSA form.
    int variable(Type t) {
        vars.push_back(t);
        return int(vars.size()) - 1;
    }
    int block(int expected) {
        g.blocks.emplace_back();
        state.emplace_back().expected = expected;
        return int(g.blocks.size()) - 1;
    }
    void write(int var, int value) { state[current].defs[var] = value; }
    int read(int var) { return g.find(read(var, current)); }
    int phi(int var, int b) {
        Node n;
        n.code = Code::Phi;
        n.type = vars[var];
        n.block = b;
        const int v = g.add(std::move(n));
        g.blocks[b].phis.push_back(v);
        return v;
    }
    int read(int var, int b) {
        std::vector<int> path;
        int value;
        while (true) {
            auto& s = state[b];
            if (auto it = s.defs.find(var); it != s.defs.end()) {
                value = g.find(it->second);
                break;
            }
            if (!s.sealed) {
                value = phi(var, b);
                s.incomplete.push_back({var, value});
                s.defs[var] = value;
                break;
            }
            const auto& preds = g.blocks[b].preds;
            if (preds.empty()) {
                // Only a path that the verifier excludes gets here.
                value = constant(0, vars[var], b);
                s.defs[var] = value;
                break;
            }
            if (preds.size() == 1) {
                path.push_back(b);
                b = preds[0];
                continue;
            }
            value = phi(var, b);
            s.defs[var] = value;
            value = complete(var, value, b);
            state[b].defs[var] = value;
            break;
        }
        for (int step : path)
            state[step].defs[var] = value;
        return value;
    }
    int complete(int var, int v, int b) {
        const auto preds = g.blocks[b].preds;
        std::vector<int> args;
        for (int pred : preds)
            args.push_back(read(var, pred));
        g[v].args = std::move(args);
        return simplify(v);
    }
    int simplify(int v) {
        int same = -1;
        for (int arg : g[v].args) {
            arg = g.find(arg);
            if (arg == v || arg == same) continue;
            if (same >= 0) return v;
            same = arg;
        }
        if (same < 0) return v;
        g.forward[v] = same;
        return same;
    }
    void seal(int b) {
        auto& s = state[b];
        s.sealed = true;
        auto incomplete = std::move(s.incomplete);
        for (auto [var, v] : incomplete)
            if (g.find(v) == v) complete(var, v, b);
    }
    void settle(int b) {
        if (!state[b].sealed && int(g.blocks[b].preds.size()) == state[b].expected) seal(b);
    }
    void edge(int to) {
        g.blocks[current].succs.push_back(to);
        g.blocks[to].preds.push_back(current);
        settle(to);
    }
    void drop(int to) {
        --state[to].expected;
        settle(to);
    }

    // Instructions.
    int emit(Node n) {
        n.frame = frame ? frame->id : 0;
        n.site = site;
        n.block = current;
        const int v = g.add(std::move(n));
        g.blocks[current].nodes.push_back(v);
        return v;
    }
    int constant(int64_t bits, Type t, int b = -1) {
        Node n;
        n.code = Code::Const;
        n.type = t;
        n.imm = bits;
        n.block = b < 0 ? current : b;
        return g.add(std::move(n)); // Constants have no place in a block.
    }
    int integer(int64_t v) { return constant(v, Type::I); }
    int node(Code code, Type t, int a, int b = -1) {
        Node n;
        n.code = code;
        n.type = t;
        n.a = a;
        n.b = b;
        return emit(std::move(n));
    }
    int compare(Cond cond, int a, int b, bool negate = false) {
        Node n;
        n.code = Code::Compare;
        n.type = Type::I;
        n.cond = cond;
        n.negate = negate;
        n.a = a;
        n.b = b;
        return emit(std::move(n));
    }
    int load(Mem mem, Type t, int base, int64_t disp, int cls, int index = -1, int scale = 0) {
        Node n;
        n.code = Code::Load;
        n.type = t;
        n.mem = mem;
        n.a = base;
        n.b = index;
        n.scale = uint8_t(scale);
        n.imm = disp;
        n.alias = uint8_t(cls);
        return emit(std::move(n));
    }
    void store(Mem mem, int value, int base, int64_t disp, int cls, int index = -1, int scale = 0) {
        Node n;
        n.code = Code::Store;
        n.mem = mem;
        n.a = base;
        n.b = index;
        n.c = value;
        n.scale = uint8_t(scale);
        n.imm = disp;
        n.alias = uint8_t(cls);
        n.kills = alias::bit(cls);
        emit(std::move(n));
    }
    void check(Trap trap, Cond cond, int a, int b) {
        Node n;
        n.code = Code::Check;
        n.trap = trap;
        n.cond = cond;
        n.a = a;
        n.b = b;
        emit(std::move(n));
    }
    template <class F>
    int runtime(F* target, Type t, std::vector<int> args, bool throws, uint64_t kills = 0) {
        Node n;
        n.code = Code::Runtime;
        n.type = t;
        n.target = reinterpret_cast<const void*>(target);
        n.signature = signatureOf<F>();
        n.args = std::move(args);
        n.imm = throws;
        n.kills = kills;
        return emit(std::move(n));
    }
    int reference(int v, bool managed = true) {
        g[v].ref = managed;
        return v;
    }
    int stackAddress(int64_t offset) {
        Node n;
        n.code = Code::StackAddress;
        n.type = Type::I;
        n.imm = offset;
        return emit(std::move(n));
    }
    int contextArgument() { return -1; }

    Type type(const Frame& f, int r) const { return typeOf(tag(f, r)); }
    int tag(const Frame& f, int r) const { return r < 0 ? int(CV_VOID) : info.tags[f.function][r]; }
    int get(const Frame& f, int r) {
        const auto& place = f.places[r];
        if (place.kind != Place::Scalar) throw Unsupported{"record used as a value"};
        return read(place.var);
    }
    void set(const Frame& f, int r, int v) {
        if (r >= 0) write(f.places[r].var, v);
    }
    const std::vector<Slot>& members(int cls) const { return p.classes[cls].fields; }
    Type member(int cls, int k) const { return typeOf(int(tagFor(members(cls)[k].type))); }
    static bool aggregate(const Place& place) {
        return place.kind == Place::Record || place.kind == Place::Pointer;
    }
    std::vector<int> fieldsOf(const Place& place) {
        std::vector<int> values;
        for (int k = 0; k < int(members(place.cls).size()); ++k) {
            const Type t = member(place.cls, k);
            values.push_back(place.kind == Place::Record ? read(place.var + k)
                                                         : load(memOf(t), t, read(place.var), 8 * k,
                                                                pointerAlias(place, k)));
        }
        return values;
    }
    std::unordered_map<int, int> pointers{}; // Alias class of a pointer variable.
    int pointerAlias(const Place& place, int k) { return alias::local(pointers.at(place.var) + k); }
    void assign(const Place& place, const std::vector<int>& values) {
        for (int k = 0; k < int(values.size()); ++k) {
            if (place.kind == Place::Record)
                write(place.var + k, values[k]);
            else
                store(memOf(g[values[k]].type), values[k], read(place.var), 8 * k,
                      pointerAlias(place, k));
        }
    }

    void declare(Frame& f, int first) {
        const auto& fn = *f.f;
        const auto& plan = *f.plan;
        f.places.resize(fn.regs.size());
        for (int r = first; r < int(fn.regs.size()); ++r) {
            auto& place = f.places[r];
            if (size_t(r) < plan.layout.size() && plan.layout[r] >= 0) {
                place.cls = plan.layout[r];
                if (size_t(r) < plan.borrowed.size() && plan.borrowed[r]) {
                    place.kind = Place::Pointer;
                    place.var = variable(Type::I);
                    pointers[place.var] = 0;
                } else {
                    place.kind = Place::Record;
                    place.var = record(place.cls);
                }
            } else if (plan.array(r)) {
                place.kind = Place::Array;
                if (plan.arrays[r].root != r) continue;
                const auto& buffer = plan.arrays[r];
                auto& storage = f.buffers[r];
                storage.alias = localBuffers;
                localBuffers += buffer.recordId >= 0 ? int(members(buffer.recordId).size()) : 1;
                if (buffer.dynamic()) {
                    storage.data = variable(Type::I);
                    storage.cap = variable(Type::I);
                } else {
                    storage.offset = int(g.stack);
                    g.stack += buffer.length * stride(buffer);
                }
            } else {
                place.kind = Place::Scalar;
                place.var = variable(type(f, r));
            }
        }
        // A borrowed element points into the buffer that it was loaded from.
        for (auto& i : fn.code)
            if (i.op == Op::Load && f.places[i.a].kind == Place::Pointer && plan.array(i.b))
                pointers[f.places[i.a].var] = f.buffers.at(plan.arrays[i.b].root).alias;
        for (size_t pass = 0; pass < 4; ++pass)
            for (auto& i : fn.code)
                if (i.op == Op::Move && f.places[i.a].kind == Place::Pointer &&
                    f.places[i.b].kind == Place::Pointer)
                    pointers[f.places[i.a].var] = pointers[f.places[i.b].var];
    }
    int record(int cls) {
        const int base = int(vars.size());
        for (int k = 0; k < int(members(cls).size()); ++k)
            variable(member(cls, k));
        return base;
    }
    size_t stride(const native::Buffer& b) const {
        return b.recordId >= 0 ? members(b.recordId).size() * 8 : 8;
    }

    void body(Frame& f) {
        const auto* outer = frame;
        frame = &f;
        const Flow flow(*f.f, info);
        std::vector<int> map(flow.parts.size(), -1);
        for (int b : flow.order)
            map[b] = b == flow.order[0] && !flow.expected[b] ? current : block(flow.expected[b]);
        if (map[flow.order[0]] != current) {
            ++state[map[flow.order[0]]].expected;
            jump(map[flow.order[0]]);
        }
        for (int b : flow.order) {
            const auto& part = flow.parts[b];
            current = map[b];
            if (g.blocks[current].preds.empty() && b != flow.order[0]) {
                // Every way here was decided at compile time.
                state[current].sealed = true;
                for (int next : {part.yes, part.no})
                    if (next >= 0) drop(map[next]);
                continue;
            }
            for (int pc : part.code)
                instruction(f, pc);
            site = info.sites[f.function] + uint32_t(part.code.empty() ? 0 : part.code.back());
            if (part.stop) {
                Node n;
                n.code = Code::StopCheck;
                emit(std::move(n));
            }
            if (part.yes < 0) continue;
            if (part.condition < 0) {
                jump(map[part.yes]);
                continue;
            }
            const int condition = get(f, part.condition);
            int64_t known;
            if (g.constant(condition, known)) {
                jump(map[known ? part.yes : part.no]);
                drop(map[known ? part.no : part.yes]);
            } else if (part.yes == part.no) {
                drop(map[part.no]);
                jump(map[part.yes]);
            } else {
                branch(condition, map[part.yes], map[part.no]);
            }
        }
        frame = outer;
    }
    void jump(int to) {
        Node n;
        n.code = Code::Jump;
        emit(std::move(n));
        edge(to);
    }
    void branch(int condition, int yes, int no) {
        Node n;
        n.code = Code::Branch;
        n.a = condition;
        emit(std::move(n));
        edge(yes);
        edge(no);
    }

    int elementAddress(const Frame& f, int array, int index) {
        const auto& buffer = f.plan->arrays[array];
        const auto& storage = f.buffers.at(buffer.root);
        const int base = buffer.dynamic() ? read(storage.data) : stackAddress(storage.offset);
        int64_t k;
        const auto step = int64_t(stride(buffer));
        if (g.constant(index, k)) return node(Code::Add, Type::I, base, integer(k * step));
        return node(Code::Add, Type::I, base, node(Code::Mul, Type::I, index, integer(step)));
    }
    bool localArray(Frame& f, int pc) {
        const auto& i = f.f->code[pc];
        const auto& plan = *f.plan;
        if (i.op == Op::Move) return plan.array(i.a);
        if (i.op != Op::Array && i.op != Op::Length && i.op != Op::Load && i.op != Op::Store &&
            i.op != Op::Push)
            return false;
        const int reg = i.op == Op::Load || i.op == Op::Length ? i.b : i.a;
        if (!plan.array(reg)) return false;
        const auto& buffer = plan.arrays[reg];
        const auto& storage = f.buffers.at(buffer.root);
        const Type t =
            buffer.recordId < 0 ? typeOf(int(tagFor(element(f.f->regs[reg].type)))) : Type::None;
        const auto length = [&] {
            return buffer.dynamic() ? get(f, buffer.counter) : integer(int64_t(buffer.length));
        };
        const auto put = [&](int index, int source) {
            if (buffer.recordId < 0) {
                const int base =
                    buffer.dynamic() ? read(storage.data) : stackAddress(storage.offset);
                store(memOf(t), get(f, source), base, 0, alias::local(storage.alias), index, 3);
                return;
            }
            const auto values = fieldsOf(f.places[source]);
            const int address = elementAddress(f, reg, index);
            for (int k = 0; k < int(values.size()); ++k)
                store(memOf(g[values[k]].type), values[k], address, 8 * k,
                      alias::local(storage.alias + k));
        };
        switch (i.op) {
        case Op::Array:
            if (buffer.dynamic()) {
                write(storage.data, integer(0));
                write(storage.cap, integer(0));
            }
            for (int j = 0; j < int(i.args.size()); ++j)
                put(integer(j), i.args[j]);
            break;
        case Op::Length:
            set(f, i.a, length());
            break;
        case Op::Push: {
            const int index = get(f, buffer.counter);
            if (buffer.dynamic()) {
                const int full = compare(Cond::Eq, index, read(storage.cap));
                const int grow = block(1), done = block(2);
                branch(full, grow, done);
                current = grow;
                const int fresh =
                    reference(runtime(rook_jit_buffer, Type::I,
                                      {contextArgument(), read(storage.data), read(storage.cap),
                                       integer(int64_t(stride(buffer))), get(f, buffer.limit)},
                                      true, alias::bit(alias::boxes)));
                write(storage.data, fresh);
                write(storage.cap,
                      load(Mem::I64, Type::I, -1, offsetof(CvHot, capacity), alias::boxes));
                jump(done);
                current = done;
            }
            put(index, i.b);
            break;
        }
        default: {
            const int index = get(f, i.op == Op::Load ? i.c : i.b);
            if (!plan.safe(size_t(pc))) check(Trap::Bounds, Cond::Below, index, length());
            if (i.op == Op::Store) {
                put(index, i.c);
                break;
            }
            const auto& to = f.places[i.a];
            if (buffer.recordId < 0) {
                const int base =
                    buffer.dynamic() ? read(storage.data) : stackAddress(storage.offset);
                set(f, i.a, load(memOf(t), t, base, 0, alias::local(storage.alias), index, 3));
                break;
            }
            const int address = elementAddress(f, reg, index);
            if (to.kind == Place::Pointer) {
                write(to.var, address);
                break;
            }
            for (int k = 0; k < int(members(to.cls).size()); ++k) {
                const Type m = member(to.cls, k);
                write(to.var + k,
                      load(memOf(m), m, address, 8 * k, alias::local(storage.alias + k)));
            }
        }
        }
        return true;
    }

    // Managed objects.
    int allocate(int64_t bytes, int64_t header) {
        Node n;
        n.code = Code::New;
        n.type = Type::I;
        n.imm = bytes;
        const int v = emit(std::move(n));
        store(Mem::I64, integer(header), v, 0, alias::constant);
        g.nodes.back().kills = 0; // Nothing has read this object.
        return v;
    }
    Mem elementMem(const Frame& f, int array) const {
        const int t = int(tagFor(element(f.f->regs[array].type)));
        return t == CV_FLOAT32 ? Mem::S
               : t == CV_FLOAT ? Mem::D
               : t == CV_BOOL  ? Mem::U8
                               : Mem::I64;
    }
    Mem loadMem(const Frame& f, int array) const {
        return managed(int(tagFor(element(f.f->regs[array].type)))) ? pointer
                                                                    : elementMem(f, array);
    }
    // Keep references apart from numbers of the same size.
    int elementAlias(const Frame& f, int array) const {
        const int t = int(tagFor(element(f.f->regs[array].type)));
        return alias::elements + int(managed(t) ? Mem::I32 : elementMem(f, array));
    }
    static int shift(Mem m) { return m == Mem::S ? 2 : m == Mem::U8 ? 0 : 3; }
    int lengthOf(int array) {
        return load(Mem::I64, Type::I, array, offsetof(CvArray, length), alias::shape);
    }
    int dataOf(int array) {
        return load(pointer, Type::I, array, offsetof(CvArray, data), alias::shape);
    }

    // A BytesCell holds the address of its data, and then the end or the size.
    int sizeOf(int bytes, int data) {
        static const bool sized = [] {
            const std::vector<uint8_t> one(1);
            uintptr_t words[2];
            std::memcpy(words, static_cast<const void*>(&one), sizeof words);
            return words[1] == 1;
        }();
        const int second = load(pointer, Type::I, bytes, 8 + sizeof(void*), alias::shape);
        return sized ? second : node(Code::Sub, Type::I, second, data);
    }
    bool lowerNew(Frame& f, const Ins& i) {
        std::vector<int> values;
        if (i.op == Op::New && aggregate(f.places[i.a])) {
            for (int r : i.args)
                values.push_back(get(f, r));
            assign(f.places[i.a], values);
            return true;
        }
        for (int r : i.args)
            values.push_back(get(f, r));
        const auto& cls = p.classes[i.imm];
        int object, first = 0;
        if (i.op == Op::New) {
            CvHeader head{CV_OBJECT_CELL, 0, 0, 0, int32_t(i.imm)};
            object = allocate(int64_t(sizeof(CvHeader)) + int64_t(info.reserve[i.imm]) * 8,
                              std::bit_cast<int64_t>(head));
        } else {
            object = get(f, i.b);
            const int cell =
                load(Mem::I32, Type::I, object, offsetof(CvHeader, cls), alias::constant);
            check(Trap::Layout, Cond::Eq, cell, integer(cls.base));
            // Keep the mark, which a block that is not swept yet needs.
            store(Mem::I32, integer(i.imm), object, offsetof(CvHeader, cls), alias::constant);
            first = int(cls.fields.size() - i.args.size());
        }
        for (int k = 0; k < int(values.size()); ++k)
            store(memOf(g[values[k]].type), values[k], object, 8 + 8 * (first + k),
                  alias::field(first + k));
        set(f, i.a, object);
        return true;
    }

    // Calls.
    static constexpr size_t inlineBudget = 1500;
    // Bodies of a recursive function inside each other, to call less.
    int copiesOf(int function) const {
        const auto& code = p.functions[function].code;
        const auto& targets = info.plan.general(function).targets;
        size_t calls = 0;
        for (size_t pc = 0; pc < code.size(); ++pc)
            calls +=
                code[pc].op == Op::Call ? int(code[pc].imm) == function : targets[pc] == function;
        if (!calls || calls > 4) return 0;
        size_t total = 1, bodies = 1;
        for (int depth = 0;; ++depth) {
            bodies *= calls;
            total += bodies;
            if (depth == unrolling || total * code.size() > recursionBudget) return depth;
        }
    }
    static constexpr int unrolling = 4;
    static constexpr size_t recursionBudget = 1000;
    bool worthInlining(const Frame& f, int target, bool kernel) const {
        const auto& fn = p.functions[target];
        if (info.isolate || fn.code.empty() || taskMethod(fn) || fn.regs.size() > 256) return false;
        if (g.frames[f.id].depth >= 8 || emitted + fn.code.size() > inlineBudget) return false;
        int copies = 0;
        bool alone = true;
        for (const Frame* at = &f; at; at = at->parent) {
            copies += at->function == target;
            alone = alone && at->function == target;
        }
        if (copies) return alone && copies <= copiesOf(target);
        if (kernel) return fn.code.size() <= 128;
        if (fn.code.size() > 32) return false;
        // A loop outweighs its call.
        for (size_t pc = 0; pc < fn.code.size(); ++pc)
            if ((fn.code[pc].op == Op::Jump || fn.code[pc].op == Op::Unless) &&
                size_t(fn.code[pc].imm) <= pc)
                return false;
        return true;
    }
    void call(Frame& f, int pc) {
        const auto& i = f.f->code[pc];
        const int target = info.isolate && i.op != Op::Call ? -1 : f.plan->targets[pc];
        bool records = i.a >= 0 && aggregate(f.places[i.a]);
        for (int r : i.args)
            records |= aggregate(f.places[r]);
        if (target < 0) {
            Node n;
            n.code = i.op == Op::Virtual ? Code::CallVirtual : Code::CallInterface;
            n.type = type(f, i.a);
            n.imm = i.op == Op::Virtual ? i.imm : info.selectors[i.imm];
            for (int r : i.args)
                n.args.push_back(get(f, r));
            n.kills = alias::heap | alias::bit(alias::constant);
            n.ref = managed(tag(f, i.a));
            const int v = emit(std::move(n));
            if (n.type != Type::None || i.a >= 0) set(f, i.a, v);
            return;
        }
        const auto& fn = p.functions[target];
        const bool kernel = info.plan.functions[target].kernel;
        const bool native = records || (kernel && info.plan.managed[target].targets.empty());
        const auto& plan = native ? info.plan.functions[target] : info.plan.general(target);
        if (worthInlining(f, target, native && kernel)) {
            inlined(f, i, target, plan);
            return;
        }
        Node n;
        n.code = Code::Call;
        n.imm = target;
        n.kills = info.kills[target];
        if (!records) {
            n.type = type(f, i.a);
            n.ref = managed(tag(f, i.a));
            for (int r : i.args)
                n.args.push_back(get(f, r));
            const int v = emit(std::move(n));
            set(f, i.a, v);
            return;
        }
        // Records travel in memory of the caller.
        g.kernels.push_back(target);
        g.headroom =
            std::max(g.headroom, g.frames[f.id].depth + int(info.plan.functions[target].frames));
        n.imm += int64_t(p.functions.size());
        n.kills |= alias::bit(alias::outgoing);
        size_t used = 0;
        std::vector<std::pair<int, size_t>> back;
        for (int r : i.args) {
            if (!aggregate(f.places[r])) {
                n.args.push_back(get(f, r));
                continue;
            }
            for (auto& [other, _] : back)
                if (f.places[other].var == f.places[r].var) throw Unsupported{"aliased records"};
            const auto values = fieldsOf(f.places[r]);
            const int address = outgoingAddress(used);
            for (int k = 0; k < int(values.size()); ++k)
                store(memOf(g[values[k]].type), values[k], address, 8 * k, alias::outgoing);
            n.args.push_back(address);
            back.push_back({r, used});
            used += values.size() * 8;
        }
        const bool aggregated = i.a >= 0 && aggregate(f.places[i.a]);
        const size_t output = used;
        if (aggregated) {
            n.args.push_back(outgoingAddress(used));
            used += members(f.places[i.a].cls).size() * 8;
        } else {
            n.type = type(f, i.a);
            n.ref = managed(tag(f, i.a));
        }
        outgoing = std::max(outgoing, used);
        const int v = emit(std::move(n));
        auto fetch = [&](int r, size_t offset) {
            const auto& place = f.places[r];
            std::vector<int> values;
            const int address = outgoingAddress(offset);
            for (int k = 0; k < int(members(place.cls).size()); ++k) {
                const Type t = member(place.cls, k);
                values.push_back(load(memOf(t), t, address, 8 * k, alias::outgoing));
            }
            assign(place, values);
        };
        for (size_t j = 0; j < back.size(); ++j)
            if (writesRecord(fn)) fetch(back[j].first, back[j].second);
        if (aggregated)
            fetch(i.a, output);
        else
            set(f, i.a, v);
    }
    static bool writesRecord(const Function& f) {
        // A kernel can also pass its parameter on to another kernel.
        return std::ranges::any_of(f.code, [](const Ins& i) {
            return i.op == Op::Set || i.op == Op::Call || i.op == Op::Virtual ||
                   i.op == Op::Dispatch;
        });
    }
    int outgoingAddress(size_t offset) {
        const int v = stackAddress(int64_t(offset));
        g[v].c = 1; // Relative to the argument area, whose place is known at the end.
        return v;
    }
    int boxAddress() {
        const int v = stackAddress(0);
        g[v].c = 2;
        return v;
    }
    void inlined(Frame& f, const Ins& i, int target, const native::FunctionPlan& plan) {
        const auto& fn = p.functions[target];
        emitted += fn.code.size();
        g.frames.push_back({f.id, g.frames[f.id].depth + 1, site});
        g.headroom = std::max(g.headroom, g.frames.back().depth);
        Frame callee{&fn, &plan, int(g.frames.size()) - 1, target};
        callee.parent = &f;
        callee.places.resize(fn.regs.size());
        std::vector<int> values;
        for (int j = 0; j < fn.params; ++j)
            values.push_back(aggregate(f.places[i.args[j]]) ? -1 : get(f, i.args[j]));
        declare(callee, fn.params);
        for (int j = 0; j < fn.params; ++j) {
            if (values[j] < 0) {
                callee.places[j] = f.places[i.args[j]];
                continue;
            }
            callee.places[j] = {Place::Scalar, variable(type(callee, j)), -1};
            write(callee.places[j].var, values[j]);
        }
        if (i.a >= 0) {
            if (aggregate(f.places[i.a]))
                callee.result = {Place::Record, record(f.places[i.a].cls), f.places[i.a].cls};
            else
                callee.result = {Place::Scalar, variable(type(f, i.a)), -1};
        }
        callee.exit = block(INT32_MAX);
        const auto saved = site;
        body(callee);
        current = callee.exit;
        state[current].expected = int(g.blocks[current].preds.size());
        if (!state[current].expected) throw Unsupported{"call that never returns"};
        seal(current);
        site = saved;
        frame = &f;
        if (i.a < 0) return;
        if (callee.result.kind == Place::Record)
            assign(f.places[i.a], fieldsOf(callee.result));
        else
            set(f, i.a, read(callee.result.var));
    }

    int box(const Frame& f, const std::vector<int>& registers) {
        boxes = std::max(boxes, registers.size() * sizeof(CvValue));
        std::vector<int> values;
        for (int r : registers)
            values.push_back(get(f, r));
        const int area = boxAddress();
        for (int j = 0; j < int(values.size()); ++j) {
            store(memOf(g[values[j]].type), values[j], area, 16 * j, alias::boxes);
            store(Mem::I32, integer(tag(f, registers[j])), area, 16 * j + 8, alias::boxes);
        }
        return area;
    }
    void unboxed(const Frame& f, int r, int bits) {
        if (r < 0) return;
        const Type t = type(f, r);
        reference(bits, managed(tag(f, r)));
        set(f, r, t == Type::I ? bits : node(Code::Bits, t, bits));
    }
    static uint64_t builtinKills(int id) {
        return (id >= CV_StdThreadCores && id <= CV_StdChannelClose) || id == CV_Present
                   ? alias::heap | alias::bit(alias::constant) | alias::bit(alias::boxes)
                   : alias::bit(alias::boxes);
    }
    void builtin(Frame& f, const Ins& i) {
        auto arg = [&](int j) { return get(f, i.args[j]); };
        auto unary = [&](Code code) { set(f, i.a, node(code, Type::D, arg(0))); };
        auto math = [&](double (*fn)(double)) {
            set(f, i.a, runtime(fn, Type::D, {arg(0)}, false));
        };
        auto math2 = [&](double (*fn)(double, double)) {
            set(f, i.a, runtime(fn, Type::D, {arg(0), arg(1)}, false));
        };
        switch (i.imm) {
        case CV_ToInt:
            set(f, i.a, node(Code::ToInt, Type::I, arg(0)));
            return;
        case CV_ToFloat:
            return unary(Code::IntToFloat);
        case CV_ToFloat32:
            set(f, i.a, node(Code::Narrow, Type::S, arg(0)));
            return;
        case CV_Sqrt:
            return unary(Code::FSqrt);
        case CV_Abs:
            return unary(Code::FAbs);
        case CV_Floor:
            return unary(Code::FFloor);
        case CV_Ceil:
            return unary(Code::FCeil);
        case CV_StdTrunc:
            return unary(Code::FTrunc);
        case CV_Min:
            set(f, i.a, node(Code::FMin, Type::D, arg(1), arg(0)));
            return;
        case CV_Max:
            set(f, i.a, node(Code::FMax, Type::D, arg(1), arg(0)));
            return;
        case CV_Clamp:
            check(Trap::Clamp, Cond::Le, arg(1), arg(2));
            set(f, i.a,
                node(Code::FMin, Type::D, arg(2), node(Code::FMax, Type::D, arg(1), arg(0))));
            return;
        case CV_Sin:
            return math(static_cast<double (*)(double)>(::sin));
        case CV_Cos:
            return math(static_cast<double (*)(double)>(::cos));
        case CV_StdTan:
            return math(static_cast<double (*)(double)>(::tan));
        case CV_StdAsin:
            return math(static_cast<double (*)(double)>(::asin));
        case CV_StdAcos:
            return math(static_cast<double (*)(double)>(::acos));
        case CV_StdAtan:
            return math(static_cast<double (*)(double)>(::atan));
        case CV_StdExp:
            return math(static_cast<double (*)(double)>(::exp));
        case CV_StdLog:
            return math(static_cast<double (*)(double)>(::log));
        case CV_StdLog2:
            return math(static_cast<double (*)(double)>(::log2));
        case CV_StdLog10:
            return math(static_cast<double (*)(double)>(::log10));
        case CV_StdRound:
            return math(static_cast<double (*)(double)>(::round));
        case CV_Atan2:
            return math2(static_cast<double (*)(double, double)>(::atan2));
        case CV_Pow:
            return math2(static_cast<double (*)(double, double)>(::pow));
        case CV_StdHypot:
            return math2(static_cast<double (*)(double, double)>(::hypot));
        case CV_StdFmod:
            return math2(static_cast<double (*)(double, double)>(::fmod));
        case CV_Collect:
            runtime(rook_jit_collect, Type::None, {contextArgument()}, true);
            return;
        case CV_Random:
            set(f, i.a,
                runtime(rook_jit_random, Type::D, {contextArgument()}, false,
                        alias::bit(alias::boxes)));
            return;
        case CV_StdBytesGet:
        case CV_StdBytesSet: {
            const int bytes = arg(0), index = arg(1);
            const int data = load(pointer, Type::I, bytes, 8, alias::shape);
            check(Trap::Bounds, Cond::Below, index, sizeOf(bytes, data));
            const int cls = alias::elements + int(Mem::U8);
            if (i.imm == CV_StdBytesGet) {
                set(f, i.a, load(Mem::U8, Type::I, data, 0, cls, index));
            } else {
                check(Trap::Byte, Cond::BelowEqual, arg(2), integer(255));
                store(Mem::U8, arg(2), data, 0, cls, index);
            }
            return;
        }
        default:
            break;
        }
        const int area = box(f, i.args);
        unboxed(f, i.a,
                runtime(rook_jit_builtin, Type::I, {contextArgument(), integer(i.imm), area}, true,
                        builtinKills(int(i.imm))));
    }

    void instruction(Frame& f, int pc) {
        const auto& i = f.f->code[pc];
        site = info.sites[f.function] + uint32_t(pc);
        if (localArray(f, pc)) return;
        auto binary = [&](Code code) {
            const int x = get(f, i.b), y = get(f, i.c);
            set(f, i.a, node(code, type(f, i.a), x, y));
        };
        auto relation = [&](Cond cond) {
            const int x = get(f, i.b), y = get(f, i.c);
            set(f, i.a, compare(cond, x, y));
        };
        switch (i.op) {
        case Op::Int:
        case Op::Bool:
        case Op::Float:
        case Op::Float32:
            set(f, i.a, constant(i.imm, type(f, i.a)));
            break;
        case Op::String: {
            const int table = load(pointer, Type::I, -1, offsetof(CvHot, strings), alias::constant);
            g[table].kills = 0;
            set(f, i.a,
                load(pointer, Type::I, table, i.imm * int64_t(sizeof(void*)), alias::constant));
            break;
        }
        case Op::Move:
            if (f.places[i.a].kind == Place::Pointer) {
                write(f.places[i.a].var, read(f.places[i.b].var));
            } else if (aggregate(f.places[i.a])) {
                assign(f.places[i.a], fieldsOf(f.places[i.b]));
            } else {
                set(f, i.a, get(f, i.b));
            }
            break;
        case Op::Widen:
            set(f, i.a, node(Code::IntToFloat, Type::D, get(f, i.b)));
            break;
        case Op::WidenF32:
            set(f, i.a, node(Code::Widen, Type::D, get(f, i.b)));
            break;
        case Op::AddI:
            binary(Code::Add);
            break;
        case Op::SubI:
            binary(Code::Sub);
            break;
        case Op::MulI:
            binary(Code::Mul);
            break;
        case Op::DivI:
        case Op::ModI: {
            const int x = get(f, i.b), y = get(f, i.c);
            check(i.op == Op::DivI ? Trap::Divide : Trap::Remainder, Cond::Ne, y, integer(0));
            set(f, i.a, node(i.op == Op::DivI ? Code::Div : Code::Mod, Type::I, x, y));
            break;
        }
        case Op::AndI:
            binary(Code::And);
            break;
        case Op::OrI:
            binary(Code::Or);
            break;
        case Op::XorI:
            binary(Code::Xor);
            break;
        case Op::ShlI:
        case Op::ShrI:
            if (!f.plan->safe(size_t(pc)))
                check(Trap::Shift, Cond::BelowEqual, get(f, i.c), integer(63));
            binary(i.op == Op::ShlI ? Code::Shl : Code::Sar);
            break;
        case Op::NegI:
            set(f, i.a, node(Code::Neg, Type::I, get(f, i.b)));
            break;
        case Op::AddF:
        case Op::AddF32:
            binary(Code::FAdd);
            break;
        case Op::SubF:
        case Op::SubF32:
            binary(Code::FSub);
            break;
        case Op::MulF:
        case Op::MulF32:
            binary(Code::FMul);
            break;
        case Op::DivF:
        case Op::DivF32: {
            const int x = get(f, i.b), y = get(f, i.c);
            check(Trap::Divide, Cond::Ne, y, constant(0, g[y].type));
            set(f, i.a, node(Code::FDiv, type(f, i.a), x, y));
            break;
        }
        case Op::NegF:
        case Op::NegF32:
            set(f, i.a, node(Code::FNeg, type(f, i.a), get(f, i.b)));
            break;
        case Op::Concat: {
            const int x = get(f, i.b), y = get(f, i.c);
            set(f, i.a,
                reference(runtime(rook_jit_join, Type::I, {contextArgument(), x, y}, true)));
            break;
        }
        case Op::Equal: {
            const int kind = tag(f, i.b);
            if (kind != tag(f, i.c))
                set(f, i.a, integer(0));
            else if (kind == CV_STRING || kind == CV_BYTES)
                set(f, i.a,
                    runtime(kind == CV_STRING ? rook_jit_same_text : rook_jit_same_bytes, Type::I,
                            {get(f, i.b), get(f, i.c)}, false));
            else
                relation(Cond::Eq);
            break;
        }
        case Op::LessI:
        case Op::LessF:
        case Op::LessF32:
            relation(Cond::Lt);
            break;
        case Op::LeI:
        case Op::LeF:
        case Op::LeF32:
            relation(Cond::Le);
            break;
        case Op::Not:
            set(f, i.a, compare(Cond::Eq, get(f, i.b), integer(0)));
            break;
        case Op::Return:
            leave(f, i);
            break;
        case Op::Get: {
            const auto& from = f.places[i.b];
            if (aggregate(from)) {
                if (from.kind == Place::Record)
                    set(f, i.a, read(from.var + int(i.imm)));
                else {
                    const Type t = member(from.cls, int(i.imm));
                    set(f, i.a,
                        load(memOf(t), t, read(from.var), 8 * i.imm,
                             pointerAlias(from, int(i.imm))));
                }
                break;
            }
            const Type t = type(f, i.a);
            set(f, i.a,
                load(managed(tag(f, i.a)) ? pointer : memOf(t), t, get(f, i.b), 8 + 8 * i.imm,
                     alias::field(int(i.imm))));
            break;
        }
        case Op::Set: {
            const auto& to = f.places[i.a];
            const int value = get(f, i.b);
            const Mem mem = memOf(type(f, i.b));
            if (to.kind == Place::Record)
                write(to.var + int(i.imm), value);
            else if (to.kind == Place::Pointer)
                store(mem, value, read(to.var), 8 * i.imm, pointerAlias(to, int(i.imm)));
            else
                store(mem, value, get(f, i.a), 8 + 8 * i.imm, alias::field(int(i.imm)));
            break;
        }
        case Op::Load: {
            const int array = get(f, i.b), index = get(f, i.c);
            check(Trap::Bounds, Cond::Below, index, lengthOf(array));
            const Mem mem = loadMem(f, i.b);
            set(f, i.a,
                load(mem, type(f, i.a), dataOf(array), 0, elementAlias(f, i.b), index, shift(mem)));
            break;
        }
        case Op::Store: {
            const int array = get(f, i.a), index = get(f, i.b), value = get(f, i.c);
            check(Trap::Bounds, Cond::Below, index, lengthOf(array));
            const Mem mem = elementMem(f, i.a);
            store(mem, value, dataOf(array), 0, elementAlias(f, i.a), index, shift(mem));
            break;
        }
        case Op::Length: {
            const int kind = tag(f, i.b), v = get(f, i.b);
            if (kind == CV_ARRAY)
                set(f, i.a, lengthOf(v));
            else if (kind == CV_STRING)
                set(f, i.a, runtime(rook_jit_length, Type::I, {contextArgument(), v}, true));
            else {
                set(f, i.a, sizeOf(v, load(pointer, Type::I, v, 8, alias::shape)));
            }
            break;
        }
        case Op::Push: {
            const int array = get(f, i.a), value = get(f, i.b), length = lengthOf(array);
            Node n;
            n.code = Code::Grow;
            n.a = array;
            n.b = length;
            n.imm = int(tagFor(element(f.f->regs[i.a].type)));
            n.kills = alias::bit(alias::shape);
            emit(std::move(n));
            const Mem mem = elementMem(f, i.a);
            store(mem, value, dataOf(array), 0, elementAlias(f, i.a), length, shift(mem));
            store(Mem::I64, node(Code::Add, Type::I, length, integer(1)), array,
                  offsetof(CvArray, length), alias::shape);
            break;
        }
        case Op::Pop: {
            const int array = get(f, i.b), length = lengthOf(array);
            check(Trap::Pop, Cond::Ne, length, integer(0));
            const int last = node(Code::Sub, Type::I, length, integer(1));
            store(Mem::I64, last, array, offsetof(CvArray, length), alias::shape);
            const Mem mem = loadMem(f, i.b);
            const int v =
                load(mem, type(f, i.a), dataOf(array), 0, elementAlias(f, i.b), last, shift(mem));
            set(f, i.a, v);
            break;
        }
        case Op::Remove:
            runtime(rook_jit_remove, Type::None, {contextArgument(), get(f, i.a), get(f, i.b)},
                    true, alias::bit(alias::shape) | alias::bit(elementAlias(f, i.a)));
            break;
        case Op::Clear:
            store(Mem::I64, integer(0), get(f, i.a), offsetof(CvArray, length), alias::shape);
            break;
        case Op::Array: {
            std::vector<int> values;
            for (int r : i.args)
                values.push_back(get(f, r));
            const int array = reference(
                runtime(rook_jit_array, Type::I,
                        {contextArgument(), integer(int(tagFor(element(f.f->regs[i.a].type)))),
                         integer(int64_t(values.size()))},
                        true));
            if (!values.empty()) {
                const int data = dataOf(array);
                const Mem mem = elementMem(f, i.a);
                for (int j = 0; j < int(values.size()); ++j)
                    store(mem, values[j], data, int64_t(j) << shift(mem), elementAlias(f, i.a));
            }
            set(f, i.a, array);
            break;
        }
        case Op::New:
        case Op::Extend:
            lowerNew(f, i);
            break;
        case Op::Call:
        case Op::Virtual:
        case Op::Dispatch:
            call(f, pc);
            break;
        case Op::Builtin:
            builtin(f, i);
            break;
        case Op::External: {
            const int area = box(f, i.args);
            const bool objects =
                std::ranges::any_of(i.args, [&](int r) { return managed(tag(f, r)); });
            unboxed(f, i.a,
                    runtime(rook_jit_external, Type::I,
                            {contextArgument(), integer(i.imm * 2 + objects), area}, true,
                            alias::heap | alias::bit(alias::boxes)));
            break;
        }
        default:
            throw Unsupported{"unknown instruction"};
        }
    }
    void leave(Frame& f, const Ins& i) {
        if (f.exit >= 0) {
            if (i.a >= 0) {
                if (f.result.kind == Place::Record)
                    assign(f.result, fieldsOf(f.places[i.a]));
                else if (f.result.kind == Place::Scalar)
                    write(f.result.var, get(f, i.a));
            }
            jump(f.exit);
            return;
        }
        Node n;
        n.code = Code::Return;
        if (g.kernel) {
            for (int j = 0; j < f.f->params; ++j)
                if (incoming[j] >= 0 && writesRecord(*f.f)) {
                    const auto values = fieldsOf(f.places[j]);
                    for (int k = 0; k < int(values.size()); ++k)
                        store(memOf(g[values[k]].type), values[k], incoming[j], 8 * k,
                              alias::outgoing);
                }
            if (output >= 0) {
                const auto values = fieldsOf(f.places[i.a]);
                for (int k = 0; k < int(values.size()); ++k)
                    store(memOf(g[values[k]].type), values[k], output, 8 * k, alias::outgoing);
                emit(std::move(n));
                return;
            }
        }
        if (i.a >= 0) n.a = get(f, i.a);
        emit(std::move(n));
    }
    std::vector<int> incoming{};
    int output = -1;

    void run(int function, bool kernel) {
        const auto& fn = p.functions[function];
        if (fn.code.size() > 20000) throw Unsupported{"function too large"};
        g.function = function;
        g.kernel = kernel;
        current = block(0);
        state[0].sealed = true;
        Frame top{&fn, kernel ? &info.plan.functions[function] : &info.plan.general(function), 0,
                  function};
        frame = &top;
        site = info.sites[function];
        declare(top, 0);
        auto parameter = [&](Type t, bool ref = false) {
            Node n;
            n.code = Code::Param;
            n.type = t;
            n.ref = ref;
            n.imm = int64_t(g.params.size());
            g.params.push_back(t);
            return emit(std::move(n));
        };
        incoming.assign(size_t(fn.params), -1);
        std::vector<int> values;
        for (int j = 0; j < fn.params; ++j) {
            const bool pointer = kernel && aggregate(top.places[j]);
            values.push_back(pointer ? parameter(Type::I)
                                     : parameter(type(top, j), managed(tag(top, j))));
            if (pointer) incoming[j] = values.back();
        }
        const int result = fn.result == "Void" ? int(CV_VOID) : int(tagFor(fn.result));
        if (kernel && managed(result))
            output = parameter(Type::I);
        else
            g.result = typeOf(result);
        for (int j = 0; j < fn.params; ++j) {
            if (incoming[j] < 0) {
                write(top.places[j].var, values[j]);
                continue;
            }
            const auto& place = top.places[j];
            for (int k = 0; k < int(members(place.cls).size()); ++k) {
                const Type t = member(place.cls, k);
                write(place.var + k, load(memOf(t), t, values[j], 8 * k, alias::outgoing));
            }
        }
        if (taskMethod(fn)) {
            g.task = true;
            Node n;
            n.code = Code::Store;
            n.mem = pointer;
            n.a = -2; // The call record.
            n.c = values[0];
            n.imm = offsetof(CvCall, self);
            n.alias = alias::boxes;
            n.kills = alias::bit(alias::boxes);
            emit(std::move(n));
        }
        body(top);
        // Lay out the areas whose size is known now.
        const size_t outgoingAt = g.stack, boxesAt = outgoingAt + outgoing;
        g.stack = boxesAt + boxes;
        for (auto& n : g.nodes)
            if (n.code == Code::StackAddress) {
                if (n.c == 1) n.imm += int64_t(outgoingAt);
                if (n.c == 2) n.imm += int64_t(boxesAt);
                n.c = -1;
            }
    }
};
uint64_t direct(const Program& p, int id) {
    uint64_t kills = 0;
    const auto& f = p.functions[id];
    auto element = [&](int r) {
        const int t = int(tagFor(rook::element(f.regs[r].type)));
        const Mem m = managed(t)        ? Mem::I32
                      : t == CV_FLOAT   ? Mem::D
                      : t == CV_FLOAT32 ? Mem::S
                      : t == CV_BOOL    ? Mem::U8
                                        : Mem::I64;
        return alias::bit(alias::elements + int(m));
    };
    for (auto& i : f.code)
        switch (i.op) {
        case Op::Set:
            kills |= alias::bit(alias::field(int(i.imm)));
            break;
        case Op::Store:
            kills |= element(i.a);
            break;
        case Op::Push:
        case Op::Remove:
            kills |= element(i.a) | alias::bit(alias::shape);
            break;
        case Op::Pop:
        case Op::Clear:
            kills |= alias::bit(alias::shape);
            break;
        case Op::Extend:
            // Fields of an object under construction can already be visible.
            kills |= alias::heap | alias::bit(alias::constant);
            break;
        case Op::Builtin:
            kills |= Builder::builtinKills(int(i.imm));
            if (i.imm == CV_StdBytesSet) kills |= alias::bit(alias::elements + int(Mem::U8));
            break;
        case Op::External:
        case Op::Virtual:
        case Op::Dispatch:
            kills |= alias::heap | alias::bit(alias::constant);
            break;
        default:
            break;
        }
    return kills;
}
} // namespace

Info::Info(const Program& program, std::vector<uint32_t> first, bool isolate)
    : p(program), plan(program, isolate), sites(std::move(first)),
      reserve(program.reservedFields()), kills(program.functions.size()),
      selectors(program.functions.size(), -1), isolate(isolate) {
    for (auto& f : p.functions) {
        auto& row = tags.emplace_back();
        for (auto& r : f.regs)
            row.push_back(uint8_t(tagFor(r.type)));
    }
    for (auto& f : p.externals)
        externals.push_back(f.result == "Void" ? CV_VOID : tagFor(f.result));
    std::vector<std::vector<int>> callers(p.functions.size());
    std::vector<int> work;
    for (int id = 0; id < int(p.functions.size()); ++id) {
        const auto& f = p.functions[id];
        if (f.code.empty()) selectors[id] = selectorCount++;
        kills[id] = isolate ? alias::heap | alias::bit(alias::constant) : direct(p, id);
        for (size_t pc = 0; pc < f.code.size(); ++pc) {
            const auto op = f.code[pc].op;
            if (op != Op::Call && op != Op::Virtual && op != Op::Dispatch) continue;
            if (const int target = plan.functions[id].targets[pc]; target >= 0)
                callers[target].push_back(id);
        }
        work.push_back(id);
    }
    while (!work.empty()) {
        const int id = work.back();
        work.pop_back();
        for (int caller : callers[id])
            if ((kills[caller] | kills[id]) != kills[caller]) {
                kills[caller] |= kills[id];
                work.push_back(caller);
            }
    }
}
Graph build(const Info& info, int function, bool kernel) {
    Builder b{info, info.p};
    b.run(function, kernel);
    return std::move(b.g);
}
} // namespace rook::jit
#endif
