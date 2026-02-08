#pragma once
#include "rook/runtime.hpp"
#include <span>

namespace rook::detail {
CvValue stringArray(CvContext*, std::span<const std::string>);
CvValue resultArray(CvContext*, bool, std::string);
CvValue processBuiltin(CvContext*, CvBuiltin, const CvValue*);
CvValue httpBuiltin(CvContext*, CvBuiltin, const CvValue*);
void releaseHttp(CvContext*, HeapObject*);
void releaseProcesses(CvContext*, HeapObject*);
HeapObject* activeTask(CvContext*);

} // namespace rook::detail
