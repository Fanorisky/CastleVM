#pragma once
#include "rook/program.hpp"
#include "rook/runtime.hpp"
#include <memory>
#include <vector>

namespace rook::jit {
// Compiles functions when they are first called. Threads of one program share the code.
class Engine {
  public:
    // Returns null when this machine cannot run compiled code.
    static std::shared_ptr<Engine> create(const Program&, std::vector<uint32_t> sites, bool isolate,
                                          const Options& = {});
    ~Engine();
    // Use new code from the next call on. Active calls finish in the old code.
    void replace(const Program&, std::vector<uint32_t> sites);
    // The frame starts at a call record. Failures are thrown.
    CvSlot call(CvContext&, CvCall* record, int function, const CvSlot* arguments);
    const void* compile(int64_t index);
    // Which functions the interpreter should call here, or null when it never runs in between.
    const uint8_t* ready() const;
    // The parameters of a function that came in registers.
    void unpack(int function, const void* registers, CvSlot* arguments) const;
    CvTag externalResult(int index) const;
    // Return from the innermost call with the failure of the context.
    [[noreturn]] void leave(CvContext&) const;

  private:
    struct State;
    std::unique_ptr<State> state;
    explicit Engine(std::unique_ptr<State>);
};
// The virtual machine, as compiled code sees it.
struct Host {
    virtual ~Host() = default;
    virtual CvSlot interpret(CvCall* record, int function, const CvSlot* arguments) = 0;
    virtual void presented() = 0;
    virtual Engine& engine() = 0;
    virtual const Program& program() const = 0;
};
} // namespace rook::jit
