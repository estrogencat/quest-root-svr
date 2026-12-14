#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <functional>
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
// with on_output, output goes there as it arrives instead of into out.
ProcResult RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms,
                     const std::atomic<bool>* cancel,
                     const std::function<void(const char*, size_t)>& on_output = nullptr);

// a hidden program that stays open, so commands can be typed into it
class HiddenShell {
public:
    ~HiddenShell() { Close(); }
    bool Open(const std::wstring& exe, const std::wstring& args);
    void Close();
    bool IsOpen() const { return proc_ != nullptr; }
    // runs one command in it. if it doesn't finish, the shell is closed
    ProcResult Run(const std::string& cmd, DWORD timeout_ms, const std::atomic<bool>* cancel);

private:
    HANDLE proc_ = nullptr, in_ = nullptr, out_ = nullptr;
    int count_ = 0;
};

void Log(const char* fmt, ...);

