#pragma once

#include <functional>
#include <string>

namespace lcdfusion_wpe
{

using DiagIpcSink = std::function<void(const char* level, const std::string& message)>;

void DiagInit();
void DiagSetIpcSink(DiagIpcSink sink);
void DiagLog(const char* level, const char* category, const char* fmt, ...);
std::string DiagDescribeProcessContext();

#define DIAG_INFO(cat, ...)  ::lcdfusion_wpe::DiagLog("INFO",  cat, __VA_ARGS__)
#define DIAG_WARN(cat, ...)  ::lcdfusion_wpe::DiagLog("WARN",  cat, __VA_ARGS__)
#define DIAG_ERROR(cat, ...) ::lcdfusion_wpe::DiagLog("ERROR", cat, __VA_ARGS__)

} // namespace lcdfusion_wpe
