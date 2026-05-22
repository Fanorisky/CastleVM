#include "ir.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>

#ifdef CASTLE_JIT
namespace rook::jit {
void Graph::analyze() {
    for (auto& b : blocks)
        b.idom = b.order = b.loop = b.outer = -1;
    order.clear();
    std::vector<std::pair<int, size_t>> stack{{0, 0}};
    std::vector<bool> seen(blocks.size());
    seen[0] = true;
    while (!stack.empty()) {
        auto& [b, next] = stack.back();
        if (next == blocks[b].succs.size()) {
            order.push_back(b);
            stack.pop_back();
            continue;
        }
        // Visit the taken side last, so that it follows its branch.
        const auto& succs = blocks[b].succs;
        const int to = succs[succs.size() - 1 - next++];
        if (seen[to]) continue;
        seen[to] = true;
        stack.push_back({to, 0});
    }
    std::ranges::reverse(order);
    for (size_t i = 0; i < order.size(); ++i)
        blocks[order[i]].order = int(i);
    // Forget edges from code that can no longer run.
    for (int b : order) {
        auto& preds = blocks[b].preds;
        for (size_t i = preds.size(); i-- > 0;) {
            if (seen[preds[i]]) continue;
            preds.erase(preds.begin() + ptrdiff_t(i));
            for (int phi : blocks[b].phis)
                nodes[phi].args.erase(nodes[phi].args.begin() + ptrdiff_t(i));
        }
    }
    blocks[0].idom = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (int b : order) {
            if (!b) continue;
            int idom = -1;
            for (int pred : blocks[b].preds) {
                if (blocks[pred].idom < 0) continue;
                if (idom < 0) {
                    idom = pred;
                    continue;
                }
                int x = pred;
                while (x != idom) {
                    while (blocks[x].order > blocks[idom].order)
                        x = blocks[x].idom;
                    while (blocks[idom].order > blocks[x].order)
                        idom = blocks[idom].idom;
                }
            }
            if (blocks[b].idom != idom) {
                blocks[b].idom = idom;
                changed = true;
            }
        }
    }
    for (int b : order) {
        blocks[b].dominated = b ? blocks[blocks[b].idom].dominated + 1 : 0;
        blocks[b].depth = 0;
        blocks[b].kills = 0;
    }
    // Inner loops first, because their headers come later.
    for (size_t i = order.size(); i-- > 0;) {
        const int head = order[i];
        std::vector<int> work;
        bool natural = true;
        for (int pred : blocks[head].preds) {
            if (blocks[pred].order < blocks[head].order) continue;
            natural &= dominates(head, pred);
            work.push_back(pred);
        }
        if (work.empty()) continue;
        if (!natural) {
            // A coroutine that continues inside a loop. Nothing is known about memory here.
            blocks[head].kills = ~uint64_t(0);
            continue;
        }
        std::vector<bool> member(blocks.size());
        member[head] = true;
        ++blocks[head].depth;
        if (blocks[head].loop < 0) blocks[head].loop = head;
        while (!work.empty()) {
            const int b = work.back();
            work.pop_back();
            if (member[b]) continue;
            member[b] = true;
            ++blocks[b].depth;
            if (blocks[b].loop < 0) blocks[b].loop = head;
            for (int pred : blocks[b].preds)
                work.push_back(pred);
        }
        for (int b : order) {
            if (!member[b]) continue;
            for (int v : blocks[b].nodes)
                blocks[head].kills |= nodes[v].kills;
            if (b != head && blocks[b].loop == b && blocks[b].outer < 0) blocks[b].outer = head;
        }
    }
}

namespace {
__extension__ using Wide = __int128;
struct Range {
    int64_t lo = INT64_MIN, hi = INT64_MAX;
    bool empty() const { return lo > hi; }
};
struct Optimizer {
    Graph& g;

    bool inLoop(int b, int head) const {
        for (int l = g.blocks[b].loop; l >= 0; l = g.blocks[l].outer)
            if (l == head) return true;
        return false;
    }
    // Resolve replaced operands, fold decided branches and join blocks that follow each other.
    void clean() {
        for (int b : g.order.empty() ? all() : g.order) {
            auto& block = g.blocks[b];
            for (int v : block.phis)
                for (int& arg : g[v].args)
                    arg = g.find(arg);
            for (int v : block.nodes)
                Graph::operands(g[v], [&](int& x) { x = g.find(x); });
            if (block.nodes.empty()) continue;
            auto& last = g[block.nodes.back()];
            int64_t known;
            if (last.code == Code::Branch && g.constant(last.a, known)) {
                const int dead = block.succs[known ? 1 : 0];
                block.succs = {block.succs[known ? 0 : 1]};
                last.code = Code::Jump;
                last.a = -1;
                removeEdge(b, dead);
            }
        }
        g.analyze();
        // Remove phis that a missing edge has made trivial.
        for (bool changed = true; changed;) {
            changed = false;
            for (int b : g.order)
                std::erase_if(g.blocks[b].phis, [&](int v) {
                    if (g.find(v) != v) return true;
                    int same = -1;
                    for (int arg : g[v].args) {
                        arg = g.find(arg);
                        if (arg == v || arg == same) continue;
                        if (same >= 0) return false;
                        same = arg;
                    }
                    if (same < 0) return false;
                    g.forward[v] = same;
                    changed = true;
                    return true;
                });
        }
        bool joined = false;
        for (int b : g.order) {
            auto& block = g.blocks[b];
            if (block.order < 0) continue;
            while (block.succs.size() == 1) {
                const int next = block.succs[0];
                auto& other = g.blocks[next];
                if (other.preds.size() != 1 || next == b || !other.phis.empty()) break;
                block.nodes.pop_back();
                for (int v : other.nodes)
                    g[v].block = b;
                block.nodes.insert(block.nodes.end(), other.nodes.begin(), other.nodes.end());
                block.succs = other.succs;
                other.order = -1;
                other.nodes.clear();
                other.succs.clear();
                other.preds.clear();
                for (int s : block.succs)
                    std::ranges::replace(g.blocks[s].preds, next, b);
                joined = true;
            }
        }
        if (joined) g.analyze();
        for (int b : g.order) {
            auto& block = g.blocks[b];
            for (int v : block.phis)
                for (int& arg : g[v].args)
                    arg = g.find(arg);
            for (int v : block.nodes)
                Graph::operands(g[v], [&](int& x) { x = g.find(x); });
        }
    }
    std::vector<int> all() const {
        std::vector<int> ids;
        for (int b = 0; b < int(g.blocks.size()); ++b)
            ids.push_back(b);
        return ids;
    }
    void removeEdge(int from, int to) {
        auto& block = g.blocks[to];
        const auto at = std::ranges::find(block.preds, from) - block.preds.begin();
        block.preds.erase(block.preds.begin() + at);
        for (int phi : block.phis)
            g[phi].args.erase(g[phi].args.begin() + at);
    }
    int newBlock() {
        g.blocks.emplace_back();
        return int(g.blocks.size()) - 1;
    }
    int jump(int from) {
        Node n;
        n.code = Code::Jump;
        n.block = from;
        const int v = g.add(std::move(n));
        g.blocks[from].nodes.push_back(v);
        return v;
    }
    // Give each loop a block of its own to move code to.
    void preheaders() {
        bool changed = false;
        for (int head : std::vector<int>(g.order)) {
            if (g.blocks[head].loop != head) continue;
            std::vector<int> outside;
            for (int pred : g.blocks[head].preds)
                if (!inLoop(pred, head)) outside.push_back(pred);
            if (outside.size() == 1 && g.blocks[outside[0]].succs.size() == 1) continue;
            const int pre = newBlock();
            auto& block = g.blocks[head];
            std::vector<size_t> positions;
            for (size_t i = 0; i < block.preds.size(); ++i)
                if (std::ranges::find(outside, block.preds[i]) != outside.end())
                    positions.push_back(i);
            for (int phi : block.phis) {
                int value = g[phi].args[positions[0]];
                if (positions.size() > 1) {
                    Node n;
                    n.code = Code::Phi;
                    n.type = g[phi].type;
                    n.block = pre;
                    for (size_t i : positions)
                        n.args.push_back(g[phi].args[i]);
                    value = g.add(std::move(n));
                    g.blocks[pre].phis.push_back(value);
                }
                for (size_t i = positions.size(); i-- > 0;)
                    g[phi].args.erase(g[phi].args.begin() + ptrdiff_t(positions[i]));
                g[phi].args.push_back(value);
            }
            for (size_t i = positions.size(); i-- > 0;)
                block.preds.erase(block.preds.begin() + ptrdiff_t(positions[i]));
            block.preds.push_back(pre);
            for (int from : outside)
                std::ranges::replace(g.blocks[from].succs, head, pre);
            g.blocks[pre].preds = outside;
            g.blocks[pre].succs = {head};
            jump(pre);
            changed = true;
        }
        if (changed) g.analyze();
    }

    // Value numbering.
    struct Key {
        std::array<int64_t, 6> k;
        bool operator==(const Key&) const = default;
    };
    struct Hash {
        size_t operator()(const Key& key) const {
            uint64_t h = 0;
            for (auto v : key.k)
                h = (h ^ uint64_t(v)) * 0x9e3779b97f4a7c15ULL, h ^= h >> 29;
            return size_t(h);
        }
    };
    using Versions = std::array<int, 64>;
    std::unordered_multimap<Key, std::pair<int, int>, Hash> table{};
    std::unordered_map<int64_t, int> constants[4]{};
    int block = 0;

    int constant(int64_t bits, Type t) {
        auto [it, fresh] = constants[int(t)].emplace(bits, 0);
        if (fresh) {
            Node n;
            n.code = Code::Const;
            n.type = t;
            n.imm = bits;
            it->second = g.add(std::move(n));
        }
        return it->second;
    }
    Key key(const Node& n, int version) const {
        return {{int64_t(n.code) | int64_t(n.type) << 8 | int64_t(n.cond) << 16 |
                     int64_t(n.negate) << 24 | int64_t(n.mem) << 32 | int64_t(n.scale) << 40 |
                     int64_t(n.trap) << 48,
                 int64_t(n.a) << 32 | uint32_t(n.b), n.imm,
                 int64_t(n.alias) << 32 | uint32_t(version),
                 int64_t(reinterpret_cast<uintptr_t>(n.target)), 0}};
    }
    int lookup(const Key& k) const {
        auto [first, last] = table.equal_range(k);
        for (; first != last; ++first)
            if (g.dominates(first->second.second, block)) return first->second.first;
        return -1;
    }
    static double number(int64_t bits, Type t) {
        return t == Type::S ? double(std::bit_cast<float>(uint32_t(bits)))
                            : std::bit_cast<double>(bits);
    }
    static int64_t bits(double v, Type t) {
        return t == Type::S ? int64_t(std::bit_cast<uint32_t>(float(v)))
                            : std::bit_cast<int64_t>(v);
    }
    static bool holds(Cond c, int64_t x, int64_t y) {
        switch (c) {
        case Cond::Eq:
            return x == y;
        case Cond::Ne:
            return x != y;
        case Cond::Lt:
            return x < y;
        case Cond::Le:
            return x <= y;
        case Cond::Gt:
            return x > y;
        case Cond::Ge:
            return x >= y;
        case Cond::Below:
            return uint64_t(x) < uint64_t(y);
        case Cond::BelowEqual:
            return uint64_t(x) <= uint64_t(y);
        case Cond::Above:
            return uint64_t(x) > uint64_t(y);
        default:
            return uint64_t(x) >= uint64_t(y);
        }
    }
    static bool holds(Cond c, double x, double y) {
        switch (c) {
        case Cond::Eq:
            return x == y;
        case Cond::Ne:
            return x != y;
        case Cond::Lt:
            return x < y;
        case Cond::Le:
            return x <= y;
        case Cond::Gt:
            return x > y;
        default:
            return x >= y;
        }
    }
    // Returns a value that can replace the node, or -1. The node itself can change as well.
    int fold(Node& n) {
        int64_t x = 0, y = 0;
        const bool cx = g.constant(n.a, x), cy = g.constant(n.b, y);
        auto integer = [&](uint64_t v) { return constant(int64_t(v), Type::I); };
        switch (n.code) {
        case Code::Add:
            if (cx && cy) return integer(uint64_t(x) + uint64_t(y));
            if (cx) {
                std::swap(n.a, n.b);
                return x ? -1 : n.a;
            }
            if (cy && !y) return n.a;
            if (int64_t inner; cy && g[n.a].code == Code::Add && g.constant(g[n.a].b, inner)) {
                n.b = integer(uint64_t(inner) + uint64_t(y));
                n.a = g[n.a].a;
            }
            return -1;
        case Code::Sub:
            if (cx && cy) return integer(uint64_t(x) - uint64_t(y));
            if (n.a == n.b) return integer(0);
            if (cy) {
                n.code = Code::Add;
                n.b = integer(0 - uint64_t(y));
                return fold(n);
            }
            return -1;
        case Code::Mul:
            if (cx && cy) return integer(uint64_t(x) * uint64_t(y));
            if (cx) {
                std::swap(n.a, n.b);
                std::swap(x, y);
            }
            if (!cx && !cy) return -1;
            if (!y) return integer(0);
            if (y == 1) return n.a;
            if (std::has_single_bit(uint64_t(y))) {
                n.code = Code::Shl;
                n.b = integer(uint64_t(std::countr_zero(uint64_t(y))));
            }
            return -1;
        case Code::And:
            if (cx && cy) return integer(uint64_t(x & y));
            if (cx) std::swap(n.a, n.b);
            return n.a == n.b ? n.a : -1;
        case Code::Or:
            if (cx && cy) return integer(uint64_t(x | y));
            if (cx) std::swap(n.a, n.b);
            return n.a == n.b ? n.a : -1;
        case Code::Xor:
            if (cx && cy) return integer(uint64_t(x ^ y));
            if (cx) std::swap(n.a, n.b);
            return n.a == n.b ? integer(0) : -1;
        case Code::Shl:
        case Code::Sar:
        case Code::Shr:
            if (!cy) return -1;
            if (!(y & 63)) return n.a;
            if (cx)
                return integer(n.code == Code::Shl   ? uint64_t(x) << (y & 63)
                               : n.code == Code::Sar ? uint64_t(x >> (y & 63))
                                                     : uint64_t(x) >> (y & 63));
            return -1;
        case Code::Neg:
            return cx ? integer(0 - uint64_t(x)) : -1;
        case Code::Div:
        case Code::Mod:
            if (!cy || !y) return -1;
            if (y == 1) return n.code == Code::Div ? n.a : integer(0);
            if (y == -1) {
                if (n.code == Code::Mod) return integer(0);
                n.code = Code::Neg;
                n.b = -1;
                return fold(n);
            }
            if (!cx) return -1;
            return integer(uint64_t(n.code == Code::Div ? x / y : x % y));
        case Code::IntToFloat:
            return cx ? constant(bits(double(x), Type::D), Type::D) : -1;
        case Code::Widen:
            return cx ? constant(bits(number(x, Type::S), Type::D), Type::D) : -1;
        case Code::Narrow:
            return cx ? constant(bits(double(cv_narrow(number(x, Type::D))), Type::S), Type::S)
                      : -1;
        case Code::Bits:
            return cx ? constant(n.type == Type::S ? int64_t(uint32_t(x)) : x, n.type) : -1;
        case Code::FNeg:
            if (!cx) return -1;
            return constant(n.type == Type::S ? int64_t(uint32_t(x) ^ 0x80000000u)
                                              : int64_t(uint64_t(x) ^ uint64_t(1) << 63),
                            n.type);
        case Code::FAdd:
        case Code::FSub:
        case Code::FMul:
        case Code::FDiv: {
            if (!cx || !cy) return -1;
            const double p = number(x, n.type), q = number(y, n.type);
            if (n.code == Code::FDiv && !q) return -1;
            const double v = n.code == Code::FAdd   ? p + q
                             : n.code == Code::FSub ? p - q
                             : n.code == Code::FMul ? p * q
                                                    : p / q;
            // A NaN can differ in its sign between machines.
            if (std::isnan(v)) return -1;
            if (n.type == Type::S) {
                const float a = float(p), b = float(q);
                const float r = n.code == Code::FAdd   ? a + b
                                : n.code == Code::FSub ? a - b
                                : n.code == Code::FMul ? a * b
                                                       : a / b;
                return constant(int64_t(std::bit_cast<uint32_t>(r)), Type::S);
            }
            return constant(bits(v, Type::D), Type::D);
        }
        case Code::Compare: {
            const Type t = g[n.a].type;
            if (t != Type::I) {
                if (!cx || !cy) return -1;
                return integer(holds(n.cond, number(x, t), number(y, t)) != n.negate);
            }
            if (cx && cy) return integer(holds(n.cond, x, y));
            if (cx) {
                std::swap(n.a, n.b);
                std::swap(x, y);
                n.cond = swapped(n.cond);
            }
            if (n.a == n.b) return integer(holds(n.cond, int64_t(0), int64_t(0)));
            // A test of another comparison.
            if ((cx || cy) && !y && (n.cond == Cond::Eq || n.cond == Cond::Ne) &&
                g[n.a].code == Code::Compare) {
                if (n.cond == Cond::Ne) return n.a;
                const auto& inner = g[n.a];
                n.a = inner.a;
                n.b = inner.b;
                n.negate = inner.negate;
                n.cond = inner.cond;
                if (g[n.a].type == Type::I)
                    n.cond = invert(n.cond);
                else
                    n.negate = !n.negate;
            }
            return -1;
        }
        default:
            return -1;
        }
    }
    void numbering() {
        std::vector<Versions> leaving(g.blocks.size());
        int next = 1;
        for (int v = 0, count = int(g.nodes.size()); v < count; ++v)
            if (g[v].code == Code::Const && g.find(v) == v)
                if (const int same = constant(g[v].imm, g[v].type); same != v) g.forward[v] = same;
        for (int b : g.order) {
            block = b;
            auto& at = g.blocks[b];
            Versions versions{};
            if (b) {
                for (int c = 0; c < 64; ++c) {
                    bool same = true, first = true;
                    for (int pred : at.preds) {
                        if (g.blocks[pred].order >= at.order) {
                            same &= !(at.kills & alias::bit(c));
                            continue;
                        }
                        if (first)
                            versions[c] = leaving[pred][c];
                        else
                            same &= versions[c] == leaving[pred][c];
                        first = false;
                    }
                    if (!same) versions[c] = next++;
                }
                // A branch decides its condition on both sides.
                if (at.preds.size() == 1) {
                    auto& from = g.blocks[at.preds[0]];
                    const auto& last = g[from.nodes.back()];
                    if (last.code == Code::Branch && from.succs[0] != from.succs[1]) {
                        Node fact;
                        fact.code = Code::Branch;
                        fact.a = g.find(last.a);
                        table.emplace(key(fact, 0),
                                      std::pair(constant(from.succs[0] == b, Type::I), b));
                    }
                }
            }
            for (int& v : at.nodes) {
                Graph::operands(g[v], [&](int& x) { x = g.find(x); });
                if (g[v].code == Code::Const) {
                    v = -1;
                    continue;
                }
                if (const int r = foldNode(v); r >= 0) {
                    g.forward[v] = r;
                    v = -1;
                    continue;
                }
                Node n = g[v];
                const auto known = [&](int x) {
                    Node fact;
                    fact.code = Code::Branch;
                    fact.a = x;
                    return lookup(key(fact, 0));
                };
                if (n.code == Code::Load) {
                    const auto k = key(n, versions[n.alias]);
                    if (const int same = lookup(k); same >= 0) {
                        g.forward[v] = same;
                        v = -1;
                    } else {
                        table.emplace(k, std::pair(v, b));
                    }
                } else if (n.code == Code::Store) {
                    versions[n.alias] = n.kills ? next++ : versions[n.alias];
                    if (n.mem == Mem::I32) continue;
                    Node load;
                    load.code = Code::Load;
                    load.type = g[n.c].type;
                    load.mem = n.mem;
                    load.a = n.a;
                    load.b = n.b;
                    load.scale = n.scale;
                    load.imm = n.imm;
                    load.alias = n.alias;
                    table.emplace(key(load, versions[n.alias]), std::pair(n.c, b));
                    if (n.mem == Mem::I64 && pointer != Mem::I64) {
                        load.mem = pointer;
                        table.emplace(key(load, versions[n.alias]), std::pair(n.c, b));
                    }
                } else if (n.code == Code::Check) {
                    int64_t x, y;
                    if (g[n.a].type == Type::I && g.constant(n.a, x) && g.constant(n.b, y) &&
                        holds(n.cond, x, y)) {
                        v = -1;
                        continue;
                    }
                    const auto k = key(n, 0);
                    if (lookup(k) >= 0)
                        v = -1;
                    else
                        table.emplace(k, std::pair(v, b));
                } else if (n.code == Code::Branch) {
                    if (const int value = known(n.a); value >= 0) g[v].a = value;
                } else if (n.code == Code::Runtime && !n.imm && !n.kills && n.args.size() <= 2) {
                    n.a = n.args[0];
                    n.b = n.args.size() > 1 ? n.args[1] : -1;
                    const auto k = key(n, 0);
                    if (const int same = lookup(k); same >= 0) {
                        g.forward[v] = same;
                        v = -1;
                    } else {
                        table.emplace(k, std::pair(v, b));
                    }
                } else if (pure(n) && n.code != Code::Param) {
                    if (n.code == Code::Compare)
                        if (const int value = known(v); value >= 0) {
                            g.forward[v] = value;
                            v = -1;
                            continue;
                        }
                    const bool commutes = n.code == Code::Add || n.code == Code::Mul ||
                                          n.code == Code::And || n.code == Code::Or ||
                                          n.code == Code::Xor || n.code == Code::FAdd ||
                                          n.code == Code::FMul;
                    int64_t ignored;
                    if (commutes && n.a > n.b && !g.constant(n.b, ignored)) std::swap(n.a, n.b);
                    const auto k = key(n, 0);
                    if (const int same = lookup(k); same >= 0) {
                        g.forward[v] = same;
                        const int value = known(same);
                        if (value >= 0) g.forward[v] = value;
                        v = -1;
                    } else {
                        table.emplace(k, std::pair(v, b));
                    }
                } else if (n.kills) {
                    for (int c = 0; c < 64; ++c)
                        if (n.kills & alias::bit(c)) versions[c] = next++;
                }
            }
            std::erase(at.nodes, -1);
            leaving[b] = versions;
        }
    }
    // The node table can grow while a node is folded.
    int foldNode(int v) {
        Node n = g[v];
        const int r = pure(n) ? fold(n) : -1;
        g[v] = std::move(n);
        return r;
    }

    // Move values that a loop computes again and again in front of it.
    void hoist() {
        for (size_t i = g.order.size(); i-- > 0;) {
            const int head = g.order[i];
            if (g.blocks[head].loop != head) continue;
            int pre = -1;
            for (int pred : g.blocks[head].preds)
                if (!inLoop(pred, head)) pre = pred;
            auto outside = [&](int v) {
                return g[v].code == Code::Const || !inLoop(g[v].block, head);
            };
            // The address is valid even when the loop skips the access.
            auto present = [&](int v) {
                if (v < 0) return true;
                const auto code = g[v].code;
                return code != Code::Const &&
                       !(g.task && (code == Code::Load || code == Code::Phi));
            };
            for (int b : g.order) {
                if (!inLoop(b, head)) continue;
                auto& nodes = g.blocks[b].nodes;
                for (int& v : nodes) {
                    auto& n = g[v];
                    bool move = false;
                    int64_t divisor;
                    if (n.code == Code::Load)
                        move = present(n.a) && !(g.blocks[head].kills & alias::bit(n.alias)) &&
                               (n.alias <= alias::shape || n.alias == alias::constant);
                    else if (n.code == Code::Div || n.code == Code::Mod)
                        move = g.constant(n.b, divisor) && divisor;
                    else if (n.code == Code::Runtime)
                        move = !n.imm && !n.kills && n.type == Type::D;
                    else
                        move = pure(n) && n.code != Code::Compare && n.code != Code::StackAddress;
                    if (!move) continue;
                    Graph::operands(n, [&](int& x) { move &= outside(x); });
                    if (!move) continue;
                    n.block = pre;
                    auto& target = g.blocks[pre].nodes;
                    target.insert(target.end() - 1, v);
                    v = -1;
                }
                std::erase(nodes, -1);
            }
        }
    }

    // Ranges of integers.
    std::unordered_map<int, Range> ranges{};
    bool solving = false;
    // Assume nothing can happen, and add what does until nothing changes. It finds bounds that
    // hold because of themselves, such as those of a hash in a loop.
    void infer() {
        const auto each = [&](auto visit) {
            for (int b : g.order)
                for (const auto* list : {&g.blocks[b].phis, &g.blocks[b].nodes})
                    for (int v : *list)
                        if (g[v].type == Type::I && g[v].code != Code::Const) visit(v);
        };
        each([&](int v) { ranges[v] = {INT64_MAX, INT64_MIN}; });
        std::vector<uint8_t> growth(g.nodes.size());
        solving = true;
        for (bool changed = true; changed;) {
            changed = false;
            each([&](int v) {
                auto next = compute(v);
                auto& known = ranges[v];
                if (next.empty() || (next.lo >= known.lo && next.hi <= known.hi)) return;
                next = {std::min(next.lo, known.lo), std::max(next.hi, known.hi)};
                if (!known.empty() && ++growth[size_t(v)] > 4) {
                    if (next.lo < known.lo) next.lo = next.lo >= 0 ? 0 : INT64_MIN;
                    if (next.hi > known.hi) next.hi = INT64_MAX;
                }
                known = next;
                changed = true;
            });
        }
        solving = false;
        std::erase_if(ranges, [](const auto& item) { return item.second.empty(); });
    }
    // What a branch on the way into a block says about a value.
    template <class F> void facts(int from, int to, F visit) const {
        for (int steps = 0; steps < 4; ++steps) {
            const auto& block = g.blocks[from];
            const auto& last = g[block.nodes.back()];
            if (last.code == Code::Branch && block.succs[0] != block.succs[1]) {
                const auto& test = g[last.a];
                if (test.code == Code::Compare && g[test.a].type == Type::I)
                    visit(block.succs[0] == to ? test.cond : invert(test.cond), test.a, test.b);
            }
            if (block.preds.size() != 1) return;
            to = from;
            from = block.preds[0];
        }
    }
    static bool less(Cond c) { return c == Cond::Lt; }
    Range range(int v) {
        int64_t k;
        if (g.constant(v, k)) return {k, k};
        if (auto it = ranges.find(v); it != ranges.end()) return it->second;
        if (solving) return {};
        ranges[v] = {};
        const auto r = compute(v);
        ranges[v] = r;
        return r;
    }
    Range compute(int v) {
        const auto& n = g[v];
        constexpr Range full;
        int64_t k;
        auto pick = [](Wide lo, Wide hi) {
            return lo < INT64_MIN || hi > INT64_MAX ? Range{} : Range{int64_t(lo), int64_t(hi)};
        };
        switch (n.code) {
        case Code::Add:
        case Code::Sub:
        case Code::Mul:
        case Code::Shl:
        case Code::Shr:
        case Code::Sar:
        case Code::And:
        case Code::Or:
        case Code::Xor:
        case Code::Mod:
        case Code::Div:
            if (const auto x = range(n.a); x.empty()) return x;
            if (const auto y = range(n.b); y.empty()) return y;
            break;
        default:
            break;
        }
        switch (n.code) {
        case Code::Phi:
            return phi(v);
        case Code::Compare:
            return {0, 1};
        case Code::Load:
            if (n.mem == Mem::U8) return {0, 255};
            if (n.alias == alias::shape && n.imm == offsetof(CvArray, length))
                return {0, int64_t(1) << 48};
            return full;
        case Code::Add: {
            const auto x = range(n.a), y = range(n.b);
            return pick(Wide(x.lo) + y.lo, Wide(x.hi) + y.hi);
        }
        case Code::Sub: {
            const auto x = range(n.a), y = range(n.b);
            return pick(Wide(x.lo) - y.hi, Wide(x.hi) - y.lo);
        }
        case Code::Mul: {
            const auto x = range(n.a), y = range(n.b);
            const Wide all[]{Wide(x.lo) * y.lo, Wide(x.lo) * y.hi, Wide(x.hi) * y.lo,
                             Wide(x.hi) * y.hi};
            return pick(std::min({all[0], all[1], all[2], all[3]}),
                        std::max({all[0], all[1], all[2], all[3]}));
        }
        case Code::Shl:
            if (g.constant(n.b, k)) {
                const auto x = range(n.a);
                return pick(Wide(x.lo) * (Wide(1) << (k & 63)), Wide(x.hi) * (Wide(1) << (k & 63)));
            }
            return full;
        case Code::Sar:
            if (g.constant(n.b, k)) {
                const auto x = range(n.a);
                return {x.lo >> (k & 63), x.hi >> (k & 63)};
            }
            return full;
        case Code::Shr:
            if (g.constant(n.b, k) && (k & 63)) {
                const auto x = range(n.a);
                if (x.lo >= 0) return {x.lo >> (k & 63), x.hi >> (k & 63)};
                return {0, int64_t(UINT64_MAX >> (k & 63))};
            }
            return full;
        case Code::Or:
        case Code::Xor: {
            const auto x = range(n.a), y = range(n.b);
            if (x.lo < 0 || y.lo < 0) return full;
            const int bits = std::bit_width(uint64_t(x.hi | y.hi));
            return {0, int64_t((uint64_t(1) << bits) - 1)};
        }
        case Code::And:
            if (g.constant(n.b, k) && k >= 0) {
                const auto x = range(n.a);
                return {0, x.lo >= 0 ? std::min(x.hi, k) : k};
            }
            return full;
        case Code::Mod:
            if (g.constant(n.b, k) && k && k != INT64_MIN) {
                const auto x = range(n.a);
                const int64_t limit = (k < 0 ? -k : k) - 1;
                return {x.lo >= 0 ? 0 : std::max(x.lo, -limit),
                        x.hi <= 0 ? 0 : std::min(x.hi, limit)};
            }
            return full;
        case Code::Div:
            if (g.constant(n.b, k) && k > 0) {
                const auto x = range(n.a);
                return {x.lo / k, x.hi / k};
            }
            return full;
        default:
            return full;
        }
    }
    Range phi(int v) {
        const auto& n = g[v];
        const int b = n.block;
        const auto& at = g.blocks[b];
        Range result{INT64_MAX, INT64_MIN};
        for (size_t i = 0; i < n.args.size(); ++i) {
            const int arg = n.args[i], pred = at.preds[i];
            const auto bounded = [&](Range r, bool& above, bool& below) {
                facts(pred, b, [&](Cond c, int x, int y) {
                    if (y == arg) {
                        std::swap(x, y);
                        c = swapped(c);
                    }
                    if (x != arg || x == y) return;
                    const auto limit = y == v ? Range{} : range(y);
                    if (c == Cond::Lt && limit.hi != INT64_MIN)
                        r.hi = std::min(r.hi, limit.hi - 1), above = true;
                    if (c == Cond::Le || c == Cond::Eq)
                        r.hi = std::min(r.hi, limit.hi), above = true;
                    if (c == Cond::Gt && limit.lo != INT64_MAX)
                        r.lo = std::max(r.lo, limit.lo + 1), below = true;
                    if (c == Cond::Ge || c == Cond::Eq)
                        r.lo = std::max(r.lo, limit.lo), below = true;
                });
                return r;
            };
            bool above = false, below = false;
            int64_t step = 0;
            Range r;
            if (g.blocks[pred].order >= at.order && g[arg].code == Code::Add && g[arg].a == v &&
                g.constant(g[arg].b, step)) {
                // A counter that a test bounds on every way around the loop. The value before
                // the step stays inside the bound as well, so it cannot wrap.
                r = bounded({}, above, below);
                if (step > 0 && above && r.hi <= INT64_MAX - step) {
                    result.hi = std::max(result.hi, r.hi);
                    continue;
                }
                if (step < 0 && below && r.lo >= INT64_MIN - step) {
                    result.lo = std::min(result.lo, r.lo);
                    continue;
                }
            }
            r = range(arg);
            if (r.empty()) continue;
            r = bounded(r, above, below);
            result.lo = std::min(result.lo, r.lo);
            result.hi = std::max(result.hi, r.hi);
        }
        return result;
    }
    // Every way into the block of a value has compared it with the bound.
    bool guarded(int v, int bound, int at) {
        for (int b = at, steps = 0; b && steps < 32; b = g.blocks[b].idom, ++steps) {
            bool found = false;
            if (g.blocks[b].preds.size() == 1)
                facts(g.blocks[b].preds[0], b, [&](Cond c, int x, int y) {
                    found |= (c == Cond::Lt && x == v && y == bound) ||
                             (c == Cond::Gt && x == bound && y == v);
                });
            if (found) return true;
        }
        const auto& n = g[v];
        if (n.code != Code::Phi) return false;
        if (g[bound].code != Code::Const && !g.dominates(g[bound].block, n.block)) return false;
        for (size_t i = 0; i < n.args.size(); ++i) {
            bool found = false;
            const int arg = n.args[i];
            facts(g.blocks[n.block].preds[i], n.block, [&](Cond c, int x, int y) {
                found |= (c == Cond::Lt && x == arg && y == bound) ||
                         (c == Cond::Gt && x == bound && y == arg);
            });
            const auto r = range(arg), limit = range(bound);
            if (!found && r.hi >= limit.lo) return false;
        }
        return true;
    }
    int insert(std::vector<int>& out, Code code, int a, int b, int at) {
        Node n;
        n.code = code;
        n.type = Type::I;
        n.a = a;
        n.b = b;
        n.block = at;
        if (const int r = fold(n); r >= 0) return r;
        out.push_back(g.add(std::move(n)));
        return out.back();
    }
    int divide(std::vector<int>& out, int v, int at) {
        const auto n = g[v];
        int64_t d;
        if (!g.constant(n.b, d) || d == INT64_MIN || !d) return -1;
        const bool remainder = n.code == Code::Mod, negative = d < 0;
        const uint64_t m = negative ? 0 - uint64_t(d) : uint64_t(d);
        const bool positive = range(n.a).lo >= 0;
        auto integer = [&](int64_t k) { return constant(k, Type::I); };
        int quotient;
        if (std::has_single_bit(m)) {
            const int shift = std::countr_zero(m);
            int value = n.a, bias = -1;
            if (!positive) {
                bias = insert(out, Code::Shr, insert(out, Code::Sar, n.a, integer(63), at),
                              integer(64 - shift), at);
                value = insert(out, Code::Add, n.a, bias, at);
            }
            if (remainder) {
                const int masked = insert(out, Code::And, value, integer(int64_t(m - 1)), at);
                return positive ? masked : insert(out, Code::Sub, masked, bias, at);
            }
            quotient = insert(out, Code::Sar, value, integer(shift), at);
        } else if (wasm) {
            return -1; // It cannot multiply to 128 bits.
        } else {
            // Hacker's Delight, 10-1.
            const uint64_t two63 = uint64_t(1) << 63, anc = two63 - 1 - two63 % m;
            int p = 63;
            uint64_t q1 = two63 / anc, r1 = two63 - q1 * anc, q2 = two63 / m, r2 = two63 - q2 * m,
                     delta;
            do {
                ++p;
                q1 *= 2, r1 *= 2;
                if (r1 >= anc) ++q1, r1 -= anc;
                q2 *= 2, r2 *= 2;
                if (r2 >= m) ++q2, r2 -= m;
                delta = m - r2;
            } while (q1 < delta || (q1 == delta && !r1));
            const auto magic = int64_t(q2 + 1);
            quotient = insert(out, Code::MulHigh, n.a, integer(magic), at);
            if (magic < 0) quotient = insert(out, Code::Add, quotient, n.a, at);
            quotient = insert(out, Code::Sar, quotient, integer(p - 64), at);
            if (!positive)
                quotient = insert(out, Code::Add, quotient,
                                  insert(out, Code::Shr, n.a, integer(63), at), at);
        }
        if (remainder)
            return insert(out, Code::Sub, n.a,
                          insert(out, Code::Mul, quotient, integer(int64_t(m)), at), at);
        return negative ? insert(out, Code::Neg, quotient, -1, at) : quotient;
    }
    void reduce() {
        infer();
        for (int b : g.order) {
            const auto nodes = g.blocks[b].nodes; // Facts still read the block.
            std::vector<int> out;
            for (int v : nodes) {
                Graph::operands(g[v], [&](int& x) { x = g.find(x); });
                auto& n = g[v];
                if (n.code == Code::Check && g[n.a].type == Type::I) {
                    const auto x = range(n.a), y = range(n.b);
                    bool passes = false;
                    if (n.cond == Cond::Below)
                        passes = x.lo >= 0 && y.lo >= 0 && (x.hi < y.lo || guarded(n.a, n.b, b));
                    else if (n.cond == Cond::BelowEqual)
                        passes = x.lo >= 0 && y.lo >= 0 && x.hi <= y.lo;
                    else if (n.cond == Cond::Ne)
                        passes = x.lo > y.hi || x.hi < y.lo;
                    if (passes) continue;
                } else if (n.code == Code::Div || n.code == Code::Mod) {
                    const auto count = int(g.nodes.size());
                    if (const int r = divide(out, v, b); r >= 0) {
                        g.forward[v] = r;
                        if (r >= count) ranges[r] = range(v);
                        ranges.erase(v);
                        continue;
                    }
                    const auto x = range(g[v].a), y = range(g[v].b);
                    g[v].imm = x.lo >= 0 && y.lo >= 0 && x.hi <= UINT32_MAX && y.hi <= UINT32_MAX;
                }
                if (int64_t k; g[v].code == Code::Mul && g[v].type == Type::I &&
                               g.constant(g[v].b, k) && k > 2 && k < INT64_MAX) {
                    // A shift and an addition finish sooner than a multiplication.
                    const bool below = std::has_single_bit(uint64_t(k) + 1);
                    if (below || std::has_single_bit(uint64_t(k) - 1)) {
                        const int shift = std::countr_zero(uint64_t(k) + (below ? 1 : -1));
                        const int x = g[v].a, count = int(g.nodes.size());
                        const auto known = range(v);
                        const int r =
                            insert(out, below ? Code::Sub : Code::Add,
                                   insert(out, Code::Shl, x, constant(shift, Type::I), b), x, b);
                        if (r >= count) ranges[r] = known;
                        g.forward[v] = r;
                        continue;
                    }
                }
                out.push_back(v);
            }
            g.blocks[b].nodes = std::move(out);
        }
        for (int b : g.order)
            for (int v : g.blocks[b].phis)
                for (int& arg : g[v].args)
                    arg = g.find(arg);
    }
    // Let memory instructions compute their address.
    void addresses() {
        for (int b : g.order)
            for (int v : g.blocks[b].nodes) {
                auto& n = g[v];
                if (n.code != Code::Load && n.code != Code::Store) continue;
                auto shifted = [&](int64_t k, int scale) {
                    const Wide disp = Wide(n.imm) + (Wide(k) << scale);
                    if (disp < -(int64_t(1) << 30) || disp > int64_t(1) << 30) return false;
                    n.imm = int64_t(disp);
                    return true;
                };
                for (bool changed = true; changed;) {
                    changed = false;
                    int64_t k;
                    if (n.b >= 0) {
                        const auto& index = g[n.b];
                        if (g.constant(n.b, k)) {
                            if (shifted(k, n.scale)) {
                                n.b = -1;
                                n.scale = 0;
                                changed = true;
                            }
                        } else if (index.code == Code::Add && g.constant(index.b, k)) {
                            if (shifted(k, n.scale)) {
                                n.b = index.a;
                                changed = true;
                            }
                        } else if (index.code == Code::Shl && g.constant(index.b, k) &&
                                   k + n.scale <= 3) {
                            n.b = index.a;
                            n.scale = uint8_t(n.scale + k);
                            changed = true;
                        }
                    }
                    if (n.a >= 0 && g[n.a].code == Code::Add) {
                        const auto& base = g[n.a];
                        if (g.constant(base.b, k)) {
                            if (shifted(k, 0)) {
                                n.a = base.a;
                                changed = true;
                            }
                        } else if (n.b < 0) {
                            n.b = base.b;
                            n.a = base.a;
                            changed = true;
                        }
                    }
                }
            }
    }
    void eliminate() {
        std::vector<bool> live(g.nodes.size());
        std::vector<int> work;
        auto mark = [&](int v) {
            if (!live[v]) {
                live[v] = true;
                work.push_back(v);
            }
        };
        for (int b : g.order)
            for (int v : g.blocks[b].nodes) {
                const auto& n = g[v];
                const bool idle = (pure(n) || (n.code == Code::Runtime && !n.imm && !n.kills));
                if (!idle) mark(v);
            }
        while (!work.empty()) {
            const int v = work.back();
            work.pop_back();
            Graph::operands(g[v], [&](int& x) { mark(x); });
        }
        for (int b : g.order) {
            auto dead = [&](int v) { return !live[v]; };
            std::erase_if(g.blocks[b].nodes, dead);
            std::erase_if(g.blocks[b].phis, dead);
        }
    }
};
} // namespace
void optimize(Graph& g) {
    Optimizer o{g};
    o.clean();
    o.preheaders();
    o.numbering();
    o.clean();
    o.preheaders();
    o.hoist();
    o.reduce();
    o.addresses();
    o.eliminate();
}
} // namespace rook::jit
#endif
