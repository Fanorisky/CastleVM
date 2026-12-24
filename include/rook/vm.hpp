#pragma once
#include "rook/runtime.hpp"
#include <functional>
#include <optional>

namespace rook {
class VM {
    Program p;
    std::function<std::optional<Program>()> reload;
    void refreshMetadata();
    void reloadAtFrame();
    std::vector<const char*> files;
    std::vector<CvFunction> functions;
    std::vector<int> copyClasses;
    std::vector<CvClass> classes;
    std::vector<std::vector<int>> dispatch;
    CvContext ctx;
    struct Debugger;
    std::unique_ptr<Debugger> debugger;
    struct PendingReload;
    std::unique_ptr<PendingReload> pending;
    struct Code;
    std::unique_ptr<Code> code;
    struct Position;
    template <bool observed> CvValue execute(int entry);
    template <bool observed> bool resume(Position& at, CvValue& output);

  public:
    explicit VM(Program, Options = {});
    void watch(std::function<std::optional<Program>()> callback);
    ~VM();
    void bind(const std::string& name, CvNative callback, void* data = nullptr);
    int run();
    const CvContext& context() const { return ctx; }
};
} // namespace rook
