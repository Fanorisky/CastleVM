#pragma once
#include "rook/vm.hpp"
#include <chrono>
#include <map>
#include <set>
#include <vector>

namespace rook {
// Stops between source lines. A person types commands at a prompt, or an editor sends the same
// commands and reads JSON.
struct VM::Debugger {
    explicit Debugger(bool json) : json(json) {}
    void visit(const Program& p, const CvContext& ctx, Loc here) {
        if (!--turns) [[unlikely]] {
            turns = 256;
            listen(p);
        }
        if (here.line != last.line || here.file != last.file || ctx.stack.size() != stack)
            enter(p, ctx, here);
    }
    // Before the frames of a failed program go away.
    void fail(const Program& p, const CvContext& ctx, const std::string& message);
    // New code keeps the files, but its lines may have moved.
    void reloaded(const Program& p);
    // Numbers writes to registers. Later scopes reuse names.
    uint32_t writes = 1;

  private:
    using Clock = std::chrono::steady_clock;
    struct Item {
        std::string name, type;
        CvValue value;
    };
    const bool json;
    std::map<int, std::vector<int>> asked; // Lines of breakpoints as they were given.
    std::set<std::pair<int, int>> breaks;
    std::vector<std::string> paths; // Of the files, without links.
    std::vector<uint8_t> foreign;   // Files to step over.
    bool step = true, wanted = false, closed = false, failed = false, started = false,
         leaving = false;
    size_t depth = 0; // Deepest frame where a step ends, zero for any.
    Loc last{-1, 0, 0};
    size_t stack = 0;
    std::vector<Loc> seen; // The line of every frame.
    std::vector<uint8_t> coroutines;
    std::map<const void*, Loc> tasks; // The line where each task waits.
    int turns = 256, moves = 8;
    Clock::time_point heard = Clock::now();
    std::string buffer;
    std::vector<CvValue> opened;

    void forget() {
        asked.clear();
        breaks.clear();
    }
    void enter(const Program&, const CvContext&, Loc here);
    bool resumes(const Program&, int function);
    void listen(const Program&);
    bool read(bool wait);
    bool next(std::string& line);
    void stop(const Program&, const CvContext&, Loc here, const std::string& reason,
              const std::string& message = {});
    bool obey(const Program&, const CvContext*, Loc here, const std::string& line);
    int fileOf(const Program&, const std::string& path);
    static int codeLine(const Program&, int file, int line);
    std::vector<int> place(const Program&, int file, const std::vector<int>& lines);
    std::vector<Item> locals(const Program&, const CvContext&, size_t frame) const;
    std::vector<Item> children(const Program&, const CvContext&, CvValue value, int64_t from,
                               int64_t& total) const;
    std::string describe(const Program&, const CvContext&, CvValue value, int depth) const;
    std::string items(const Program&, const CvContext&, const std::vector<Item>&);
    void send(const std::string& event) const;
};
} // namespace rook
