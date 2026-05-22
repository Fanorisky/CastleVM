#pragma once
#include "rook/program.hpp"

namespace rook::native {
// Which registers can live outside the managed heap, for code generators. The analysis
// works on verified bytecode, so the C11 output and the JIT share it.
bool scalar(const std::string& type);

// Whether an instruction replaces the value of its first register.
inline bool writes(Op op) {
    switch (op) {
    case Op::Set:
    case Op::Store:
    case Op::Push:
    case Op::Remove:
    case Op::Clear:
    case Op::Jump:
    case Op::Unless:
    case Op::Return:
        return false;
    default:
        return true;
    }
}

struct Buffer {
    int root = -1;
    int recordId = -1;
    int counter = -1;
    int limit = -1;
    size_t length = 0;
    bool dynamic() const { return !length && counter >= 0; }
};

struct FunctionPlan {
    // A negative target requires runtime dispatch. A negative layout keeps
    // the register in the runtime frame (or in a scalar C local).
    std::vector<int> targets;
    std::vector<int> layout;
    std::vector<Buffer> arrays;
    std::vector<bool> borrowed;
    std::vector<bool> proven;
    size_t frames = 1, slots = 0;
    bool safe(size_t pc) const { return pc < proven.size() && proven[pc]; }
    bool array(int r) const { return size_t(r) < arrays.size() && arrays[r].root >= 0; }
    bool kernel = false;
    bool copy = false;
};

struct Plan {
    // Isolated functions make no assumption about other functions, which can then be replaced.
    explicit Plan(const Program&, bool isolate = false);
    std::vector<FunctionPlan> functions;
    // For kernels with records in their signature, when callers pass references instead.
    std::vector<FunctionPlan> managed;
    const FunctionPlan& general(int id) const {
        return managed[id].targets.empty() ? functions[id] : managed[id];
    }
    std::vector<int> kernels;
    std::vector<int> layouts;
    // Loops of a program with worker threads look for a stop request.
    bool threaded = false;
    bool stopPoint(const Function&, size_t pc) const;
};

} // namespace rook::native
