#pragma once
#include "ir.hpp"

namespace rook::jit {
// Integer registers are numbered from 0, float registers from 32.
using Mask = uint64_t;
constexpr Mask bit(int reg) {
    return Mask(1) << reg;
}
constexpr int firstFloat = 32;

// What an instruction asks of the register allocator.
struct Needs {
    struct Use {
        int value;
        bool reg;      // Has to be in a register.
        bool late;     // Read after registers are overwritten.
        int hint = -1; // Preferred register.
    };
    std::vector<Use> uses;
    Mask clobbers = 0;
    int hint = -1;      // Preferred register of the result.
    bool slow = false;  // Has a slow path that keeps all registers.
    bool exact = false; // Needs to know which places hold nothing of use.
};
struct Target {
    std::vector<int> ints, floats; // In order of preference.
    Mask preserved;                // By a call.
    void (*needs)(const Graph&, const Node&, Needs&);
};
// A register, a stack slot, or a value that needs neither.
struct Place {
    enum Kind : uint8_t { None, Register, Slot, Constant, Address, Incoming } kind = None;
    int64_t value = 0;
    bool operator==(const Place&) const = default;
};
struct Move {
    Place from, to;
    Type type;
};
struct Allocation {
    struct Step {
        int node;
        std::vector<Move> before; // Performed at once.
        std::vector<Move> after;  // In front of a jump.
        Mask live = 0;            // Registers in use across a slow path.
        std::vector<int> idle{};  // Slots without a value, if asked for.
    };
    struct Part {
        int block;
        std::vector<Move> entry; // Performed at once.
        std::vector<Move> stores;
        std::vector<Step> steps;
    };
    std::vector<Part> parts;
    std::vector<Place> places;                // Where each node has its result.
    std::vector<std::vector<Place>> operands; // In the order of Needs::uses, by node.
    std::vector<bool> fused;                  // Comparisons that their branch performs.
    size_t slots = 0;
    Mask used = 0;
};
Allocation allocate(Graph&, const Target&);
inline bool placeless(const Node& n) {
    return n.code == Code::Const || n.code == Code::StackAddress;
}
} // namespace rook::jit
