#pragma once
#include "rook/plugin.h"
#include "rook/program.hpp"
#include <string_view>

namespace rook::plugin {
inline constexpr std::string_view prefix = "$plugin.";
inline bool identifier(std::string_view id) {
    if (id.empty() || id.size() > 96) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        char c = id[i];
        if (c != '_' && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(i && c >= '0' && c <= '9'))
            return false;
    }
    return true;
}
inline bool qualified(std::string_view id) {
    auto dot = id.find('.');
    return dot != id.npos && identifier(id.substr(0, dot)) && identifier(id.substr(dot + 1));
}
inline bool handle(std::string_view type) {
    return type.starts_with("Handle<") && type.ends_with('>') &&
           qualified(type.substr(7, type.size() - 8));
}
inline std::string_view owner(std::string_view name) {
    name.remove_prefix(prefix.size());
    return name.substr(0, name.find('.'));
}
inline bool type(std::string_view name, std::string_view id) {
    return name == "Int" || name == "Float" || name == "Float32" || name == "Bool" ||
           name == "String" || name == "Bytes" ||
           (handle(name) && name.substr(7, name.find('.') - 7) == id);
}
inline std::string signature(const Function& fn) {
    auto id = owner(fn.name);
    if (!qualified(std::string_view(fn.name).substr(prefix.size())) ||
        (fn.result != "Void" && !type(fn.result, id)) || fn.regs.size() > ROOK_PLUGIN_MAX_ARGS)
        throw std::runtime_error("invalid plugin name, result or arity for " + fn.name);
    std::string result = fn.result + "(";
    for (auto& arg : fn.regs) {
        if (!type(arg.type, id))
            throw std::runtime_error("unsupported plugin parameter " + arg.type + " in " + fn.name);
        if (result.back() != '(') result += ',';
        result += arg.type;
    }
    return result + ")";
}
} // namespace rook::plugin
