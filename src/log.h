#pragma once
#include <stdarg.h>

namespace dod3 {

void log_init(const wchar_t* dir);
void log_shutdown();
void log_printf(const char* fmt, ...);

}  // namespace dod3
