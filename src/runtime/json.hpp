#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rook::detail {
bool validUtf8(std::string_view text);
bool jsonNumber(std::string_view text);
std::vector<std::string> jsonTokens(std::string_view text);
std::optional<std::string> quoteJson(std::string_view text);
} // namespace rook::detail
