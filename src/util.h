#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <string>

std::wstring Widen(const std::string& s);
std::string Narrow(const std::wstring& s);

struct ProcResult {
    bool ran = false;
    bool timed_out = false;
    DWORD exit_code = 0;
    std::string out;  // stdout and stderr together
};

// runs a program with no console window and collects its output.
// gives up after timeout_ms, or early if cancel becomes true.
ProcResult RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms,
                     const std::atomic<bool>* cancel);

void Log(const char* fmt, ...);

