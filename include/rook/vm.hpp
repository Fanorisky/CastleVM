#pragma once
#include "rook/runtime.hpp"
#include <functional>
#include <optional>

namespace rook {
class VM {
    // Workers keep the image they started with when the program reloads.
    struct Image;
    std::shared_ptr<const Image> image;
    std::vector<const Binding*> externals;
    std::function<std::optional<Program>()> reload;
    void install(std::shared_ptr<const Image>);
    void reloadAtFrame();
    CvContext ctx;
    struct Debugger;
    std::unique_ptr<Debugger> debugger;
    struct PendingReload;
    std::unique_ptr<PendingReload> pending;
    struct Position;
    template <bool observed> CvValue execute(int entry, const CvValue* args);
    template <bool observed> bool resume(Position& at, CvValue& output);
    struct Worker;
    VM(std::shared_ptr<const Image>, const Options&);

  public:
    explicit VM(Program, Options = {});
    void watch(std::function<std::optional<Program>()> callback);
    ~VM();
    void bind(const std::string& name, CvNative callback, void* data = nullptr);
    int run();
    const CvContext& context() const { return ctx; }
};
} // namespace rook
