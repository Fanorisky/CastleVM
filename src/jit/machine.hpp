#pragma once
#include "allocate.hpp"
#include <algorithm>

namespace rook::jit {
// Addresses that code of every function shares.
struct Shared {
    const uint8_t* table;      // Entry points by function, twice for native kernels.
    const uint8_t* classes;    // Per class, its methods.
    const uint8_t* interfaces; // Per class, its interface methods.
    const uint8_t* interpret;  // Runs the function whose number is in the scratch register.
    int functions = 0;
};
struct Request {
    Graph& graph;
    const Shared& shared;
    const uint8_t* address; // Where the code will be.
    // Known entry points of functions that are never replaced, or null.
    const uint8_t* (*entry)(void*, int64_t);
    void* engine;
};
std::vector<uint8_t> generate(const Request&);

// Stubs at the start of the code memory.
struct Stubs {
    size_t enter, leave, lazy, interpret;
};
struct Registers {
    int64_t ints[8];
    double floats[8];
    int64_t count; // Arguments in memory.
    const int64_t* stack;
};
Stubs stubs(std::vector<uint8_t>& code);
size_t lazyEntry(std::vector<uint8_t>& code, const uint8_t* address, const uint8_t* lazy,
                 int index);
constexpr int intArguments =
#if defined(__aarch64__)
    8;
#else
    6;
#endif
constexpr int floatArguments = 8;
bool supported();

extern "C" {
[[noreturn]] void rook_jit_trap(CvContext*, CvCall*, int64_t kind, int64_t a, int64_t b);
[[noreturn]] void rook_jit_overflow(CvContext*, CvCall*);
[[noreturn]] void rook_jit_stopped(CvContext*);
void* rook_jit_cell(CvContext*, int64_t bytes);
int64_t rook_jit_to_int(CvContext*, double);
const void* rook_jit_compile(CvContext*, CvCall*, int64_t index);
int64_t rook_jit_interpret(CvContext*, CvCall*, int64_t function, Registers*);
}

// What the generators of every machine need to know about blocks and inlined calls.
struct Layout {
    const Request& request;
    Graph& g;
    Allocation alloc;
    int blockLabels = 0;
    std::vector<int> targets{};

    Layout(const Request& r, const Target& machine)
        : request(r), g(r.graph), alloc(allocate(r.graph, machine)) {}
    // Skip blocks that only jump.
    void findTargets() {
        targets.resize(g.blocks.size());
        for (size_t b = 0; b < targets.size(); ++b)
            targets[b] = int(b);
        for (auto& part : alloc.parts) {
            if (part.steps.size() != 1 || !part.entry.empty() || !part.stores.empty()) continue;
            const auto& step = part.steps[0];
            if (g[step.node].code != Code::Jump || !step.before.empty() || !step.after.empty())
                continue;
            targets[size_t(part.block)] = g.blocks[size_t(part.block)].succs[0];
        }
    }
    int target(int b) const {
        // A loop without code only holds a check that it can stop.
        for (int steps = 0; steps < 16 && targets[size_t(b)] != b; ++steps)
            b = targets[size_t(b)];
        return blockLabels + b;
    }
    void dropEmpty() {
        std::erase_if(alloc.parts, [&](auto& part) {
            return &part != alloc.parts.data() && target(part.block) != blockLabels + part.block;
        });
    }
    int depth(const Node& n) const { return g.frames[size_t(n.frame)].depth; }
};
inline bool collects(const Node& n) {
    return n.code == Code::Runtime && n.target == reinterpret_cast<const void*>(rook_jit_collect);
}
inline bool floating(Type t) {
    return t == Type::D || t == Type::S;
}

// Orders moves so that no source is overwritten before it is read.
template <class Emit, class Swap> void parallel(std::vector<Move> moves, Emit emit, Swap swap) {
    std::erase_if(moves, [](const Move& m) { return m.from == m.to; });
    auto reads = [&](const Place& p) {
        return std::ranges::any_of(moves, [&](const Move& m) { return m.from == p; });
    };
    while (!moves.empty()) {
        bool progress = false;
        for (size_t i = 0; i < moves.size(); ++i) {
            const auto move = moves[i];
            if (reads(move.to)) continue;
            moves.erase(moves.begin() + ptrdiff_t(i));
            emit(move);
            progress = true;
            break;
        }
        if (progress) continue;
        // Only cycles are left. The first move ends up in place after an exchange.
        const auto move = moves.front();
        moves.erase(moves.begin());
        swap(move);
        for (auto& other : moves) {
            if (other.from == move.to)
                other.from = move.from;
            else if (other.from == move.from)
                other.from = move.to;
        }
        std::erase_if(moves, [](const Move& m) { return m.from == m.to; });
    }
}
} // namespace rook::jit
