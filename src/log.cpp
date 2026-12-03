#include "log.h"
#include <windows.h>
#include <stdio.h>
#include <mutex>
#include <string>

namespace dod3 {

namespace {
std::mutex g_log_mu;
FILE* g_log_fp = nullptr;
}  // namespace

void log_init(const wchar_t* dir)
{
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (g_log_fp) return;
    std::wstring path = std::wstring(dir ? dir : L".") + L"\\dod3_freecam.log";
    g_log_fp = _wfopen(path.c_str(), L"w");
    if (g_log_fp) {
        fprintf(g_log_fp, "[dod3-freecam] Log initialized\n");
        fflush(g_log_fp);
    }
}

void log_shutdown()
{
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (g_log_fp) {
        fprintf(g_log_fp, "[dod3-freecam] Log shutdown\n");
        fclose(g_log_fp);
        g_log_fp = nullptr;
    }
}

void log_printf(const char* fmt, ...)
{
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (!g_log_fp) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(g_log_fp, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log_fp, fmt, ap);
    va_end(ap);
    fprintf(g_log_fp, "\n");
    fflush(g_log_fp);
}

}  // namespace dod3
