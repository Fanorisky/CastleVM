#include "flow.hpp"
#include <algorithm>
#include <bit>
#include <deque>

namespace rook::native {
namespace {
// A bound b represents the closed interval [0, b]. Negative numbers denote
// unknown values, including all potentially negative or wrapped results.
constexpr int64_t unknown = -1;
using Bounds = std::vector<int64_t>;

int64_t bound(const FunctionPlan& plan, const Ins& i, const Bounds& input) {
    switch (i.op) {
    case Op::Int:
        return i.imm < 0 ? unknown : i.imm;
    case Op::Move:
        return input[i.b];
    case Op::Length:
        if (!plan.array(i.b)) return unknown;
        return plan.arrays[i.b].dynamic() ? INT64_MAX : int64_t(plan.arrays[i.b].length);
    case Op::AddI:
    case Op::MulI:
    case Op::ModI:
    case Op::DivI: {
        int64_t x = input[i.b], y = input[i.c];
        if (x < 0 || y < 0) return unknown;
        if (i.op == Op::AddI) return x <= INT64_MAX - y ? x + y : unknown;
        if (i.op == Op::MulI) return !y || x <= INT64_MAX / y ? x * y : unknown;
        // A zero divisor leaves via the existing trap before writing a value.
        if (i.op == Op::ModI) return y > 0 ? std::min(x, y - 1) : unknown;
        return x;
    }
    case Op::AndI: {
        int64_t x = input[i.b], y = input[i.c];
        return x < 0 ? y : y < 0 ? x : std::min(x, y);
    }
    case Op::OrI:
    case Op::XorI: {
        int64_t x = input[i.b], y = input[i.c];
        if (x < 0 || y < 0) return unknown;
        return int64_t((uint64_t(1) << std::bit_width(uint64_t(x | y))) - 1);
    }
    case Op::ShrI:
        return input[i.b];
    default:
        return unknown;
    }
}
} // namespace

// Merge facts at basic block boundaries. Widen a growing interval on a back
// edge, then narrow it again inside the loop's strict upper-bound guard.
// An instruction can use a fact only if it holds on every incoming path.
void proveRanges(const Function& f, const Uses& uses, FunctionPlan& plan) {
    if (f.code.empty() || f.code.size() > 4096) return;
    std::vector<Bounds> incoming(f.code.size());
    std::vector<bool> reached(f.code.size()), queued(f.code.size());
    std::deque<size_t> work;
    auto merge = [&](size_t next, const Bounds& path, bool back) {
        auto& block = incoming[next];
        bool changed = !reached[next];
        if (changed) {
            reached[next] = true;
            block = path;
        } else {
            for (size_t j = 0; j < block.size(); ++j) {
                if (block[j] < 0 || (path[j] >= 0 && path[j] <= block[j])) continue;
                block[j] = path[j] < 0 ? unknown : back ? INT64_MAX : path[j];
                changed = true;
            }
        }
        if (changed && !queued[next]) {
            queued[next] = true;
            work.push_back(next);
        }
    };
    plan.proven.assign(f.code.size(), false);
    merge(0, Bounds(f.regs.size(), unknown), false);
    size_t remaining = f.code.size() * 32;
    while (!work.empty()) {
        size_t pc = work.front();
        work.pop_front();
        queued[pc] = false;
        Bounds regs = incoming[pc];
        for (;;) {
            if (!remaining--) {
                // Highly connected input may require too many joins. Every
                // check and wrapping operation remains available as a fallback.
                plan.proven.clear();
                return;
            }
            const auto& i = f.code[pc];
            if (i.op == Op::Return) break;
            if (i.op == Op::Jump || i.op == Op::Unless) {
                merge(i.imm, regs, size_t(i.imm) <= pc);
                if (i.op == Op::Jump) break;
                if (pc && !uses.target[pc]) {
                    auto& cmp = f.code[pc - 1];
                    if (cmp.op == Op::LessI && cmp.a == i.a && regs[cmp.b] >= 0 && regs[cmp.c] > 0)
                        regs[cmp.b] = std::min(regs[cmp.b], regs[cmp.c] - 1);
                }
            }
            if (i.op == Op::Load || i.op == Op::Store) {
                int array = i.op == Op::Load ? i.b : i.a;
                int index = i.op == Op::Load ? i.c : i.b;
                plan.proven[pc] = plan.array(array) && regs[index] >= 0 &&
                                  uint64_t(regs[index]) < plan.arrays[array].length;
            }
            if (i.op == Op::ShlI || i.op == Op::ShrI)
                plan.proven[pc] = regs[i.c] >= 0 && regs[i.c] <= 63;
            if (writes(i.op) && i.a >= 0) {
                regs[i.a] = bound(plan, i, regs);
                if (i.op == Op::AddI || i.op == Op::MulI) plan.proven[pc] = regs[i.a] >= 0;
            }
            if (++pc == f.code.size()) break;
            if (uses.target[pc]) {
                merge(pc, regs, false);
                break;
            }
        }
    }
}
} // namespace rook::native
