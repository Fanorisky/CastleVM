#pragma once
#include "rook/runtime.hpp"
#include <functional>
#include <optional>

namespace rook {
class VM {
    // Workers keep the image they started with when the program reloads.
    struct Image;
    std::shared_ptr<const Image> image;
    std::function<std::optional<Program>()> reload;
    void install(std::shared_ptr<const Image>);
    void translate();
    void reloadAtFrame();
    CvContext ctx;
    struct Debugger;
    std::unique_ptr<Debugger> debugger;
    struct PendingReload;
    std::unique_ptr<PendingReload> pending;
    struct Position;
    struct Host;
    std::unique_ptr<Host> host; // Set when functions are compiled to machine code.
    const uint8_t* ready = nullptr;
    CvSlot start(int function, void* self);
    template <bool observed> CvSlot execute(int entry, const CvSlot* arguments);
    template <bool observed> CvSlot* enter(int function);
    template <bool observed> bool resume(Position& at, CvSlot& output);
    struct Worker;
    VM(std::shared_ptr<const Image>, const Options&);

  public:
    explicit VM(Program, Options = {});
    void watch(std::function<std::optional<Program>()> callback);
    ~VM();
    void bind(const std::string& name, CvNative callback, void* data = nullptr);
    int run();
    const CvContext& context() const { return ctx; }
    // Whether functions run as machine code.
    bool compiled() const { return bool(host); }
};
} // namespace rook
