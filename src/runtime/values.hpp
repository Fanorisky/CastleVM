#pragma once
#include "rook/runtime.hpp"

namespace rook::detail {
CvValue stringValue(CvContext*, std::string);
CvValue applicationBuiltin(CvContext*, CvBuiltin, const CvValue*);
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
inline CvValue length(CvValue v) {
    const auto& o = object(v);
    return cv_int(v.tag == CV_STRING ? o.text.size()
                                     : v.tag == CV_BYTES ? o.bytes.size() : o.values.size());
}
inline CvValue divide(CvValue a, CvValue b) {
    if (!b.i) [[unlikely]]
        throw std::runtime_error("division by zero");
    if (a.i == INT64_MIN && b.i == -1) [[unlikely]]
        return a;
    return cv_int(a.i / b.i);
}
inline CvValue remainder(CvValue a, CvValue b) {
    if (!b.i) [[unlikely]]
        throw std::runtime_error("remainder by zero");
    return cv_int(b.i == -1 ? 0 : a.i % b.i);
}
} // namespace rook::detail
