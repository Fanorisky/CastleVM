#pragma once
#include "rook/runtime.hpp"
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace rook::regex {
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct Range {
    char32_t first, last;
};
struct Instruction {
    enum Kind : uint8_t { Char, Set, Split, Jump, Save, Assert, Match } kind;
    // Split prefers x over y. Set and Assert keep their index or type in x.
    uint32_t x = 0, y = 0;
};
enum Assertion : uint32_t { TextStart, TextEnd, LineStart, LineEnd, Boundary, NotBoundary };

struct Pattern {
    std::vector<Instruction> code;
    std::vector<std::vector<Range>> sets;
    std::vector<std::string> names; // One entry per group, empty for unnamed groups.
    bool ignoreCase = false;
    // ASCII characters that can begin a match. Unset when a match can be empty.
    std::optional<std::array<bool, 128>> first;
    Pattern(std::string_view source, std::string_view flags);
};

// Byte offsets for the whole match followed by each group. npos marks an unused group.
using Captures = std::vector<size_t>;

// Simulates every alternative together, so time grows with text size times pattern size.
class Matcher {
    struct Threads {
        std::vector<uint32_t> sparse, dense;
        std::vector<size_t> captures;
        bool contains(uint32_t pc) const {
            return sparse[pc] < dense.size() && dense[sparse[pc]] == pc;
        }
    };
    struct Pending {
        uint32_t pc;
        uint32_t slot;
        size_t previous;
    };
    const Pattern& pattern;
    std::string_view text;
    size_t slots;
    Threads current, next;
    std::vector<Pending> work;
    Captures scratch;
    void add(Threads& threads, uint32_t pc, size_t at);
    bool holds(uint32_t assertion, size_t at) const;

  public:
    Matcher(const Pattern&, std::string_view text);
    bool find(size_t start, Captures& result);
};
} // namespace rook::regex

namespace rook {
struct RegexCache {
    std::unordered_map<std::string, std::shared_ptr<const regex::Pattern>> patterns;
};
namespace detail {
CvValue regexBuiltin(CvContext*, CvBuiltin, const CvValue*);
}
} // namespace rook
