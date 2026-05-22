#pragma once
#include "rook/native.hpp"
#include <unordered_map>

namespace rook::native {

// The verifier guarantees type and definite assignment, but bytecode can be
// supplied by a host. Prove constant divisors, fresh moves and trivial copies
// from instructions, never from compiler-generated names.
struct Uses {
    std::vector<int> def, count, definitions, first, last;
    std::vector<bool> target;
    explicit Uses(const Function& f)
        : def(f.regs.size(), -1), count(f.regs.size()), definitions(f.regs.size()),
          first(f.regs.size(), int(f.code.size())), last(f.regs.size(), -1), target(f.code.size()) {
        for (int j = 0; j < f.params; ++j)
            def[j] = -2;
        for (size_t pc = 0; pc < f.code.size(); ++pc) {
            auto read = [&](int r) {
                if (size_t(r) >= count.size()) return;
                if (!count[r]++) first[r] = int(pc);
                last[r] = int(pc);
            };
            const auto& i = f.code[pc];
            if (i.op == Op::Jump || i.op == Op::Unless) target[i.imm] = true;
            if (writes(i.op) && i.a >= 0) {
                ++definitions[i.a];
                def[i.a] = def[i.a] == -1 ? int(pc) : -2;
            } else
                read(i.a);
            read(i.b);
            read(i.c);
            for (int r : i.args)
                read(r);
        }
    }

    bool transfer(int src, size_t pc) const {
        return def[src] >= 0 && size_t(def[src]) + 1 == pc && count[src] == 1 && !target[pc];
    }
};

void planArrays(const Function&, const Uses&, FunctionPlan&, const Program&,
                const std::unordered_map<std::string, int>& records, size_t budget);
void proveRanges(const Function&, const Uses&, FunctionPlan&);
} // namespace rook::native
