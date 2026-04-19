#pragma once
#include "rook/runtime.hpp"
#include <string_view>

namespace rook::detail {
CvValue stringValue(CvContext*, std::string);
// A binding stays at its address until the context stops its plugins.
const Binding& binding(CvContext*, const char* name);
CvValue invoke(CvContext*, const Binding&, const char* name, CvTag result, const CvValue* args,
               int count);
CvValue applicationBuiltin(CvContext*, CvBuiltin, const CvValue*);
CvValue libraryBuiltin(CvContext*, CvBuiltin, const CvValue*);
inline bool managed(CvTag tag) {
    return tag == CV_STRING || tag == CV_ARRAY || tag == CV_OBJECT || tag == CV_BYTES ||
           tag == CV_HANDLE;
}
inline HeapObject& object(CvValue v) {
    if (!managed(v.tag) || !v.obj) [[unlikely]]
        throw std::runtime_error("expected heap object");
    return *static_cast<HeapObject*>(v.obj);
}
inline void bounds(const HeapObject& obj, int64_t i) {
    if (uint64_t(i) >= obj.values.size()) [[unlikely]]
        cv_bounds_error(i, obj.values.size());
}
inline CvValue& item(CvValue container, int64_t index) {
    auto& o = object(container);
    bounds(o, index);
    return o.values[index];
}
inline size_t utf8Width(std::string_view text, size_t offset) {
    auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
    unsigned char first = byte(offset);
    if (first <= 0x7f) return 1;
    if (first < 0xc2 || first > 0xf4) return 0;
    size_t width = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    if (text.size() - offset < width) return 0;
    unsigned char second = byte(offset + 1);
    if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
        return 0;
    for (size_t i = 1; i < width; ++i)
        if ((byte(offset + i) & 0xc0) != 0x80) return 0;
    return width;
}
inline int64_t utf8Count(std::string_view text) {
    int64_t count = 0;
    for (size_t offset = 0; offset < text.size();) {
        size_t width = utf8Width(text, offset);
        if (!width) throw std::runtime_error("invalid UTF-8");
        offset += width;
        ++count;
    }
    return count;
}
inline size_t utf8Offset(std::string_view text, int64_t index) {
    if (index < 0) throw std::runtime_error("substring out of bounds");
    size_t offset = 0;
    for (int64_t seen = 0; seen < index; ++seen) {
        if (offset >= text.size()) throw std::runtime_error("substring out of bounds");
        size_t width = utf8Width(text, offset);
        if (!width) throw std::runtime_error("invalid UTF-8");
        offset += width;
    }
    return offset;
}
inline CvValue length(CvValue v) {
    const auto& o = object(v);
    return cv_int(v.tag == CV_STRING ? utf8Count(o.text)
                                     : v.tag == CV_BYTES ? o.bytes.size() : o.values.size());
}
inline CvValue divide(CvValue a, CvValue b) {
    if (!b.i) [[unlikely]]
        throw std::runtime_error("division by zero");
    if (a.i == INT64_MIN && b.i == -1) [[unlikely]]
        return a;
    return cv_int(a.i / b.i);
}
inline void shiftCount(CvValue count) {
    if (uint64_t(count.i) > 63) [[unlikely]]
        throw std::runtime_error("shift count " + std::to_string(count.i) + " is outside 0 to 63");
}
inline CvValue shiftLeft(CvValue a, CvValue b) {
    shiftCount(b);
    return cv_int(int64_t(uint64_t(a.i) << b.i));
}
inline CvValue shiftRight(CvValue a, CvValue b) {
    shiftCount(b);
    return cv_int(a.i >> b.i);
}
inline CvValue remainder(CvValue a, CvValue b) {
    if (!b.i) [[unlikely]]
        throw std::runtime_error("remainder by zero");
    return cv_int(b.i == -1 ? 0 : a.i % b.i);
}
} // namespace rook::detail
