#pragma once
#include "rook/compiled.h"
#include "rook/native.hpp"
#include <bit>
#include <cstdint>
#include <type_traits>
#include <vector>

// Apple only allows generated code with an entitlement, so programs use the interpreter there.
#if defined(__EMSCRIPTEN__) && defined(__WASM_EXCEPTIONS__) && !defined(__EMSCRIPTEN_PTHREADS__)
#define CASTLE_JIT
#define CASTLE_WASM
#elif (defined(__x86_64__) || defined(_M_X64) || (defined(__aarch64__) && !defined(_WIN32))) &&    \
    !defined(__EMSCRIPTEN__) && !defined(__APPLE__)
#define CASTLE_JIT
#endif

namespace rook::jit {
// Thrown for code that the compiler leaves to the interpreter.
struct Unsupported {
    const char* reason;
};
// I covers integers, booleans and references.
enum class Type : uint8_t { None, I, D, S };
// P is an address in memory where those are smaller than a register.
enum class Mem : uint8_t { I64, I32, U8, D, S, P };
#ifdef CASTLE_WASM
constexpr bool wasm = true;
constexpr Mem pointer = Mem::P;
#else
constexpr bool wasm = false;
constexpr Mem pointer = Mem::I64;
#endif
enum class Code : uint8_t {
    Nop,
    Const,
    Param,
    Phi,
    StackAddress,
    Add,
    Sub,
    Mul,
    MulHigh,
    Div,
    Mod,
    And,
    Or,
    Xor,
    Shl,
    Sar,
    Shr,
    Neg,
    FAdd,
    FSub,
    FMul,
    FDiv,
    FMin, // a < b ? a : b
    FMax, // a > b ? a : b
    FNeg,
    FAbs,
    FSqrt,
    FFloor,
    FCeil,
    FTrunc,
    IntToFloat,
    Widen,
    Narrow,
    Bits, // Reinterpret between registers.
    Compare,
    Load,
    Store,
    // Continue on a slow path when needed, keeping every register.
    ToInt,
    New,
    Grow,
    Check,
    StopCheck,
    Call,
    CallVirtual,
    CallInterface,
    Runtime,
    Jump,
    Branch,
    Return
};
enum class Cond : uint8_t { Eq, Ne, Lt, Le, Gt, Ge, Below, BelowEqual, Above, AboveEqual };
enum class Trap : uint8_t { Bounds, Pop, Divide, Remainder, Shift, Layout, Clamp, Byte };
constexpr Cond invert(Cond c) {
    constexpr Cond table[]{Cond::Ne, Cond::Eq,         Cond::Ge,    Cond::Gt,         Cond::Le,
                           Cond::Lt, Cond::AboveEqual, Cond::Above, Cond::BelowEqual, Cond::Below};
    return table[int(c)];
}
constexpr Cond swapped(Cond c) {
    constexpr Cond table[]{Cond::Eq, Cond::Ne,    Cond::Gt,         Cond::Ge,    Cond::Lt,
                           Cond::Le, Cond::Above, Cond::AboveEqual, Cond::Below, Cond::BelowEqual};
    return table[int(c)];
}
// What a memory access can touch. A call kills the classes that its target writes.
namespace alias {
constexpr int field(int k) {
    return k < 31 ? k : 31;
}
constexpr int shape = 32, elements = 33; // Elements by Mem.
constexpr int constant = 38;             // Never written while code runs.
constexpr int boxes = 39, outgoing = 40; // Arguments in memory.
constexpr int local(int buffer) {
    return 41 + buffer % 22;
}
constexpr uint64_t bit(int c) {
    return uint64_t(1) << c;
}
constexpr uint64_t heap = bit(38) - 1;
} // namespace alias

struct Node {
    Code code = Code::Nop;
    Type type = Type::None;
    Cond cond = Cond::Eq;
    bool negate = false; // A comparison of floats that is also true for unordered operands.
    Mem mem = Mem::I64;
    uint8_t scale = 0; // Shift of the index.
    uint8_t alias = 0;
    Trap trap = Trap::Bounds;
    int a = -1, b = -1, c = -1;
    int64_t imm = 0;
    std::vector<int> args{};
    const void* target = nullptr; // Helper of a Runtime node.
    const char* signature = nullptr;
    bool ref = false; // A parameter or result that is a reference.
    uint64_t kills = 0;
    uint32_t site = 0;
    int frame = 0; // The inlined call that the instruction belongs to.
    int block = -1;
};
struct Inlined {
    int parent = -1, depth = 0;
    uint32_t site = 0; // Of the call.
};
struct Block {
    std::vector<int> phis, nodes, preds, succs;
    int idom = -1, order = -1, loop = -1;
    int depth = 0;      // Loop depth.
    int outer = -1;     // The loop around the loop that this block starts.
    int dominated = 0;  // Dominator tree depth.
    uint64_t kills = 0; // Of the loop that this block starts.
};
struct Graph {
    std::vector<Node> nodes;
    std::vector<Block> blocks;
    std::vector<int> order; // Reachable blocks in reverse postorder.
    std::vector<Inlined> frames{{}};
    std::vector<int> forward; // Replacement of a node, or itself.
    std::vector<Type> params;
    Type result = Type::None;
    int function = 0;
    bool kernel = false;
    bool task = false;        // References can be empty until a coroutine first uses them.
    size_t stack = 0;         // Bytes of local buffers.
    std::vector<int> kernels; // Called with records, so they have to compile as well.
    int headroom = 0;         // Call records that inlined calls can take.
    uint64_t kills = 0;

    int add(Node n) {
        nodes.push_back(std::move(n));
        forward.push_back(int(nodes.size()) - 1);
        return int(nodes.size()) - 1;
    }
    int find(int v) {
        if (v < 0) return v;
        while (forward[v] != v) {
            forward[v] = forward[forward[v]];
            v = forward[v];
        }
        return v;
    }
    Node& operator[](int v) { return nodes[v]; }
    const Node& operator[](int v) const { return nodes[v]; }
    bool constant(int v, int64_t& value) const {
        if (v < 0 || nodes[v].code != Code::Const) return false;
        value = nodes[v].imm;
        return true;
    }
    bool dominates(int a, int b) const {
        while (blocks[b].dominated > blocks[a].dominated)
            b = blocks[b].idom;
        return a == b;
    }
    template <class F> static void operands(Node& n, F visit) {
        if (n.a >= 0) visit(n.a);
        if (n.b >= 0) visit(n.b);
        if (n.c >= 0) visit(n.c);
        for (int& v : n.args)
            if (v >= 0) visit(v);
    }
    void analyze(); // Order, dominators and loops.
};
inline bool terminator(Code c) {
    return c >= Code::Jump;
}
// Runs only for its result, so it can be removed when unused.
inline bool pure(const Node& n) {
    return n.code < Code::Store && n.code != Code::Nop;
}
inline Type typeOf(int tag) {
    return tag == CV_VOID      ? Type::None
           : tag == CV_FLOAT   ? Type::D
           : tag == CV_FLOAT32 ? Type::S
                               : Type::I;
}
// The result and the parameters of a C function, one letter each.
template <class T> constexpr char letter() {
    if constexpr (std::is_void_v<T>)
        return 'v';
    else if constexpr (std::is_same_v<T, double>)
        return 'd';
    else
        return sizeof(T) == 8 ? 'l' : 'i';
}
template <class F> struct Signature;
template <class R, class... A> struct Signature<R(A...)> {
    static constexpr char text[]{letter<R>(), letter<A>()..., 0};
};
template <class F> constexpr const char* signatureOf() {
    return Signature<F>::text;
}
inline Mem memOf(Type t) {
    return t == Type::D ? Mem::D : t == Type::S ? Mem::S : Mem::I64;
}

// What the compiler has to know about the whole program.
struct Info {
    const Program& p;
    native::Plan plan;
    std::vector<uint32_t> sites; // First site of each function.
    std::vector<int> reserve;
    std::vector<std::vector<uint8_t>> tags;
    std::vector<uint64_t> kills;  // Alias classes that a function can write.
    std::vector<CvTag> externals; // Results.
    std::vector<int> selectors;   // Number of an interface method, by function.
    int selectorCount = 0;
    bool isolate = false; // Functions can be replaced, so nothing is inlined.
    bool limited = false; // Loops count their iterations.
    Info(const Program&, std::vector<uint32_t> sites, bool isolate);
};
// The layouts of a kernel when it is compiled for its native calling convention.
Graph build(const Info&, int function, bool kernel);
void optimize(Graph&);

// C functions that compiled code calls.
extern "C" {
void rook_jit_collect(CvContext*, const char* stack);
void rook_jit_grow(CvContext*, CvArray*, int tag);
void* rook_jit_array(CvContext*, int tag, int64_t n);
void* rook_jit_buffer(CvContext*, void* previous, int64_t capacity, size_t stride, int64_t hint);
void rook_jit_remove(CvContext*, CvArray*, int64_t);
void* rook_jit_join(CvContext*, void*, void*);
int64_t rook_jit_length(CvContext*, void*);
int64_t rook_jit_same_text(const void*, const void*);
int64_t rook_jit_same_bytes(const void*, const void*);
int64_t rook_jit_builtin(CvContext*, int64_t id, CvValue*);
// The lowest bit of the call tells whether an argument is an object.
int64_t rook_jit_external(CvContext*, int64_t call, CvValue*);
double rook_jit_random(CvContext*);
void rook_wasm_exhausted(CvContext*);
int64_t rook_wasm_interpret(CvContext*, CvCall*, int64_t function, const CvSlot*);
}
} // namespace rook::jit
