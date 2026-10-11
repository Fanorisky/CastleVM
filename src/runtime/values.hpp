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
inline HeapObject& object(CvValue v) {
    if (!managed(v.tag) || !v.obj) [[unlikely]]
        throw std::runtime_error("expected heap object");
    return *static_cast<HeapObject*>(v.obj);
}
inline TextCell& textCell(CvValue v) {
    if (v.tag != CV_STRING) throw std::runtime_error("expected String");
    return static_cast<TextCell&>(object(v));
}
inline const std::string& textOf(CvValue v) {
    return textCell(v).text;
}
inline std::vector<uint8_t>& bytesOf(CvValue v) {
    if (v.tag != CV_BYTES) throw std::runtime_error("expected Bytes");
    return static_cast<BytesCell&>(object(v)).bytes;
}
inline CvArray& arrayOf(CvValue v) {
    if (v.tag != CV_ARRAY) throw std::runtime_error("expected an array");
    return reinterpret_cast<CvArray&>(object(v));
}
inline Elements valuesOf(CvValue v) {
    return Elements(arrayOf(v));
}
// The source name of a task when the function is this method of it, empty otherwise.
std::string_view taskName(std::string_view name, std::string_view method);
CvValue field(CvValue container, int64_t index);
void setField(CvValue container, int64_t index, CvValue value);
CvValue handle(CvContext&, HeapObject* parent);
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
inline size_t utf8Offset(std::string_view text, int64_t index, size_t offset = 0) {
    if (index < 0) throw std::runtime_error("substring out of bounds");
    for (int64_t seen = 0; seen < index; ++seen) {
        if (offset >= text.size()) throw std::runtime_error("substring out of bounds");
        size_t width = utf8Width(text, offset);
        if (!width) throw std::runtime_error("invalid UTF-8");
        offset += width;
    }
    return offset;
}
} // namespace rook::detail
