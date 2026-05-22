#include "flow.hpp"
#include <algorithm>

namespace rook::native {
namespace {
bool branch(const Ins& i) {
    return i.op == Op::Jump || i.op == Op::Unless;
}

struct ArrayAnalysis {
    const Function& f;
    const Uses& uses;
    const std::vector<int>& origins;

    // Follow only constant, singly defined locals. The caller checks that
    // initialization dominates the loop and there are no edges into it.
    int64_t constant(int r) const {
        for (int n = 0; n < 16; ++n) {
            int pc = uses.def[r];
            if (pc < 0) break;
            const auto& i = f.code[pc];
            if (i.op == Op::Int) return i.imm;
            if (i.op != Op::Move) break;
            r = i.b;
        }
        return -1;
    }

    // A zero-based, unit-step loop with an unconditional append can fill a
    // buffer in place. Reject alternate exits, backedges and modified bounds.
    int fill(Buffer& buf, int push) const {
        const auto& code = f.code;
        int head = push;
        while (head >= 0 && !branch(code[head]))
            --head;
        if (head < 2 || code[head].op != Op::Unless) return -1;
        int end = int(code[head].imm);
        if (end < push + 4 || code[end - 1].op != Op::Jump || code[end - 1].imm != head - 1)
            return -1;
        auto& test = code[head - 1];
        auto& init = code[head - 2];
        auto& step = code[end - 2];
        if (test.op != Op::LessI || code[head].a != test.a || init.op != Op::Move ||
            init.a != test.b || constant(init.b) != 0 || step.op != Op::AddI || step.a != test.b ||
            step.b != test.b || constant(step.c) != 1 || test.b < f.params ||
            uses.definitions[test.b] != 2)
            return -1;
        // A runtime length is safe if the loop bound is invariant and the
        // final counter is its exact nonnegative iteration count.
        if (uses.def[test.c] < 0 && !(test.c < f.params && uses.definitions[test.c] == 0))
            return -1;
        int64_t n = constant(test.c);
        for (size_t pc = 0; pc < code.size(); ++pc) {
            if (int(pc) == head || int(pc) == end - 1) continue;
            if (branch(code[pc]) && (int(pc) < end || code[pc].imm < end)) return -1;
            if (int(pc) < end && code[pc].op == Op::Return) return -1;
        }
        buf.counter = test.b;
        buf.limit = test.c;
        buf.length = n > 0 && uint64_t(n) <= SIZE_MAX ? size_t(n) : 0;
        return end;
    }

    // Ownership can be transferred into a record array only from a fresh,
    // single-use value. Calls that could return aliases are rejected by the
    // shared escape analysis before any buffer is emitted.
    bool fresh(int r, int pc, bool literal = false) const {
        int d = uses.def[r];
        if (d < 0 || d >= pc || uses.count[r] != 1 || (!literal && !uses.transfer(r, pc)))
            return false;
        auto op = f.code[d].op;
        return op == Op::New || op == Op::Call || op == Op::Virtual || op == Op::Dispatch;
    }

    // If any slot is replaced, a borrowed element may not survive a store.
    // Restrict such borrows to a single straight-line region, including moves.
    bool shortBorrow(int reg, int root) const {
        int start = uses.def[reg];
        if (start < 0 || uses.first[reg] <= start) return false;
        for (int pc = start + 1; pc <= uses.last[reg]; ++pc) {
            const auto& i = f.code[pc];
            if (uses.target[pc] || branch(i) || (i.op == Op::Store && origins[i.a] == root))
                return false;
        }
        return true;
    }

    bool prove(Buffer& buf, std::vector<bool>& borrowed) const {
        int root = buf.root, decl = uses.def[root];
        const auto& init = f.code[decl];
        bool records = buf.recordId >= 0;
        int push = -1;
        bool stores = false;
        for (size_t pc = 0; pc < f.code.size(); ++pc) {
            const auto& i = f.code[pc];
            if (branch(i) && (int(pc) <= decl || i.imm <= decl)) return false;
            if (i.op == Op::Push && origins[i.a] == root) {
                if (push >= 0 || (records && !fresh(i.b, pc))) return false;
                push = int(pc);
            }
            if (i.op == Op::Store && origins[i.a] == root) {
                stores = true;
                if (records && !fresh(i.c, pc)) return false;
            }
        }
        int full = decl + 1;
        if (push >= 0) {
            if (!init.args.empty() || (full = fill(buf, push)) < 0) return false;
        } else {
            if (init.args.empty()) return false;
            if (records)
                for (int r : init.args)
                    if (!fresh(r, decl, true)) return false;
            buf.length = init.args.size();
        }
        for (size_t pc = 0; pc < f.code.size(); ++pc) {
            const auto& i = f.code[pc];
            bool load = i.op == Op::Load && origins[i.b] == root;
            if (int(pc) < full && (load || (i.op == Op::Length && origins[i.b] == root) ||
                                   (i.op == Op::Store && origins[i.a] == root)))
                return false;
            if (!records) continue;
            if (load || (i.op == Op::Move && borrowed[i.b])) {
                if (uses.def[i.a] != int(pc) || (stores && !shortBorrow(i.a, root))) return false;
                borrowed[i.a] = true;
            }
        }
        return true;
    }
};

} // namespace

void planArrays(const Function& f, const Uses& uses, FunctionPlan& info, const Program& p,
                const std::unordered_map<std::string, int>& records, size_t budget) {
    if (f.code.size() > 4096 ||
        std::ranges::none_of(f.code, [](auto& i) { return i.op == Op::Array; }))
        return;
    std::vector<int> origins(f.regs.size(), -1);
    std::vector<int> roots;
    for (size_t pc = 0; pc < f.code.size(); ++pc) {
        const auto& i = f.code[pc];
        if (i.op == Op::Array && uses.def[i.a] == int(pc)) {
            origins[i.a] = i.a;
            roots.push_back(i.a);
        } else if (i.op == Op::Move && uses.def[i.a] == int(pc))
            origins[i.a] = origins[i.b];
    }
    info.arrays.resize(f.regs.size());
    info.borrowed.resize(f.regs.size());
    ArrayAnalysis analysis{f, uses, origins};
    for (int root : roots) {
        auto type = element(f.regs[root].type);
        Buffer buf;
        buf.root = root;
        size_t width = 8;
        if (!scalar(type)) {
            auto it = records.find(type);
            if (it == records.end()) continue;
            buf.recordId = it->second;
            width *= p.classes[it->second].fields.size();
        }
        std::vector<bool> borrowed(f.regs.size());
        if (!analysis.prove(buf, borrowed)) continue;
        if (buf.length > budget / width) {
            if (buf.counter < 0) continue;
            buf.length = 0;
        }
        budget -= width * buf.length;
        for (size_t j = 0; j < origins.size(); ++j) {
            if (origins[j] == root) info.arrays[j] = buf;
            if (borrowed[j]) info.borrowed[j] = true;
        }
    }
}

} // namespace rook::native
