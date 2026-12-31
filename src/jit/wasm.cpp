#include "engine.hpp"
#include "machine.hpp"

#ifdef CASTLE_WASM
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <emscripten.h>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>

// Runs the program as a WebAssembly module that shares the memory of the virtual machine.
// Exceptions pass through the module by themselves. References that a collection has to see
// are written to frames in memory, because it cannot read the locals of a function.
// clang-format off
EM_JS_DEPS(castle_jit, "$wasmTable,$wasmMemory");
EM_JS(int, castleJitInstall, (const uint8_t* code, int size, const int32_t* targets, int count), {
    const rook = {memory : wasmMemory};
    for (let i = 0; i < count; ++i)
        rook[i] = wasmTable.get(HEAP32[(targets >> 2) + i]);
    try {
        const module = new WebAssembly.Module(HEAPU8.slice(code, code + size));
        const instance = new WebAssembly.Instance(module, {rook});
        // A worker can load several runtimes. A slot belongs to just one table.
        const free = wasmTable.__castleJitSlots ||= [];
        const at = free.pop() ?? wasmTable.grow(1);
        wasmTable.set(at, instance.exports.enter);
        return at;
    } catch (error) {
        console.warn('Rook runs in the interpreter:', error);
        return 0;
    }
});
// Keeps the state of Asyncify in memory. It is zero unless a pause saves or restores the stack.
EM_JS(void, castleJitWatch, (int* target), {
    if (typeof Asyncify === 'undefined') return;
    let state = Asyncify.state;
    Object.defineProperty(Asyncify, 'state', {
        get() { return state; },
        set(next) { HEAP32[target >> 2] = state = next; }
    });
});
EM_JS(void, castleJitRemove, (int at), {
    wasmTable.set(at, null);
    wasmTable.__castleJitSlots.push(at);
});
// clang-format on

namespace rook::jit {
namespace {
// Each call record comes with room for a small frame, and large ones share the rest.
constexpr int64_t smallFrame = 256;
constexpr size_t largeFrames = 512 * 1024;
// Browsers never switch a running function to its optimized version. After this many turns, a
// loop goes on in a function of its own, which returns from time to time and is called again.
constexpr int patience = 1000;
constexpr size_t loopState = 4096; // The result, the number of turns, and the local variables.
constexpr int loopBase = 1 << 28;  // Functions with loops are numbered from here at first.
int unwinding = 0;                 // What Asyncify does with the stack.
enum : uint8_t { i32 = 0x7f, i64 = 0x7e, f32 = 0x7d, f64 = 0x7c, none = 0x40 };
namespace op {
enum : uint8_t {
    unreachable = 0x00,
    block = 0x02,
    loop = 0x03,
    if_ = 0x04,
    else_ = 0x05,
    end = 0x0b,
    br = 0x0c,
    brIf = 0x0d,
    return_ = 0x0f,
    call = 0x10,
    callIndirect = 0x11,
    drop = 0x1a,
    select = 0x1b,
    get = 0x20,
    set = 0x21,
    tee = 0x22,
    load32 = 0x28,
    load64 = 0x29,
    loadF32 = 0x2a,
    loadF64 = 0x2b,
    load64u8 = 0x31,
    load64s32 = 0x34,
    store32 = 0x36,
    store64 = 0x37,
    storeF32 = 0x38,
    storeF64 = 0x39,
    store64as8 = 0x3c,
    store64as32 = 0x3e,
    const32 = 0x41,
    const64 = 0x42,
    constF32 = 0x43,
    constF64 = 0x44,
    eqz32 = 0x45,
    eq32 = 0x46,
    ne32 = 0x47,
    geu32 = 0x4f,
    ltu32 = 0x49,
    gtu32 = 0x4b,
    eqz64 = 0x50,
    eq64 = 0x51,
    ne64 = 0x52,
    lts64 = 0x53,
    eqF32 = 0x5b,
    eqF64 = 0x61,
    ltF64 = 0x63,
    add32 = 0x6a,
    sub32 = 0x6b,
    mul32 = 0x6c,
    divu32 = 0x6e,
    remu32 = 0x70,
    and32 = 0x71,
    or32 = 0x72,
    xor32 = 0x73,
    shl32 = 0x74,
    add64 = 0x7c,
    sub64 = 0x7d,
    mul64 = 0x7e,
    divs64 = 0x7f,
    rems64 = 0x81,
    and64 = 0x83,
    or64 = 0x84,
    xor64 = 0x85,
    shl64 = 0x86,
    shrs64 = 0x87,
    shru64 = 0x88,
    absF32 = 0x8b,
    absF64 = 0x99,
    wrap = 0xa7,
    extendS = 0xac,
    extendU = 0xad,
    truncF64 = 0xb0,
    convertF64 = 0xb9,
    demote = 0xb6,
    promote = 0xbb,
    bitsOfF32 = 0xbc,
    bitsOfF64 = 0xbd,
    f32OfBits = 0xbe,
    f64OfBits = 0xbf
};
}

using Bytes = std::vector<uint8_t>;
void unsignedLeb(Bytes& out, uint64_t v) {
    do {
        const auto low = uint8_t(v & 0x7f);
        v >>= 7;
        out.push_back(v ? low | 0x80 : low);
    } while (v);
}
void signedLeb(Bytes& out, int64_t v) {
    while (true) {
        const auto low = uint8_t(v & 0x7f);
        v >>= 7;
        if ((!v && !(low & 0x40)) || (v == -1 && (low & 0x40))) return out.push_back(low);
        out.push_back(low | 0x80);
    }
}
// A number whose width does not depend on its value, to fill in later.
void patchLeb(uint8_t* at, uint32_t v) {
    for (int i = 0; i < 5; ++i)
        at[i] = uint8_t((v >> (7 * i) & 0x7f) | (i < 4 ? 0x80 : 0));
}
uint8_t valueType(Type t) {
    return t == Type::D ? f64 : t == Type::S ? f32 : i64;
}
uint8_t valueType(char c) {
    return c == 'i' ? i32 : c == 'l' ? i64 : c == 'd' ? f64 : f32;
}

// What can pause the page, when it takes the functions of the program to do so.
struct Pauses {
    std::vector<bool> functions, externals;
    std::set<int64_t> virtuals, selectors;
    static bool builtin(int64_t id) {
        return id == CV_Present || id == CV_StdSleepMillis || id == CV_StdTaskIdle;
    }
};
struct Module {
    std::map<Bytes, int> types{};
    std::map<const void*, int> imports{};
    std::vector<std::pair<const void*, int>> imported{}; // Target and type.
    std::vector<int> numbers;                            // Of functions by index, or -1.
    std::vector<int64_t> wanted{};                       // In the order of their numbers.

    int type(const std::string& parameters, char result) {
        Bytes key{0x60};
        unsignedLeb(key, parameters.size());
        for (char c : parameters)
            key.push_back(valueType(c));
        key.push_back(result ? 1 : 0);
        if (result) key.push_back(valueType(result));
        return types.emplace(std::move(key), int(types.size())).first->second;
    }
    int import(const void* target, const char* signature) {
        auto [it, fresh] = imports.emplace(target, int(imported.size()));
        if (fresh)
            imported.push_back({target, type(signature + 1, *signature == 'v' ? 0 : *signature)});
        return it->second;
    }
    int number(int64_t index) {
        auto& n = numbers[size_t(index)];
        if (n < 0) {
            n = int(wanted.size());
            wanted.push_back(index);
        }
        return n;
    }
};
struct Body {
    Bytes code{};
    struct Fixup {
        size_t at;
        int target;
        bool import;
    };
    std::vector<Fixup> fixups{};
    std::vector<uint32_t> unlikely{}; // Offsets of branches into slow paths.
    std::vector<uint8_t> locals{};    // Types, without the parameters.

    void byte(int v) { code.push_back(uint8_t(v)); }
    void number(uint64_t v) { unsignedLeb(code, v); }
    void op(uint8_t o) { code.push_back(o); }
    void op(uint8_t o, uint64_t operand) {
        op(o);
        number(operand);
    }
    void constant32(int32_t v) {
        op(op::const32);
        signedLeb(code, v);
    }
    void constant64(int64_t v) {
        op(op::const64);
        signedLeb(code, v);
    }
    void memory(uint8_t o, int alignment, uint64_t offset) {
        op(o);
        number(uint64_t(alignment));
        number(offset);
    }
    void call(int target, bool import) {
        op(op::call);
        fixups.push_back({code.size(), target, import});
        code.resize(code.size() + 5);
    }
    void offset32(int64_t v) {
        if (!v) return;
        constant32(int32_t(v));
        op(op::add32);
    }
    void rarely(uint8_t type = none) {
        unlikely.push_back(uint32_t(code.size()));
        op(op::if_);
        byte(type);
    }
};

struct Generator {
    Graph& g;
    Module& m;
    const Info& info;
    const uint32_t* classes;
    const uint32_t* interfaces;
    Body b{};

    enum Kind : uint8_t { Number, Pointer, Reference }; // Both others are 32 bits wide.
    std::vector<Kind> kinds{};
    std::vector<int> uses{}, position{}, local{}, slot{};
    std::vector<bool> folded{}, early{}; // Computed at its use, saved where it is computed.
    std::vector<int> from{}, to{};       // The part of the function where a value is live.
    std::vector<int> starts{}, ends{};   // Positions of the blocks.
    struct Safepoint {
        int position, depth;
        bool call;
    };
    std::vector<Safepoint> safepoints{};
    std::vector<int> spilled{}; // References that are live across a safepoint.
    static constexpr int context = 0, record = 1, frame = 2, firstParam = 3;
    int64_t size = 0;
    int slots = 0;

    // Without JavaScript Promise Integration, a pause returns from all functions and calls them
    // again later. A function that a pause can leave keeps its local variables in its frame, and
    // goes on in a function that jumps to the same call.
    const Pauses* pauses = nullptr;
    int64_t suspended = 0;                  // Where the frame has room for the local variables.
    int held = 0;                           // Local variables for the result of a call, by type.
    std::vector<int> calls{};               // The blocks that start with such a call.
    std::vector<std::vector<int>> states{}; // Local variables that are live there.
    bool placed = false;      // Values have their local variables, and new ones need one as well.
    std::vector<bool> hubs{}; // Blocks that untangle() added after that.
    struct Resumed {
        int header, weight;     // How much patience a turn takes.
        std::vector<int> state; // Local variables that are live at its start.
        Graph rest;             // The function as seen from the loop.
    };
    std::vector<Resumed> resumed{};
    std::vector<Body> loops{};
    int turns = 0, base = 0; // Local variables.
    int current = -1;        // The loop that this function continues, if any.

    // Which numbers are addresses.
    void classify() {
        kinds.assign(g.nodes.size(), Number);
        const auto each = [&](auto visit) {
            for (int block : g.order) {
                for (int v : g.blocks[size_t(block)].phis)
                    visit(v);
                for (int v : g.blocks[size_t(block)].nodes)
                    visit(v);
            }
        };
        each([&](int v) {
            const auto& n = g[v];
            if (n.type != Type::I) return;
            if (n.ref || n.code == Code::New || (n.code == Code::Load && n.mem == Mem::P))
                kinds[size_t(v)] = Reference;
            else if (n.code == Code::StackAddress)
                kinds[size_t(v)] = Pointer;
        });
        for (bool changed = true; changed;) {
            changed = false;
            each([&](int v) {
                const auto& n = g[v];
                if (n.type != Type::I || n.ref) return;
                auto kind = kinds[size_t(v)];
                if (n.code == Code::Add)
                    kind = std::max({kind, kinds[size_t(n.a)], kinds[size_t(n.b)]});
                else if (n.code == Code::Sub && kinds[size_t(n.b)] == Number)
                    kind = std::max(kind, kinds[size_t(n.a)]);
                else if (n.code == Code::Phi)
                    for (int arg : n.args)
                        kind = std::max(kind, kinds[size_t(arg)]);
                if (kind == kinds[size_t(v)]) return;
                kinds[size_t(v)] = kind;
                changed = true;
            });
        }
    }
    static bool free(const Node& n) {
        return n.code == Code::Const || n.code == Code::StackAddress;
    }
    static bool collecting(const Node& n) { return n.code == Code::Runtime && n.imm; }
    static bool calling(const Node& n) {
        return n.code == Code::Call || n.code == Code::CallVirtual ||
               n.code == Code::CallInterface || collecting(n);
    }
    // Read more than once, or by a collection.
    bool repeats(const Node& user, int v) const {
        switch (user.code) {
        case Code::CallVirtual:
        case Code::CallInterface:
            return pauses && v == user.args[0]; // A pause repeats the call.
        case Code::ToInt:
        case Code::Div:
        case Code::Mod:
        case Code::FMin:
        case Code::FMax:
            return true;
        case Code::Grow:
            return v == user.a;
        case Code::Runtime:
            return collecting(user) && kinds[size_t(v)] == Reference;
        default:
            return false;
        }
    }
    // Keep values with one use on the operand stack.
    void fold() {
        const size_t count = g.nodes.size();
        uses.assign(count, 0);
        position.assign(count, -1);
        folded.assign(count, false);
        starts.assign(g.blocks.size(), 0);
        ends.assign(g.blocks.size(), 0);
        std::vector<int> user(count, -1), at(count, -1);
        int next = 0;
        for (int block : g.order) {
            const auto& list = g.blocks[size_t(block)];
            starts[size_t(block)] = next++;
            for (int v : list.nodes) {
                position[size_t(v)] = next++;
                Graph::operands(g[v], [&](int x) {
                    ++uses[size_t(x)];
                    user[size_t(x)] = v;
                });
            }
            ends[size_t(block)] = next - 1;
            for (int v : list.phis) {
                position[size_t(v)] = starts[size_t(block)];
                for (size_t k = 0; k < g[v].args.size(); ++k) {
                    const int x = g[v].args[k];
                    ++uses[size_t(x)];
                    user[size_t(x)] = -2;
                    at[size_t(x)] = list.preds[k];
                }
            }
        }
        for (int block : g.order) {
            const auto& nodes = g.blocks[size_t(block)].nodes;
            // How many instructions with effects come before an instruction.
            std::vector<int> effects(nodes.size() + 1);
            for (size_t i = 0; i < nodes.size(); ++i)
                effects[i + 1] = effects[i] + !pure(g[nodes[i]]);
            const int first = nodes.empty() ? 0 : position[size_t(nodes[0])];
            std::vector<int> root(nodes.size(), -1);
            for (size_t i = nodes.size(); i-- > 0;) {
                const int v = nodes[i];
                const auto& n = g[v];
                if (!pure(n) || n.code == Code::Param || uses[size_t(v)] != 1) continue;
                size_t target;
                if (user[size_t(v)] == -2) {
                    if (at[size_t(v)] != block) continue;
                    target = nodes.size() - 1;
                } else {
                    const int u = user[size_t(v)];
                    if (g[u].block != block || repeats(g[u], v)) continue;
                    target = size_t(position[size_t(u)] - first);
                    if (root[target] >= 0) target = size_t(root[target]);
                }
                if (n.code == Code::Load && effects[target] != effects[i]) continue;
                folded[size_t(v)] = true;
                root[i] = int(target);
            }
        }
    }
    template <class F> void leaves(int v, F visit) {
        if (v < 0 || free(g[v])) return;
        if (!folded[size_t(v)]) return visit(v);
        Graph::operands(g[v], [&](int x) { leaves(x, visit); });
    }
    void ranges() {
        const size_t count = g.nodes.size();
        from.assign(count, INT32_MAX);
        to.assign(count, -1);
        std::vector<int> seen(g.blocks.size(), -1);
        std::vector<std::vector<int>> users(count); // Blocks where a value is live at the end.
        const auto extend = [&](int v, int p) {
            from[size_t(v)] = std::min(from[size_t(v)], p);
            to[size_t(v)] = std::max(to[size_t(v)], p);
        };
        std::vector<std::vector<int>> entering(count);
        for (int block : g.order) {
            const auto& list = g.blocks[size_t(block)];
            for (int v : list.phis) {
                extend(v, starts[size_t(block)]);
                for (size_t k = 0; k < g[v].args.size(); ++k) {
                    const int pred = list.preds[k];
                    leaves(g[v].args[k], [&](int x) {
                        extend(x, ends[size_t(pred)]);
                        if (g[x].block != pred) entering[size_t(x)].push_back(pred);
                    });
                }
            }
            for (int v : list.nodes) {
                if (folded[size_t(v)]) continue;
                extend(v, position[size_t(v)]);
                Graph::operands(g[v], [&](int operand) {
                    leaves(operand, [&](int x) {
                        extend(x, position[size_t(v)]);
                        if (g[x].block != block) entering[size_t(x)].push_back(block);
                    });
                });
            }
        }
        for (size_t v = 0; v < count; ++v) {
            auto& work = entering[v];
            while (!work.empty()) {
                const int block = work.back();
                work.pop_back();
                if (seen[size_t(block)] == int(v)) continue;
                seen[size_t(block)] = int(v);
                extend(int(v), starts[size_t(block)]);
                for (int pred : g.blocks[size_t(block)].preds) {
                    if (g.blocks[size_t(pred)].order < 0) continue;
                    extend(int(v), ends[size_t(pred)]);
                    if (pred != g[int(v)].block) work.push_back(pred);
                }
            }
        }
    }
    uint8_t localType(int v) const {
        const Type t = g[v].type;
        return t == Type::I && kinds[size_t(v)] != Number ? uint8_t(i32) : valueType(t);
    }
    // Values that are never live at the same time share a place.
    template <class Class, class Fresh>
    void share(std::vector<int>& values, std::vector<int>& places, Class group, Fresh fresh) {
        std::ranges::sort(values, {}, [&](int v) { return from[size_t(v)]; });
        std::map<int, std::vector<std::pair<int, int>>> busy; // End and place, by group.
        for (int v : values) {
            auto& list = busy[group(v)];
            auto it = std::ranges::find_if(
                list, [&](auto& item) { return item.first <= from[size_t(v)]; });
            if (it == list.end()) it = list.insert(it, {0, fresh(v)});
            it->first = to[size_t(v)];
            places[size_t(v)] = it->second;
        }
    }
    void place() {
        const size_t count = g.nodes.size();
        local.assign(count, -1);
        slot.assign(count, -1);
        early.assign(count, false);
        std::vector<int> values, references;
        for (int block : g.order) {
            const auto& list = g.blocks[size_t(block)];
            for (int v : list.phis)
                values.push_back(v);
            for (int v : list.nodes) {
                const auto& n = g[v];
                if (n.code == Code::Param) {
                    if (kinds[size_t(v)] == Number)
                        local[size_t(v)] = firstParam + int(n.imm);
                    else
                        values.push_back(v);
                } else if (n.type != Type::None && !folded[size_t(v)] && !free(n) &&
                           (uses[size_t(v)] || n.code == Code::New)) {
                    values.push_back(v);
                }
                if (calling(n) || n.code == Code::New || n.code == Code::Grow)
                    safepoints.push_back({position[size_t(v)], list.depth, calling(n)});
            }
        }
        const int base = firstParam + int(g.params.size());
        for (int v : values)
            if (kinds[size_t(v)] == Reference) references.push_back(v);
        share(
            values, local, [&](int v) { return int(localType(v)); },
            [&](int v) {
                b.locals.push_back(localType(v));
                return base + int(b.locals.size()) - 1;
            });
        std::erase_if(references, [&](int v) {
            const int first = from[size_t(v)], last = to[size_t(v)];
            auto it = std::ranges::upper_bound(safepoints, first, {}, &Safepoint::position);
            int depth = -1;
            bool any = false;
            for (; it != safepoints.end() && it->position <= last; ++it) {
                if (it->position == last && !it->call) continue;
                any = true;
                if (it->call) depth = std::max(depth, it->depth);
            }
            early[size_t(v)] = g.blocks[size_t(g[v].block)].depth <= depth;
            return !any;
        });
        share(references, slot, [](int) { return 0; }, [&](int) { return slots++; });
        spilled = std::move(references);
        const int64_t buffers = int64_t(g.stack + 15) / 16 * 16;
        size = (buffers + 4 * slots + 15) / 16 * 16;
        // Many locals also take much of the stack of the browser, which ends without a warning.
        if (const auto places = int64_t(g.params.size() + b.locals.size()); places > 32)
            size = std::max(size, (places + 1) / 2 * 16);
        for (int v : spilled)
            slot[size_t(v)] = int(buffers) + 4 * slot[size_t(v)];
    }
    // Operands.
    bool narrow(int v) const { return g[v].type == Type::I && kinds[size_t(v)] != Number; }
    void push(int v) {
        const auto& n = g[v];
        if (n.code == Code::Const) {
            if (n.type == Type::I) return b.constant64(n.imm);
            b.op(n.type == Type::D ? op::constF64 : op::constF32);
            for (int i = 0; i < (n.type == Type::D ? 8 : 4); ++i)
                b.byte(int(n.imm >> (8 * i)));
            return;
        }
        if (n.code == Code::StackAddress) {
            b.op(op::get, frame);
            return b.offset32(n.imm);
        }
        if (folded[size_t(v)]) return evaluate(v);
        b.op(op::get, uint64_t(local[size_t(v)]));
    }
    void push64(int v) {
        push(v);
        if (narrow(v)) b.op(op::extendU);
    }
    void push32(int v) {
        const auto& n = g[v];
        if (n.code == Code::Const) return b.constant32(int32_t(n.imm));
        if (narrow(v)) return push(v);
        if (folded[size_t(v)]) {
            int64_t k;
            const auto both = [&](uint8_t o) {
                push32(n.a);
                push32(n.b);
                b.op(o);
            };
            switch (n.code) {
            case Code::Add:
                return both(op::add32);
            case Code::Sub:
                return both(op::sub32);
            case Code::Mul:
                return both(op::mul32);
            case Code::Shl:
                if (g.constant(n.b, k) && k < 32) return both(op::shl32);
                break;
            case Code::Compare:
                return condition(v);
            default:
                break;
            }
        }
        push(v);
        b.op(op::wrap);
    }
    void condition(int v) {
        const auto& n = g[v];
        if (folded[size_t(v)] && n.code == Code::Compare) return compare(n, false);
        if (narrow(v)) {
            push(v);
            b.constant32(0);
            return b.op(op::ne32);
        }
        push(v);
        b.constant64(0);
        b.op(op::ne64);
    }
    void compare(const Node& n, bool inverted) {
        const Type t = g[n.a].type;
        const auto cond = int(n.cond);
        if (floating(t)) {
            // Eq, ne, lt, gt, le and ge.
            static constexpr uint8_t order[]{0, 1, 2, 4, 3, 5};
            push(n.a);
            push(n.b);
            b.op(uint8_t((t == Type::S ? op::eqF32 : op::eqF64) + order[cond]));
            if (n.negate != inverted) b.op(op::eqz32);
            return;
        }
        const auto kind = inverted ? invert(n.cond) : n.cond;
        int64_t k;
        if (g.constant(n.b, k) && !k && (kind == Cond::Eq || kind == Cond::Ne)) {
            const auto& a = g[n.a];
            if (folded[size_t(n.a)] && a.code == Code::Compare) return compare(a, kind == Cond::Eq);
            push(n.a);
            b.op(narrow(n.a) ? op::eqz32 : op::eqz64);
            if (kind == Cond::Ne) b.op(op::eqz32);
            return;
        }
        // Eq, ne, lt_s, lt_u, gt_s, gt_u, le_s, le_u, ge_s and ge_u.
        static constexpr uint8_t order[]{0, 1, 2, 6, 4, 8, 3, 7, 5, 9};
        const auto small = [&](int v) { return narrow(v) || g[v].code == Code::Const; };
        if ((kind == Cond::Eq || kind == Cond::Ne) && small(n.a) && small(n.b)) {
            push32(n.a);
            push32(n.b);
            return b.op(uint8_t(op::eq32 + order[int(kind)]));
        }
        push64(n.a);
        push64(n.b);
        b.op(uint8_t(op::eq64 + order[int(kind)]));
    }
    // Leaves an address, and returns the constant offset of the instruction.
    uint32_t address(const Node& n) {
        int64_t offset = n.imm;
        if (n.a == -1)
            b.op(op::get, context);
        else if (n.a == -2)
            b.op(op::get, record);
        else if (g[n.a].code == Code::StackAddress) {
            b.op(op::get, frame);
            offset += g[n.a].imm;
        } else {
            push32(n.a);
        }
        if (n.b >= 0) {
            push32(n.b);
            if (n.scale) {
                b.constant32(n.scale);
                b.op(op::shl32);
            }
            b.op(op::add32);
        }
        if (offset >= 0) return uint32_t(offset);
        b.offset32(offset);
        return 0;
    }
    void binary(const Node& n, uint8_t wide, uint8_t half) {
        // Addresses stay narrow.
        if (half && n.type == Type::I && (narrow(n.a) || narrow(n.b))) {
            const bool difference = n.code == Code::Sub && narrow(n.b);
            push32(n.a);
            push32(n.b);
            b.op(half);
            if (difference) b.op(op::extendU);
            return;
        }
        push64(n.a);
        push64(n.b);
        b.op(wide);
    }
    void floats(const Node& n, uint8_t single, uint8_t twice) {
        push(n.a);
        if (n.b >= 0) push(n.b);
        b.op(n.type == Type::S ? single : twice);
    }
    void divide(const Node& n) {
        const bool rest = n.code == Code::Mod;
        int64_t k;
        if (g.constant(n.b, k) && k && k != -1) {
            if (k < 0 || k > INT32_MAX) {
                push64(n.a);
                push64(n.b);
                return b.op(rest ? op::rems64 : op::divs64);
            }
        }
        if (n.imm) { // Both numbers fit.
            push32(n.a);
            push32(n.b);
            b.op(rest ? op::remu32 : op::divu32);
            return b.op(op::extendU);
        }
        // Most numbers are small, and a narrow division takes a fraction of the time.
        push64(n.a);
        if (g[n.b].code != Code::Const) {
            push64(n.b);
            b.op(op::or64);
        }
        b.constant64(32);
        b.op(op::shru64);
        b.op(op::eqz64);
        b.op(op::if_);
        b.byte(i64);
        push32(n.a);
        push32(n.b);
        b.op(rest ? op::remu32 : op::divu32);
        b.op(op::extendU);
        b.op(op::else_);
        const bool negates = !rest && (g[n.b].code != Code::Const || k == -1);
        if (negates) {
            push64(n.b);
            b.constant64(-1);
            b.op(op::eq64);
            b.op(op::if_);
            b.byte(i64);
            b.constant64(0);
            push64(n.a);
            b.op(op::sub64);
            b.op(op::else_);
        }
        push64(n.a);
        push64(n.b);
        b.op(rest ? op::rems64 : op::divs64);
        if (negates) b.op(op::end);
        b.op(op::end);
    }
    // Leaves the value of a pure instruction.
    void evaluate(int v) {
        const auto& n = g[v];
        switch (n.code) {
        case Code::Add:
            return binary(n, op::add64, op::add32);
        case Code::Sub:
            return binary(n, op::sub64, op::sub32);
        case Code::Mul:
            return binary(n, op::mul64, 0);
        case Code::And:
            return binary(n, op::and64, 0);
        case Code::Or:
            return binary(n, op::or64, 0);
        case Code::Xor:
            return binary(n, op::xor64, 0);
        case Code::Shl:
            return binary(n, op::shl64, 0);
        case Code::Sar:
            return binary(n, op::shrs64, 0);
        case Code::Shr:
            return binary(n, op::shru64, 0);
        case Code::Div:
        case Code::Mod:
            return divide(n);
        case Code::Neg:
            b.constant64(0);
            push64(n.a);
            return b.op(op::sub64);
        case Code::FAdd:
            return floats(n, 0x92, 0xa0);
        case Code::FSub:
            return floats(n, 0x93, 0xa1);
        case Code::FMul:
            return floats(n, 0x94, 0xa2);
        case Code::FDiv:
            return floats(n, 0x95, 0xa3);
        case Code::FMin:
        case Code::FMax: {
            push(n.a);
            push(n.b);
            push(n.a);
            push(n.b);
            const int offset = n.code == Code::FMin ? 2 : 3;
            b.op(uint8_t((n.type == Type::S ? op::eqF32 : op::eqF64) + offset));
            return b.op(op::select);
        }
        case Code::FAbs:
            return floats(n, 0x8b, 0x99);
        case Code::FNeg:
            return floats(n, 0x8c, 0x9a);
        case Code::FCeil:
            return floats(n, 0x8d, 0x9b);
        case Code::FFloor:
            return floats(n, 0x8e, 0x9c);
        case Code::FTrunc:
            return floats(n, 0x8f, 0x9d);
        case Code::FSqrt:
            return floats(n, 0x91, 0x9f);
        case Code::IntToFloat:
            push64(n.a);
            return b.op(op::convertF64);
        case Code::Widen:
            push(n.a);
            return b.op(op::promote);
        case Code::Narrow:
            push(n.a);
            return b.op(op::demote);
        case Code::Bits:
            if (n.type == Type::S) {
                push32(n.a);
                return b.op(op::f32OfBits);
            }
            push64(n.a);
            return b.op(op::f64OfBits);
        case Code::Compare:
            compare(n, false);
            return b.op(op::extendU);
        case Code::Load: {
            const auto offset = address(n);
            switch (n.mem) {
            case Mem::I64:
                return b.memory(op::load64, 3, offset);
            case Mem::P:
                return b.memory(op::load32, 2, offset);
            case Mem::I32:
                return b.memory(op::load64s32, 2, offset);
            case Mem::U8:
                return b.memory(op::load64u8, 0, offset);
            case Mem::D:
                return b.memory(op::loadF64, 3, offset);
            case Mem::S:
                return b.memory(op::loadF32, 2, offset);
            }
            return;
        }
        default:
            throw Unsupported{"unknown value"};
        }
    }

    // Calls.
    static int depthOf(const Graph& g, const Node& n) { return g.frames[size_t(n.frame)].depth; }
    void sites(const Node& n) {
        const auto put = [&](int level, uint32_t site) {
            b.op(op::get, record);
            b.constant32(int32_t(site));
            b.memory(op::store32, 2, sizeof(CvCall) * size_t(level));
        };
        put(depthOf(g, n), n.site);
        for (int f = n.frame; f; f = g.frames[size_t(f)].parent)
            put(g.frames[size_t(f)].depth - 1, g.frames[size_t(f)].site);
    }
    void recordAt(int depth) {
        b.op(op::get, record);
        b.offset32(int64_t(sizeof(CvCall)) * depth);
    }
    void publish(const Node& n) {
        sites(n);
        b.op(op::get, context);
        recordAt(depthOf(g, n));
        b.memory(op::store32, 2, offsetof(CvHot, top));
        b.op(op::get, context);
        b.op(op::get, frame);
        b.offset32(size);
        b.memory(op::store32, 2, offsetof(CvHot, frame));
    }
    template <class F> void helper(F* target) {
        b.call(m.import(reinterpret_cast<const void*>(target), signatureOf<F>()), true);
    }
    void save(int v) {
        b.op(op::get, frame);
        b.op(op::get, uint64_t(local[size_t(v)]));
        b.memory(op::store32, 2, uint64_t(slot[size_t(v)]));
    }
    void saveAcross(int at, bool included) {
        for (int v : spilled)
            if (!early[size_t(v)] && from[size_t(v)] < at &&
                (to[size_t(v)] > at || (included && to[size_t(v)] == at)))
                save(v);
    }
    // Values out of use would keep what they refer to.
    void forget(int at) {
        std::vector<int> live, idle;
        for (int v : spilled)
            if (from[size_t(v)] < at && to[size_t(v)] >= at)
                live.push_back(slot[size_t(v)]);
            else
                idle.push_back(slot[size_t(v)]);
        std::ranges::sort(idle);
        idle.erase(std::ranges::unique(idle).begin(), idle.end());
        for (int s : idle) {
            if (std::ranges::find(live, s) != live.end()) continue;
            b.op(op::get, frame);
            b.constant32(0);
            b.memory(op::store32, 2, uint64_t(s));
        }
    }
    void finish(int v) {
        const auto at = size_t(v);
        if (local[at] < 0) {
            if (g[v].type != Type::None) b.op(op::drop);
            return;
        }
        b.op(op::set, uint64_t(local[at]));
        if (early[at] && slot[at] >= 0) save(v);
    }
    void call(int v) {
        const auto& n = g[v];
        saveAcross(position[size_t(v)], false);
        sites(n);
        b.op(op::get, context);
        recordAt(depthOf(g, n) + 1);
        b.op(op::get, frame);
        b.offset32(size);
        std::string parameters = "iii";
        for (int arg : n.args) {
            const Type t = g[arg].type;
            parameters += t == Type::D ? 'd' : t == Type::S ? 'f' : 'l';
            t == Type::I ? push64(arg) : push(arg);
        }
        if (n.code == Code::Call) {
            b.call(m.number(n.imm), false);
        } else {
            const auto* table = n.code == Code::CallVirtual ? classes : interfaces;
            push32(n.args[0]);
            b.memory(op::load32, 2, offsetof(CvHeader, cls));
            b.constant32(2);
            b.op(op::shl32);
            b.memory(op::load32, 2, uint32_t(reinterpret_cast<uintptr_t>(table)));
            b.offset32(n.imm);
            const char result = n.type == Type::None ? 0
                                : n.type == Type::D  ? 'd'
                                : n.type == Type::S  ? 'f'
                                                     : 'l';
            b.op(op::callIndirect, uint64_t(m.type(parameters, result)));
            b.byte(0);
        }
        pause(n, n.type == Type::None ? none : valueType(n.type));
        if (n.type != Type::None && narrow(v)) b.op(op::wrap);
        finish(v);
    }
    void runtime(int v) {
        const auto& n = g[v];
        const auto at = position[size_t(v)];
        if (n.imm) {
            saveAcross(at, true);
            if (collects(n)) forget(at);
            publish(n);
        }
        const char* signature = n.signature;
        const char result = *signature++;
        for (int arg : n.args) {
            const char want = *signature++;
            if (arg < 0)
                b.op(op::get, context);
            else if (want == 'i')
                push32(arg);
            else if (want == 'l')
                push64(arg);
            else
                push(arg);
        }
        if (collects(n)) b.op(op::get, frame);
        b.call(m.import(n.target, n.signature), true);
        pause(n, result == 'v'   ? none
                 : result == 'l' ? i64
                 : result == 'd' ? f64
                 : result == 'f' ? f32
                                 : i32);
        if (n.type == Type::I) {
            if (result == 'l' && narrow(v)) b.op(op::wrap);
            if (result == 'i' && !narrow(v)) b.op(op::extendU);
        }
        if (n.type != Type::None || result == 'v') return finish(v);
        b.op(op::drop);
    }
    void instruction(int v) {
        const auto& n = g[v];
        const auto at = position[size_t(v)];
        switch (n.code) {
        case Code::Nop:
            if (pauses && n.imm) transfer(states[size_t(n.imm - 1)], false);
            return;
        case Code::Const:
        case Code::StackAddress:
            return;
        case Code::Param:
            if (kinds[size_t(v)] == Number) return;
            b.op(op::get, uint64_t(firstParam + n.imm));
            b.op(op::wrap);
            return finish(v);
        case Code::Store: {
            const auto offset = address(n);
            switch (n.mem) {
            case Mem::I64:
                push64(n.c);
                return b.memory(op::store64, 3, offset);
            case Mem::P:
            case Mem::I32:
                push32(n.c);
                return b.memory(op::store32, 2, offset);
            case Mem::U8:
                push64(n.c);
                return b.memory(op::store64as8, 0, offset);
            case Mem::D:
                push(n.c);
                return b.memory(op::storeF64, 3, offset);
            case Mem::S:
                push(n.c);
                return b.memory(op::storeF32, 2, offset);
            }
            return;
        }
        case Code::ToInt:
            push(n.a);
            b.op(op::absF64);
            b.op(op::constF64);
            for (int i = 0; i < 8; ++i)
                b.byte(int(std::bit_cast<uint64_t>(0x1p63) >> (8 * i)));
            b.op(op::ltF64);
            b.op(op::if_);
            b.byte(i64);
            push(n.a);
            b.op(op::truncF64);
            b.op(op::else_);
            publish(n);
            b.op(op::get, context);
            push(n.a);
            helper(rook_jit_to_int);
            b.op(op::end);
            return finish(v);
        case Code::New: {
            const auto to = uint64_t(local[size_t(v)]);
            const auto list = listOf(n);
            const auto pool = std::ranges::find_if(
                pools, [&](const Pool& p) { return p.list == list && within(n.block, p.loop); });
            const auto slow = [&] {
                saveAcross(at, false);
                publish(n);
                b.op(op::get, context);
                b.constant64(n.imm);
                helper(rook_jit_cell);
            };
            if (n.imm > CV_MAX_CELL) {
                slow();
                return finish(v);
            }
            if (pool != pools.end()) {
                b.op(op::get, uint64_t(pool->local));
            } else {
                b.op(op::get, context);
                b.memory(op::load32, 2, list);
            }
            b.op(op::tee, to);
            b.op(op::get, context);
            b.memory(op::load32, 2, list + offsetof(CvHot, ends) - offsetof(CvHot, cells));
            b.op(op::eq32);
            b.rarely();
            slow();
            b.op(op::set, to);
            if (pool != pools.end()) pool->load(b);
            b.op(op::else_);
            b.op(op::get, context);
            b.op(op::get, to);
            b.offset32(int64_t(cv_cell_size(cv_size_class(size_t(n.imm)))));
            if (pool != pools.end()) b.op(op::tee, uint64_t(pool->local));
            b.memory(op::store32, 2, list);
            b.op(op::end);
            if (early[size_t(v)] && slot[size_t(v)] >= 0) save(v);
            return;
        }
        case Code::Grow:
            push64(n.b);
            push32(n.a);
            b.memory(op::load64, 3, offsetof(CvArray, capacity));
            b.op(op::eq64);
            b.rarely();
            saveAcross(at, true);
            publish(n);
            b.op(op::get, context);
            push32(n.a);
            b.constant32(int32_t(n.imm));
            helper(rook_jit_grow);
            return b.op(op::end);
        case Code::StopCheck:
            // Nothing else runs at the same time, so nothing can ask for a stop.
            if (!info.limited) return;
            spend();
            b.rarely();
            publish(n);
            b.op(op::get, context);
            helper(rook_wasm_exhausted);
            b.op(op::unreachable);
            return b.op(op::end);
        case Code::Check: {
            compare(n, true);
            b.rarely();
            publish(n);
            b.op(op::get, context);
            recordAt(depthOf(g, n));
            b.constant64(int(n.trap));
            for (int x : {n.a, n.b})
                g[x].type == Type::I ? push64(x) : b.constant64(0);
            helper(rook_jit_trap);
            b.op(op::unreachable);
            return b.op(op::end);
        }
        case Code::Call:
        case Code::CallVirtual:
        case Code::CallInterface:
            return call(v);
        case Code::Runtime:
            return runtime(v);
        default:
            // Pure. Without a local nothing uses it.
            if (local[size_t(v)] < 0) return;
            evaluate(v);
            return finish(v);
        }
    }

    // Leaves whether the program has run for too long.
    void spend() {
        b.op(op::get, context);
        b.op(op::get, context);
        b.memory(op::load64, 3, offsetof(CvHot, turns));
        b.constant64(1);
        b.op(op::sub64);
        b.memory(op::store64, 3, offsetof(CvHot, turns));
        b.op(op::get, context);
        b.memory(op::load64, 3, offsetof(CvHot, turns));
        b.constant64(0);
        b.op(op::lts64);
    }

    // Control flow. Blocks follow the dominator tree, and one with several ways in follows a
    // block that all of them leave.
    std::vector<std::vector<int>> children{};
    std::vector<int> scopes{}; // Targets of enclosing blocks, or -1.
    bool backward(int source, int target) const {
        return g.blocks[size_t(target)].order <= g.blocks[size_t(source)].order;
    }
    bool merges(int block) const {
        int forward = 0;
        for (int pred : g.blocks[size_t(block)].preds)
            forward += !backward(pred, block);
        return forward > 1;
    }
    bool hub(int block) const { return size_t(block) < hubs.size() && hubs[size_t(block)]; }
    void moves(int source, int target) {
        const auto& list = g.blocks[size_t(target)];
        const auto k = size_t(std::ranges::find(list.preds, source) - list.preds.begin());
        std::vector<int> written;
        for (int v : list.phis) {
            const int arg = g[v].args[k];
            if (arg == v || local[size_t(v)] < 0) continue;
            if (!free(g[arg]) && !folded[size_t(arg)] && local[size_t(arg)] == local[size_t(v)])
                continue;
            if (narrow(v))
                push32(arg);
            else if (g[v].type == Type::I)
                push64(arg);
            else
                push(arg);
            written.push_back(v);
        }
        for (size_t i = written.size(); i-- > 0;)
            b.op(op::set, uint64_t(local[size_t(written[i])]));
        // The others in such a block belong to another way out, and their place to other values.
        if (hub(target))
            for (int v : list.phis)
                if (g[v].args[k] != v && early[size_t(v)] && slot[size_t(v)] >= 0) save(v);
    }
    // The state of Asyncify, tested by a branch.
    void whenPausing() {
        b.constant32(int32_t(reinterpret_cast<intptr_t>(&unwinding)));
        b.memory(op::load32, 2, 0);
        b.rarely();
    }
    bool pausing(const Node& n) const {
        int64_t id;
        switch (n.code) {
        case Code::Call:
            return pauses->functions[size_t(n.imm) % pauses->functions.size()];
        case Code::CallVirtual:
            return pauses->virtuals.contains(n.imm);
        case Code::CallInterface:
            return pauses->selectors.contains(n.imm);
        case Code::Runtime:
            if (n.target == reinterpret_cast<const void*>(rook_jit_builtin))
                return !g.constant(n.args[1], id) || Pauses::builtin(id);
            if (n.target == reinterpret_cast<const void*>(rook_jit_external))
                return !g.constant(n.args[1], id) || pauses->externals[size_t(id >> 1)];
            return false;
        default:
            return false;
        }
    }
    // Give every call that can pause a block that starts with it.
    void separate() {
        const auto order = g.order;
        for (int block : order)
            for (size_t i = 0; i < g.blocks[size_t(block)].nodes.size(); ++i) {
                if (!pausing(g[g.blocks[size_t(block)].nodes[i]])) continue;
                const int rest = int(g.blocks.size());
                g.blocks.emplace_back();
                Node jump;
                jump.code = Code::Jump;
                jump.block = block;
                const int into = g.add(std::move(jump));
                auto &at = g.blocks[size_t(block)], &next = g.blocks[size_t(rest)];
                next.nodes.assign(at.nodes.begin() + ptrdiff_t(i), at.nodes.end());
                at.nodes.resize(i);
                at.nodes.push_back(into);
                next.succs = std::exchange(at.succs, {rest});
                next.preds = {block};
                for (int v : next.nodes)
                    g[v].block = rest;
                for (int s : next.succs)
                    std::ranges::replace(g.blocks[size_t(s)].preds, block, rest);
                calls.push_back(rest);
                block = rest;
                i = 0;
            }
        if (!calls.empty()) g.analyze();
    }
    // After a call that can pause, with its result on the stack.
    void pause(const Node& n, uint8_t result) {
        if (!pauses || !pausing(n)) return;
        const auto to = uint64_t(held + (result == i64 ? 0 : result == f64 ? 1 : 2));
        if (result == i32) throw Unsupported{"a pause with a narrow result"};
        if (result != none) b.op(op::set, to);
        whenPausing();
        const auto at = std::ranges::find(calls, n.block) - calls.begin();
        transfer(states[size_t(at)], true);
        b.op(op::get, uint64_t(base));
        b.constant32(int32_t(at));
        b.memory(op::store32, 2, 8);
        if (g.result == Type::I) b.constant64(0);
        if (g.result == Type::D) b.op(op::get, uint64_t(held + 1));
        if (g.result == Type::S) b.op(op::get, uint64_t(held + 2));
        b.op(op::return_);
        b.op(op::end);
        if (result != none) b.op(op::get, to);
    }
    // Go on where the pause began.
    void rewind() {
        whenPausing();
        b.op(op::get, context);
        b.op(op::get, record);
        b.op(op::get, frame);
        b.call(loopBase, false);
        b.op(op::return_);
        b.op(op::end);
    }
    void transfer(const std::vector<int>& state, bool out) {
        if (pauses) {
            b.op(op::get, frame);
            b.offset32(suspended);
        } else {
            b.op(op::get, context);
            b.memory(op::load32, 2, offsetof(CvHot, loops));
        }
        b.op(op::set, uint64_t(base));
        for (size_t i = 0; i < state.size(); ++i) {
            const auto index = size_t(state[i] - firstParam), given = g.params.size();
            // A function that continues a loop declares the parameters like other variables.
            const auto type = current >= 0    ? b.locals[index]
                              : index < given ? valueType(g.params[index])
                                              : b.locals[index - given];
            const bool half = type == i32 || type == f32;
            b.op(op::get, uint64_t(base));
            if (out) b.op(op::get, uint64_t(state[i]));
            const uint8_t load = type == i32   ? op::load32
                                 : type == f32 ? op::loadF32
                                 : type == f64 ? op::loadF64
                                               : op::load64;
            const uint8_t store = type == i32   ? op::store32
                                  : type == f32 ? op::storeF32
                                  : type == f64 ? op::storeF64
                                                : op::store64;
            b.memory(out ? store : load, half ? 2 : 3, 16 + 8 * i);
            if (!out) b.op(op::set, uint64_t(state[i]));
        }
    }
    void advance(const Resumed& loop) {
        b.op(op::get, uint64_t(turns));
        b.constant32(current < 0 ? loop.weight : -1);
        b.op(op::add32);
        b.op(op::tee, uint64_t(turns));
        if (current < 0) {
            b.constant32(patience);
            b.op(op::gtu32);
        } else {
            b.op(op::eqz32);
        }
        b.rarely();
        transfer(loop.state, true);
        if (current < 0) {
            b.op(op::get, uint64_t(base));
            b.constant32(1);
            b.memory(op::store32, 2, 8);
            b.op(op::loop);
            b.byte(none);
            b.op(op::get, context);
            b.op(op::get, record);
            b.op(op::get, frame);
            b.call(loopBase + int(&loop - resumed.data()), false);
            b.op(op::eqz32);
            b.op(op::brIf, 0);
            b.op(op::end);
            if (g.result != Type::None) {
                b.op(op::get, uint64_t(base));
                b.memory(g.result == Type::D   ? op::loadF64
                         : g.result == Type::S ? op::loadF32
                                               : op::load64,
                         g.result == Type::S ? 2 : 3, 0);
            }
        } else {
            b.constant32(0);
        }
        b.op(op::return_);
        b.op(op::end);
    }
    // The end of a function that continues a loop.
    void deliver(int value) {
        if (value >= 0) {
            b.op(op::get, context);
            b.memory(op::load32, 2, offsetof(CvHot, loops));
            g.result == Type::I ? push64(value) : push(value);
            b.memory(g.result == Type::D   ? op::storeF64
                     : g.result == Type::S ? op::storeF32
                                           : op::store64,
                     g.result == Type::S ? 2 : 3, 0);
        }
        b.constant32(1);
        b.op(op::return_);
    }
    std::vector<int> liveAt(int block) const {
        std::vector<int> state;
        const int start = starts[size_t(block)];
        for (size_t v = 0; v < local.size(); ++v)
            if (local[v] >= 0 && from[v] <= start && start <= to[v]) state.push_back(local[v]);
        std::ranges::sort(state);
        state.erase(std::ranges::unique(state).begin(), state.end());
        return state;
    }
    // Remove the way from the first block to the others.
    static void detach(Graph& rest) {
        for (int next : rest.blocks[0].succs) {
            auto& block = rest.blocks[size_t(next)];
            for (size_t i = block.preds.size(); i-- > 0;) {
                if (block.preds[i]) continue;
                block.preds.erase(block.preds.begin() + ptrdiff_t(i));
                for (int v : block.phis)
                    rest[v].args.erase(rest[v].args.begin() + ptrdiff_t(i));
            }
        }
        rest.blocks[0] = {};
    }
    int addLocal(uint8_t type) {
        b.locals.push_back(type);
        return firstParam + int(g.params.size() + b.locals.size()) - 1;
    }
    // Nodes that untangle() and suspend() add get their place at once.
    void describe(int v, bool stored) {
        const auto count = g.nodes.size();
        kinds.resize(count, Number);
        uses.resize(count, 1);
        position.resize(count, 0);
        local.resize(count, -1);
        slot.resize(count, -1);
        folded.resize(count, false);
        early.resize(count, false);
        from.resize(count, 0);
        to.resize(count, -1);
        if (stored)
            local[size_t(v)] = addLocal(i64);
        else
            folded[size_t(v)] = g[v].code == Code::Compare;
    }
    // Make the function that goes on after a pause. It starts with a choice of the call.
    void suspend() {
        if (calls.empty()) return;
        base = addLocal(i32);
        held = addLocal(i64);
        addLocal(f64);
        addLocal(f32);
        size_t largest = 0;
        for (int call : calls) {
            states.push_back(liveAt(call));
            largest = std::max(largest, states.back().size());
        }
        suspended = size;
        size += int64_t(16 + 8 * largest + 15) / 16 * 16;
        placed = true;
        const Graph whole = g;
        detach(g);
        const auto add = [&](int block, Code code, int a = -1, int with = -1, int64_t imm = 0) {
            Node n;
            n.code = code;
            if (code == Code::Compare || code == Code::Const || (code == Code::Nop && !imm))
                n.type = Type::I;
            n.a = a;
            n.b = with;
            n.imm = imm;
            n.block = block;
            const int v = g.add(std::move(n));
            if (code != Code::Const) g.blocks[size_t(block)].nodes.push_back(v);
            describe(v, code == Code::Nop && !imm);
            return v;
        };
        const auto block = [&](int pred) {
            g.blocks.emplace_back().preds = {pred};
            return int(g.blocks.size()) - 1;
        };
        const int choice = add(0, Code::Nop);
        int at = 0;
        for (size_t k = 0; k < calls.size(); ++k) {
            const int enter = block(at);
            if (k + 1 < calls.size()) {
                const int name = add(0, Code::Const, -1, -1, int64_t(k));
                add(at, Code::Branch, add(at, Code::Compare, choice, name));
                const int next = block(at);
                g.blocks[size_t(at)].succs = {enter, next};
                at = next;
            } else {
                add(at, Code::Jump);
                g.blocks[size_t(at)].succs = {enter};
            }
            add(enter, Code::Nop, -1, -1, int64_t(k) + 1);
            add(enter, Code::Jump);
            g.blocks[size_t(enter)].succs = {calls[k]};
            g.blocks[size_t(calls[k])].preds.push_back(enter);
        }
        g.analyze();
        untangle();
        resumed.push_back({0, 1, {}, std::move(g)});
        g = whole;
        selected = local[size_t(choice)];
    }
    int selected = 0; // The local variable with the number of the call.
    // Loops that can go on in a function of their own, the outer ones first.
    void resume() {
        if (pauses) return suspend();
        std::vector<int> headers;
        for (int block : g.order)
            if (std::ranges::any_of(g.blocks[size_t(block)].preds,
                                    [&](int p) { return backward(p, block); }))
                headers.push_back(block);
        std::ranges::stable_sort(headers, {}, [&](int h) { return g.blocks[size_t(h)].depth; });
        if (headers.size() > 16) headers.resize(16);
        size_t budget = 6000;
        for (int header : headers) {
            Resumed loop{header, 1, liveAt(header), g};
            if (16 + 8 * loop.state.size() > loopState) continue;
            // Loops with calls, such as the one that draws the frames of a game, are slow.
            std::vector<int> work{header};
            std::vector<bool> inside(g.blocks.size());
            inside[size_t(header)] = true;
            while (!work.empty()) {
                const int block = work.back();
                work.pop_back();
                for (int v : g.blocks[size_t(block)].nodes)
                    if (calling(g[v])) loop.weight = 50;
                for (int p : g.blocks[size_t(block)].preds)
                    if (!inside[size_t(p)] && (block != header || backward(p, header))) {
                        inside[size_t(p)] = true;
                        work.push_back(p);
                    }
            }
            auto& rest = loop.rest;
            auto& entry = rest.blocks[0];
            auto& first = rest.blocks[size_t(header)];
            detach(rest);
            Node jump;
            jump.code = Code::Jump;
            jump.block = 0;
            const int into = rest.add(std::move(jump));
            entry = {};
            entry.nodes = {into};
            entry.succs = {header};
            first.preds.push_back(0);
            for (int v : first.phis)
                rest[v].args.push_back(v);
            rest.analyze();
            size_t nodes = 0;
            for (int block : rest.order)
                nodes += rest.blocks[size_t(block)].nodes.size();
            if (nodes > budget) continue;
            std::swap(g, rest);
            const bool plain = tangled().empty();
            std::swap(g, rest);
            if (!plain) continue;
            budget -= nodes;
            resumed.push_back(std::move(loop));
        }
        if (resumed.empty()) return;
        const int next = firstParam + int(g.params.size() + b.locals.size());
        turns = next;
        base = next + 1;
        b.locals.insert(b.locals.end(), {i32, i32});
    }
    void body() {
        children.assign(g.blocks.size(), {});
        for (int block : g.order)
            if (block != g.order[0])
                children[size_t(g.blocks[size_t(block)].idom)].push_back(block);
        tree(g.order[0]);
        b.op(op::unreachable);
        b.op(op::end);
    }
    // Loops that allocate without calls keep the first free cell in a local variable. Reading it
    // back from memory each time would make every allocation wait for the previous one.
    struct Pool {
        int loop;
        size_t list;
        int local;
        void load(Body& b) const {
            b.op(op::get, context);
            b.memory(op::load32, 2, list);
            b.op(op::set, uint64_t(local));
        }
    };
    std::vector<Pool> pools{};
    static size_t listOf(const Node& n) {
        if (n.imm > CV_MAX_CELL) return 0;
        return offsetof(CvHot, cells) + sizeof(void*) * size_t(cv_size_class(size_t(n.imm)));
    }
    bool within(int block, int loop) const {
        for (int l = g.blocks[size_t(block)].loop; l >= 0; l = g.blocks[size_t(l)].outer)
            if (l == loop) return true;
        return false;
    }
    void pool() {
        for (int loop : g.order) {
            if (g.blocks[size_t(loop)].loop != loop) continue;
            std::vector<size_t> lists;
            bool alone = true;
            for (int block : g.order) {
                if (!within(block, loop)) continue;
                for (int v : g.blocks[size_t(block)].nodes) {
                    const auto& n = g[v];
                    if (n.code == Code::New && listOf(n)) lists.push_back(listOf(n));
                    alone &= !calling(n) && n.code != Code::Runtime && n.code != Code::Grow;
                }
                // The innermost loop that allocates keeps the list.
                alone &= g.blocks[size_t(block)].loop == loop;
            }
            if (!alone) continue;
            std::ranges::sort(lists);
            lists.erase(std::ranges::unique(lists).begin(), lists.end());
            for (size_t list : lists) {
                pools.push_back({loop, list, firstParam + int(g.params.size() + b.locals.size())});
                b.locals.push_back(i32);
            }
        }
    }
    void go(int source, int target) {
        moves(source, target);
        for (const auto& p : pools)
            if (p.loop == target && !backward(source, target)) p.load(b);
        if (!pauses && backward(source, target))
            for (auto& loop : resumed)
                if (loop.header == target && (current < 0 || current == target)) advance(loop);
        if (!backward(source, target) && !merges(target)) return tree(target);
        for (size_t depth = 0; depth < scopes.size(); ++depth)
            if (scopes[scopes.size() - 1 - depth] == target) return b.op(op::br, depth);
        throw Unsupported{"irreducible control flow"};
    }
    void tree(int block) {
        std::vector<int> followers;
        for (int child : children[size_t(block)])
            if (merges(child)) followers.push_back(child);
        std::ranges::sort(followers, std::greater{},
                          [&](int c) { return g.blocks[size_t(c)].order; });
        const auto& preds = g.blocks[size_t(block)].preds;
        const bool loop = std::ranges::any_of(preds, [&](int p) { return backward(p, block); });
        if (loop) {
            b.op(op::loop);
            b.byte(none);
            scopes.push_back(block);
        }
        for (int f : followers) {
            b.op(op::block);
            b.byte(none);
            scopes.push_back(f);
        }
        contents(block);
        while (!followers.empty()) {
            const int f = followers.back();
            followers.pop_back();
            scopes.pop_back();
            b.op(op::end);
            tree(f);
        }
        if (loop) {
            scopes.pop_back();
            b.op(op::end);
        }
    }
    void contents(int block) {
        const auto& at = g.blocks[size_t(block)];
        if (!hub(block))
            for (int v : at.phis)
                if (early[size_t(v)] && slot[size_t(v)] >= 0) save(v);
        for (int v : at.nodes) {
            const auto& n = g[v];
            if (n.code == Code::Jump) return go(block, at.succs[0]);
            if (n.code == Code::Return && current >= 0 && !pauses) return deliver(n.a);
            if (n.code == Code::Return) {
                if (n.a >= 0) g.result == Type::I ? push64(n.a) : push(n.a);
                return b.op(op::return_);
            }
            if (n.code == Code::Branch) {
                condition(n.a);
                b.op(op::if_);
                b.byte(none);
                scopes.push_back(-1);
                go(block, at.succs[0]);
                b.op(op::else_);
                go(block, at.succs[1]);
                scopes.pop_back();
                return b.op(op::end);
            }
            if (!folded[size_t(v)]) instruction(v);
        }
        throw Unsupported{"block without an end"};
    }

    // Code that enters a loop in several places first goes through a block that picks one.
    // Coroutines do that to continue where they stopped.
    void untangle() {
        for (int rounds = 0; rounds < 100; ++rounds) {
            const auto entries = tangled();
            if (entries.empty()) return;
            const auto block = [&] {
                g.blocks.emplace_back();
                return int(g.blocks.size()) - 1;
            };
            const auto add = [&](int at, Node n) {
                n.block = at;
                const int v = g.add(std::move(n));
                if (g[v].code == Code::Phi)
                    g.blocks[size_t(at)].phis.push_back(v);
                else if (g[v].code != Code::Const)
                    g.blocks[size_t(at)].nodes.push_back(v);
                if (placed) describe(v, g[v].code == Code::Phi);
                return v;
            };
            const auto simple = [&](int at, Code code, int a = -1) {
                Node n;
                n.code = code;
                n.a = a;
                return add(at, std::move(n));
            };
            const auto number = [&](int64_t k) {
                Node n;
                n.code = Code::Const;
                n.type = Type::I;
                n.imm = k;
                return add(0, std::move(n));
            };
            const int hub = block();
            if (placed) {
                hubs.resize(g.blocks.size());
                hubs[size_t(hub)] = true;
            }
            Node choice;
            choice.code = Code::Phi;
            choice.type = Type::I;
            const int chosen = add(hub, std::move(choice));
            std::vector<int> phis;
            for (size_t e = 0; e < entries.size(); ++e) {
                const int entry = entries[e];
                const int name = number(int64_t(e));
                auto& to = g.blocks[size_t(entry)];
                const auto preds = std::exchange(to.preds, {});
                const auto own = std::exchange(to.phis, {});
                std::vector<bool> used(preds.size());
                for (int pred : preds) {
                    const auto k = size_t(std::ranges::find(preds, pred) - preds.begin());
                    if (used[k]) throw Unsupported{"both ways of a branch meet"};
                    used[k] = true;
                    const int step = block();
                    simple(step, Code::Jump);
                    std::ranges::replace(g.blocks[size_t(pred)].succs, entry, step);
                    g.blocks[size_t(step)].preds = {pred};
                    g.blocks[size_t(step)].succs = {hub};
                    g.blocks[size_t(hub)].preds.push_back(step);
                    g[chosen].args.push_back(name);
                    // A phi keeps its value on the way to another entry, where it has no use.
                    for (int v : phis)
                        g[v].args.push_back(v);
                    for (int v : own)
                        g[v].args.push_back(g[v].args[k]);
                }
                const size_t total = g.blocks[size_t(hub)].preds.size();
                for (int v : own) {
                    auto& args = g[v].args;
                    args.erase(args.begin(), args.begin() + ptrdiff_t(preds.size()));
                    args.insert(args.begin(), total - preds.size(), v);
                    g[v].block = hub;
                    g.blocks[size_t(hub)].phis.push_back(v);
                    phis.push_back(v);
                }
            }
            int at = hub;
            for (size_t e = 0; e < entries.size(); ++e) {
                const int entry = entries[e];
                int from = at;
                if (e + 1 < entries.size()) {
                    Node test;
                    test.code = Code::Compare;
                    test.type = Type::I;
                    test.a = chosen;
                    test.b = number(int64_t(e));
                    simple(at, Code::Branch, add(at, std::move(test)));
                    const int next = block();
                    g.blocks[size_t(at)].succs = {entry, next};
                    g.blocks[size_t(next)].preds = {at};
                    at = next;
                } else {
                    simple(at, Code::Jump);
                    g.blocks[size_t(at)].succs = {entry};
                }
                g.blocks[size_t(entry)].preds = {from};
            }
            g.analyze();
        }
        throw Unsupported{"irreducible control flow"};
    }
    // The entries of an innermost cycle that has several, or nothing.
    std::vector<int> tangled() const {
        bool natural = true;
        for (int block : g.order)
            for (int next : g.blocks[size_t(block)].succs)
                natural &= !backward(block, next) || g.dominates(next, block);
        if (natural) return {};
        std::vector<bool> inside(g.blocks.size());
        for (int block : g.order)
            inside[size_t(block)] = true;
        return entriesIn(g.order, inside);
    }
    std::vector<int> entriesIn(const std::vector<int>& region, std::vector<bool>& inside) const {
        // Strongly connected parts, by Tarjan's algorithm.
        const size_t count = g.blocks.size();
        std::vector<int> index(count, -1), low(count), stack;
        std::vector<bool> open(count);
        std::vector<std::vector<int>> parts;
        int next = 0;
        for (int root : region) {
            if (!inside[size_t(root)] || index[size_t(root)] >= 0) continue;
            std::vector<std::pair<int, size_t>> path{{root, 0}};
            while (!path.empty()) {
                auto& [v, step] = path.back();
                const auto b = size_t(v);
                if (!step) {
                    index[b] = low[b] = next++;
                    stack.push_back(v);
                    open[b] = true;
                }
                const auto& succs = g.blocks[b].succs;
                bool deeper = false;
                while (step < succs.size()) {
                    const int to = succs[step++];
                    if (!inside[size_t(to)]) continue;
                    if (index[size_t(to)] < 0) {
                        path.push_back({to, 0});
                        deeper = true;
                        break;
                    }
                    if (open[size_t(to)]) low[b] = std::min(low[b], index[size_t(to)]);
                }
                if (deeper) continue;
                if (low[b] == index[b]) {
                    auto& part = parts.emplace_back();
                    int member;
                    do {
                        member = stack.back();
                        stack.pop_back();
                        open[size_t(member)] = false;
                        part.push_back(member);
                    } while (member != int(b));
                }
                path.pop_back();
                if (!path.empty()) {
                    const auto parent = size_t(path.back().first);
                    low[parent] = std::min(low[parent], low[b]);
                }
            }
        }
        for (auto& part : parts) {
            if (part.size() < 2) continue;
            std::vector<bool> member(count);
            for (int b : part)
                member[size_t(b)] = true;
            std::vector<int> entries;
            for (int b : part)
                if (std::ranges::any_of(g.blocks[size_t(b)].preds,
                                        [&](int p) { return !member[size_t(p)]; }))
                    entries.push_back(b);
            std::ranges::sort(entries);
            if (entries.size() > 1) return entries;
            // Look inside, without the header.
            if (entries.empty()) continue;
            member[size_t(entries[0])] = false;
            if (auto inner = entriesIn(part, member); !inner.empty()) return inner;
        }
        return {};
    }

    void run() {
        untangle();
        if (pauses) separate();
        classify();
        fold();
        ranges();
        place();
        pool();
        resume();
        if (pauses && !resumed.empty()) rewind();
        if (!g.kernel) {
            const auto exceeds = [&](int records) {
                recordAt(records);
                b.op(op::get, context);
                b.memory(op::load32, 2, offsetof(CvHot, limit));
                b.op(op::geu32);
                b.rarely();
            };
            // The interpreter finds the call that no longer fits.
            exceeds(g.headroom);
            if (g.headroom) {
                interpret(b, m, g.function, g.params, g.result);
                b.op(op::return_);
            } else {
                b.op(op::get, context);
                b.op(op::get, record);
                helper(rook_jit_overflow);
                b.op(op::unreachable);
            }
            b.op(op::end);
            if (info.limited) {
                spend();
                b.rarely();
                b.op(op::get, context);
                helper(rook_wasm_exhausted);
                b.op(op::unreachable);
                b.op(op::end);
            }
            if (size > smallFrame) {
                b.op(op::get, frame);
                b.offset32(size);
                b.op(op::get, context);
                b.memory(op::load32, 2, offsetof(CvHot, stackLimit));
                b.op(op::gtu32);
                b.rarely();
                b.op(op::get, context);
                b.op(op::get, record);
                helper(rook_jit_overflow);
                b.op(op::unreachable);
                b.op(op::end);
            }
        }
        body();
        for (auto& loop : resumed) {
            Body inner;
            for (Type t : g.params)
                inner.locals.push_back(valueType(t));
            inner.locals.insert(inner.locals.end(), b.locals.begin(), b.locals.end());
            std::swap(b, inner);
            std::swap(g, loop.rest);
            current = loop.header;
            if (pauses) {
                b.op(op::get, frame);
                b.memory(op::load32, 2, uint64_t(suspended + 8));
                b.op(op::extendU);
                b.op(op::set, uint64_t(selected));
            } else {
                transfer(loop.state, false);
                nextChance();
            }
            body();
            std::swap(g, loop.rest);
            std::swap(b, inner);
            loops.push_back(std::move(inner));
        }
        current = -1;
    }
    void nextChance() {
        // Double the number of turns until the next chance to switch.
        b.op(op::get, uint64_t(base));
        b.op(op::get, uint64_t(base));
        b.memory(op::load32, 2, 8);
        b.op(op::tee, uint64_t(turns));
        b.op(op::get, uint64_t(turns));
        b.constant32(65536);
        b.op(op::ltu32);
        b.op(op::shl32);
        b.memory(op::store32, 2, 8);
    }
    // Leave a call to the interpreter. The arguments travel in memory.
    static void interpret(Body& b, Module& m, int function, const std::vector<Type>& params,
                          Type result) {
        for (size_t i = 0; i < params.size(); ++i) {
            b.op(op::get, frame);
            b.op(op::get, uint64_t(firstParam) + i);
            const Type t = params[i];
            b.memory(t == Type::D   ? op::storeF64
                     : t == Type::S ? op::storeF32
                                    : op::store64,
                     t == Type::S ? 2 : 3, 8 * i);
        }
        b.op(op::get, context);
        b.op(op::get, frame);
        b.offset32(int64_t(params.size() + 1) / 2 * 16);
        b.memory(op::store32, 2, offsetof(CvHot, frame));
        b.op(op::get, context);
        b.op(op::get, record);
        b.constant64(function);
        b.op(op::get, frame);
        b.call(m.import(reinterpret_cast<const void*>(rook_wasm_interpret),
                        signatureOf<decltype(rook_wasm_interpret)>()),
               true);
        if (result == Type::None) b.op(op::drop);
        if (result == Type::D) b.op(op::f64OfBits);
        if (result == Type::S) {
            b.op(op::wrap);
            b.op(op::f32OfBits);
        }
    }
};
std::string parametersOf(const std::vector<Type>& params) {
    std::string s = "iii";
    for (Type t : params)
        s += t == Type::D ? 'd' : t == Type::S ? 'f' : 'l';
    return s;
}
char resultOf(Type t) {
    return t == Type::None ? 0 : t == Type::D ? 'd' : t == Type::S ? 'f' : 'l';
}
} // namespace

struct Engine::State {
    std::optional<Info> info;
    std::vector<uint32_t> classes, interfaces; // First table entry of a class.
    std::vector<uint8_t> compiled;             // By function.
    Pauses pauses;
    size_t thunks = 0; // First table entry of the functions.
    int enter = 0;

    ~State() {
        if (enter) castleJitRemove(enter);
    }
    struct Compiled {
        int type;
        Body body;
    };
    std::vector<Type> parameters(int function) const {
        std::vector<Type> list;
        for (int i = 0; i < info->p.functions[size_t(function)].params; ++i)
            list.push_back(typeOf(info->tags[size_t(function)][size_t(i)]));
        return list;
    }
    Type result(int function) const {
        const auto& name = info->p.functions[size_t(function)].result;
        return name == "Void" ? Type::None : typeOf(int(tagFor(name)));
    }
    // A function that hands its call to the interpreter.
    Compiled stub(Module& m, int function) const {
        Compiled c;
        const auto params = parameters(function);
        const auto type = result(function);
        c.type = m.type(parametersOf(params), resultOf(type));
        Generator::interpret(c.body, m, function, params, type);
        c.body.op(op::end);
        return c;
    }
    Compiled translate(Module& m, int64_t index,
                       std::vector<std::pair<int, Compiled>>& loops) const {
        const auto count = int64_t(info->p.functions.size());
        const bool kernel = index >= count;
        const int function = int(kernel ? index - count : index);
        auto graph = jit::build(*info, function, kernel);
        optimize(graph);
        Generator generator{graph, m, *info, classes.data(), interfaces.data()};
        if (!pauses.functions.empty() && pauses.functions[size_t(function)])
            generator.pauses = &pauses;
        generator.run();
        for (auto* body : [&] {
                 std::vector<Body*> all{&generator.b};
                 for (auto& loop : generator.loops)
                     all.push_back(&loop);
                 return all;
             }())
            for (auto& fixup : body->fixups)
                if (!fixup.import && fixup.target >= loopBase) fixup.target += int(loops.size());
        for (auto& loop : generator.loops)
            loops.push_back(
                {function,
                 {generator.pauses ? m.type("iii", resultOf(graph.result)) : m.type("iii", 'i'),
                  std::move(loop)}});
        return {m.type(parametersOf(graph.params), resultOf(graph.result)), std::move(generator.b)};
    }
    // Called from outside, with the arguments in memory.
    Compiled thunk(Module& m, int function) const {
        Compiled c;
        auto& b = c.body;
        c.type = m.type("iiii", 'l');
        for (uint64_t i = 0; i < 3; ++i)
            b.op(op::get, i);
        const auto params = parameters(function);
        for (size_t i = 0; i < params.size(); ++i) {
            const Type t = params[i];
            b.op(op::get, 3);
            b.memory(t == Type::D   ? op::loadF64
                     : t == Type::S ? op::loadF32
                                    : op::load64,
                     t == Type::S ? 2 : 3, 8 * i);
        }
        b.call(m.number(function), false);
        switch (result(function)) {
        case Type::None:
            b.constant64(0);
            break;
        case Type::D:
            b.op(op::bitsOfF64);
            break;
        case Type::S:
            b.op(op::bitsOfF32);
            b.op(op::extendU);
            break;
        case Type::I:
            break;
        }
        b.op(op::end);
        return c;
    }
    // Finds the functions that lead to a pause.
    void findPauses(const Program& p, const Options& options) {
        if (emscripten_has_asyncify() != 1) return;
        static const bool watched = (castleJitWatch(&unwinding), true);
        (void)watched;
        auto& marked = pauses.functions;
        marked.assign(p.functions.size(), false);
        for (auto& f : p.externals)
            pauses.externals.push_back(std::ranges::count(options.pausing, f.name));
        std::vector<std::vector<int>> callers(p.functions.size());
        std::map<int64_t, std::vector<int>> virtuals, contracts;
        for (auto& cls : p.classes) {
            for (size_t k = 0; k < cls.methods.size(); ++k)
                virtuals[int64_t(k)].push_back(cls.methods[k]);
            const auto table = p.dispatchTable(cls);
            for (size_t k = 0; k + 1 < table.size(); k += 2)
                contracts[table[k]].push_back(table[k + 1]);
        }
        std::vector<int> work;
        for (int f = 0; f < int(p.functions.size()); ++f)
            for (auto& i : p.functions[size_t(f)].code) {
                if (i.op == Op::Call) callers[size_t(i.imm)].push_back(f);
                if (i.op == Op::Virtual || i.op == Op::Dispatch)
                    for (int target : (i.op == Op::Virtual ? virtuals : contracts)[i.imm])
                        callers[size_t(target)].push_back(f);
                const bool pauses = i.op == Op::Builtin ? Pauses::builtin(i.imm)
                                                        : i.op == Op::External &&
                                                              this->pauses.externals[size_t(i.imm)];
                if (pauses) work.push_back(f);
            }
        while (!work.empty()) {
            const int f = work.back();
            work.pop_back();
            if (marked[size_t(f)]) continue;
            marked[size_t(f)] = true;
            for (int caller : callers[size_t(f)])
                work.push_back(caller);
        }
        const auto any = [&](const std::vector<int>& targets) {
            return std::ranges::any_of(targets, [&](int f) { return marked[size_t(f)]; });
        };
        for (auto& [k, targets] : virtuals)
            if (any(targets)) pauses.virtuals.insert(k);
        for (auto& [k, targets] : contracts)
            if (any(targets)) pauses.selectors.insert(info->selectors[size_t(k)]);
    }
    bool build(const Program& p, const Options& options) {
        findPauses(p, options);
        const bool log = std::getenv("ROOK_JIT_LOG");
        const size_t count = p.functions.size();
        Module m;
        m.numbers.assign(count * 2, -1);
        compiled.assign(count, false);
        // The table holds the methods of each class, and then entries for each function.
        std::vector<std::pair<uint32_t, int>> elements;
        uint32_t next = 1;
        classes.assign(p.classes.size(), 0);
        interfaces.assign(p.classes.size(), 0);
        for (size_t c = 0; c < p.classes.size(); ++c) {
            const auto& cls = p.classes[c];
            if (cls.abstract) continue;
            classes[c] = next;
            for (int function : cls.methods) {
                if (!p.functions[size_t(function)].code.empty())
                    elements.push_back({next, m.number(function)});
                ++next;
            }
            const auto contracts = p.dispatchTable(cls);
            if (contracts.size() < 2) continue;
            interfaces[c] = next;
            for (size_t k = 0; k + 1 < contracts.size(); k += 2)
                elements.push_back({next + uint32_t(info->selectors[size_t(contracts[k])]),
                                    m.number(contracts[k + 1])});
            next += uint32_t(info->selectorCount);
        }
        for (size_t f = 0; f < count; ++f)
            if (int(f) == p.entry) m.number(int64_t(f));
        std::vector<Compiled> functions;
        std::vector<std::pair<int, Compiled>> loops; // Loops that continue in a function.
        for (size_t i = 0; i < m.wanted.size(); ++i) {
            const auto index = m.wanted[i];
            const auto function = size_t(index) % count;
            try {
                functions.push_back(translate(m, index, loops));
                if (size_t(index) < count) compiled[function] = true;
            } catch (const Unsupported& e) {
                // The caller of a kernel relies on it.
                if (size_t(index) >= count) return false;
                functions.push_back(stub(m, int(function)));
                if (log)
                    std::cerr << "[jit] " << p.functions[function].name
                              << " is interpreted: " << e.reason << "\n";
            }
        }
        std::vector<std::string> names;
        for (auto index : m.wanted)
            names.push_back(p.functions[size_t(index) % count].name);
        const auto first = int(functions.size());
        for (auto& [function, loop] : loops) {
            names.push_back(p.functions[size_t(function)].name + " (resumed)");
            functions.push_back(std::move(loop));
        }
        for (auto& f : functions)
            for (auto& fixup : f.body.fixups)
                if (!fixup.import && fixup.target >= loopBase) fixup.target += first - loopBase;
        thunks = next;
        for (size_t f = 0; f < count; ++f)
            if (compiled[f]) {
                elements.push_back({uint32_t(thunks + f), int(functions.size())});
                functions.push_back(thunk(m, int(f)));
            }
        // enter(context, record, frame, arguments, table entry)
        Compiled entry;
        entry.type = m.type("iiiii", 'l');
        for (uint64_t i = 0; i < 5; ++i)
            entry.body.op(op::get, i);
        entry.body.op(op::callIndirect, uint64_t(m.type("iiii", 'l')));
        entry.body.byte(0);
        entry.body.op(op::end);
        functions.push_back(std::move(entry));
        const auto code = link(m, functions, elements, uint32_t(thunks + count), names);
        std::vector<int32_t> targets;
        for (auto& [target, _] : m.imported)
            targets.push_back(int32_t(reinterpret_cast<uintptr_t>(target)));
        enter =
            castleJitInstall(code.data(), int(code.size()), targets.data(), int(targets.size()));
        if (log)
            std::cerr << "[jit] " << m.wanted.size() << " functions, " << code.size() << " bytes\n";
        return enter;
    }
    static Bytes link(const Module& m, std::vector<Compiled>& functions,
                      std::vector<std::pair<uint32_t, int>>& elements, uint32_t entries,
                      const std::vector<std::string>& labels) {
        const auto imports = uint32_t(m.imported.size());
        Bytes out{0, 'a', 's', 'm', 1, 0, 0, 0};
        const auto section = [&](int id, const Bytes& content) {
            out.push_back(uint8_t(id));
            unsignedLeb(out, content.size());
            out.insert(out.end(), content.begin(), content.end());
        };
        const auto text = [](Bytes& to, std::string_view s) {
            unsignedLeb(to, s.size());
            to.insert(to.end(), s.begin(), s.end());
        };
        Bytes s;
        const auto start = [&](size_t count) {
            s.clear();
            unsignedLeb(s, count);
        };
        start(m.types.size());
        std::vector<const Bytes*> types(m.types.size());
        for (auto& [bytes, index] : m.types)
            types[size_t(index)] = &bytes;
        for (auto* bytes : types)
            s.insert(s.end(), bytes->begin(), bytes->end());
        section(1, s);
        start(imports + 1);
        text(s, "rook");
        text(s, "memory");
        s.insert(s.end(), {2, 0, 0});
        for (uint32_t i = 0; i < imports; ++i) {
            text(s, "rook");
            text(s, std::to_string(i));
            s.push_back(0);
            unsignedLeb(s, uint64_t(m.imported[i].second));
        }
        section(2, s);
        start(functions.size());
        for (auto& f : functions)
            unsignedLeb(s, uint64_t(f.type));
        section(3, s);
        start(1);
        s.insert(s.end(), {0x70, 1});
        unsignedLeb(s, entries);
        unsignedLeb(s, entries);
        section(4, s);
        start(1);
        text(s, "enter");
        s.push_back(0);
        unsignedLeb(s, imports + functions.size() - 1);
        section(7, s);
        // Runs of consecutive entries.
        std::ranges::sort(elements);
        std::vector<std::pair<size_t, size_t>> runs;
        for (size_t i = 0; i < elements.size(); ++i)
            if (i && elements[i].first == elements[i - 1].first + 1)
                ++runs.back().second;
            else
                runs.push_back({i, 1});
        start(runs.size());
        for (auto [first, length] : runs) {
            s.insert(s.end(), {0, op::const32});
            signedLeb(s, elements[first].first);
            s.push_back(op::end);
            unsignedLeb(s, length);
            for (size_t i = first; i < first + length; ++i)
                unsignedLeb(s, imports + uint32_t(elements[i].second));
        }
        section(9, s);

        Bytes hints, bodies;
        size_t hinted = 0;
        unsignedLeb(bodies, functions.size());
        for (size_t i = 0; i < functions.size(); ++i) {
            auto& b = functions[i].body;
            for (auto& fixup : b.fixups)
                patchLeb(b.code.data() + fixup.at,
                         uint32_t(fixup.target) + (fixup.import ? 0 : imports));
            Bytes locals;
            size_t groups = 0;
            for (size_t k = 0; k < b.locals.size(); ++groups) {
                size_t end = k;
                while (end < b.locals.size() && b.locals[end] == b.locals[k])
                    ++end;
                unsignedLeb(locals, end - k);
                locals.push_back(b.locals[k]);
                k = end;
            }
            Bytes head;
            unsignedLeb(head, groups);
            head.insert(head.end(), locals.begin(), locals.end());
            if (!b.unlikely.empty()) {
                ++hinted;
                unsignedLeb(hints, imports + i);
                unsignedLeb(hints, b.unlikely.size());
                for (auto at : b.unlikely) {
                    unsignedLeb(hints, head.size() + at);
                    hints.insert(hints.end(), {1, 0});
                }
            }
            unsignedLeb(bodies, head.size() + b.code.size());
            bodies.insert(bodies.end(), head.begin(), head.end());
            bodies.insert(bodies.end(), b.code.begin(), b.code.end());
        }
        s.clear();
        text(s, "metadata.code.branch_hint");
        unsignedLeb(s, hinted);
        s.insert(s.end(), hints.begin(), hints.end());
        section(0, s);
        section(10, bodies);
        // Names for the profiler of the browser.
        Bytes names;
        unsignedLeb(names, labels.size());
        for (size_t i = 0; i < labels.size(); ++i) {
            unsignedLeb(names, imports + i);
            text(names, labels[i]);
        }
        s.clear();
        text(s, "name");
        s.push_back(1);
        unsignedLeb(s, names.size());
        s.insert(s.end(), names.begin(), names.end());
        section(0, s);
        return out;
    }
};
Engine::Engine(std::unique_ptr<State> s) : state(std::move(s)) {}
Engine::~Engine() = default;
std::shared_ptr<Engine> Engine::create(const Program& p, std::vector<uint32_t> sites, bool isolate,
                                       const Options& options) {
    // Nothing replaces a running program on a page.
    if (isolate) return nullptr;
    auto s = std::make_unique<State>();
    s->info.emplace(p, std::move(sites), isolate);
    s->info->limited = options.turns;
    if (!s->build(p, options)) return nullptr;
    return std::shared_ptr<Engine>(new Engine(std::move(s)));
}
void Engine::replace(const Program&, std::vector<uint32_t>) {}
CvSlot Engine::call(CvContext& ctx, CvCall* record, int function, const CvSlot* arguments) {
    if (!state->compiled[size_t(function)])
        return static_cast<Host*>(ctx.machine)->interpret(record, function, arguments);
    struct Restore {
        CvContext& ctx;
        void* frame;
        ~Restore() { ctx.frame = frame; }
    } restore{ctx, ctx.frame};
    if (!ctx.shadow) {
        const size_t room = size_t(smallFrame) * ctx.options.maxFrames + 2 * largeFrames;
        ctx.shadow.reset(new char[room + loopState]);
        ctx.loops = ctx.shadow.get() + room;
        ctx.frame = restore.frame = ctx.shadow.get();
    }
    ctx.limit = ctx.calls.get() + ctx.options.maxFrames;
    ctx.stackBase = nullptr;
    ctx.stackLimit = ctx.shadow.get() + largeFrames;
    using Enter = int64_t (*)(CvContext*, CvCall*, void*, const CvSlot*, uint32_t);
    CvSlot value;
    value.i = reinterpret_cast<Enter>(state->enter)(&ctx, record, ctx.frame, arguments,
                                                    uint32_t(state->thunks) + uint32_t(function));
    return value;
}
const void* Engine::compile(int64_t) {
    return nullptr;
}
void Engine::unpack(int, const void*, CvSlot*) const {}
const uint8_t* Engine::ready() const {
    return state->compiled.data();
}
CvTag Engine::externalResult(int index) const {
    return state->info->externals[size_t(index)];
}
void Engine::leave(CvContext&) const {
    std::abort();
}
} // namespace rook::jit
#endif
