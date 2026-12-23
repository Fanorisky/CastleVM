#pragma once
#include "rook/runtime.hpp"
namespace rook::detail {
void startPlugins(CvContext& ctx);
void collectPlugins(CvContext& ctx);
void stopPlugins(CvContext& ctx) noexcept;
} // namespace rook::detail
