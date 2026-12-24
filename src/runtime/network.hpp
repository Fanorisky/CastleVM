#pragma once
#include "rook/runtime.hpp"
#include <span>

namespace rook::net {
// Unique in the process, so a handle never matches one from another context.
std::string newHandle();
} // namespace rook::net

namespace rook::detail {
CvValue stringArray(CvContext*, std::span<const std::string>);
CvValue resultArray(CvContext*, bool, std::string);
CvValue processBuiltin(CvContext*, CvBuiltin, const CvValue*);
CvValue httpBuiltin(CvContext*, CvBuiltin, const CvValue*);
CvValue streamBuiltin(CvContext*, CvBuiltin, const CvValue*);
// A non-null task is being cancelled. Otherwise sweep unmarked owners
// after GC tracing and before any managed storage can be reused.
void releaseHttp(CvContext*, HeapObject*);
void releaseStreams(CvContext*, HeapObject*);
void releaseProcesses(CvContext*, HeapObject*);
HeapObject* activeTask(CvContext*);

} // namespace rook::detail
