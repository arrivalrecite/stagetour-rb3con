#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <string>

namespace ModLog {
inline std::mutex g_logMutex;
inline FILE* g_logFile = nullptr;

inline void Init(const std::wstring& path) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFile) fclose(g_logFile);
    g_logFile = _wfopen(path.c_str(), L"wb");
    if (g_logFile) {
        fprintf(g_logFile, "=== StageTour RB3 CON Mod Log ===\n");
        fflush(g_logFile);
    }
}

inline void Info(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (!g_logFile) return;
    DWORD ms = GetTickCount();
    fprintf(g_logFile, "[%08lu] ", (unsigned long)ms);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fputc('\n', g_logFile);
    fflush(g_logFile);
}
}
