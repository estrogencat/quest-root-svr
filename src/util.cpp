#include "util.h"

#include <openvr_driver.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

void Log(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    // no driver context when running outside steamvr (the check tool)
    if (vr::VRDriverContext() && vr::VRDriverLog()) vr::VRDriverLog()->Log(buf);
    else printf("%s\n", buf);
}

// everything we start goes in this job, which windows closes when our process ends, even after a
// crash. that takes any adb server we started down with it. steam counts that server as part of
// steamvr, so a leftover one makes steam think steamvr never closed.
static HANDLE ChildJob() {
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        if (!j) return HANDLE(nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(j, JobObjectExtendedLimitInformation, &info, sizeof info)) {
            CloseHandle(j);
            return HANDLE(nullptr);
        }
        return j;  // never closed on purpose, closing it would end the children
    }();
    return job;
}

ProcResult RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms,
                     const std::atomic<bool>* cancel,
                     const std::function<void(const char*, size_t)>& on_output) {
    ProcResult r;

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return r;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // only hand the pipe to the child, not every inheritable handle vrserver has open
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &attr_size);
    std::string attr_buf(attr_size, '\0');
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    bool have_attrs = InitializeProcThreadAttributeList(attrs, 2, 0, &attr_size) &&
                      UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr,
                                                sizeof wr, nullptr, nullptr);

    if (!have_attrs) {
        // inheriting everything would leak steamvr's sockets into adb's server and block its ports
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }

    // puts it in the job from the start, so an adb server it starts lands there too. starting it
    // paused and adding it afterwards crashes steamvr: steam's overlay only has room for 1024
    // paused programs, and keeps counting past that.
    HANDLE job = ChildJob();
    if (job) UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;

    std::wstring cmd = L"\"" + exe + L"\" " + args;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                             &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return r;
    }
    r.ran = true;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    auto drain = [&] {
        DWORD avail = 0, n = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
               ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n) {
            if (on_output) on_output(buf, n);
            else r.out.append(buf, n);
        }
    };

    for (;;) {
        drain();
        if (WaitForSingleObject(pi.hProcess, 25) == WAIT_OBJECT_0) {
            drain();
            GetExitCodeProcess(pi.hProcess, &r.exit_code);
            break;
        }
        if ((cancel && cancel->load()) || std::chrono::steady_clock::now() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            r.timed_out = true;
            break;
        }
    }

    CloseHandle(rd);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return r;
}

bool HiddenShell::Open(const std::wstring& exe, const std::wstring& args) {
    Close();
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE in_rd = nullptr, out_wr = nullptr;
    if (!CreatePipe(&in_rd, &in_, &sa, 0)) return false;
    if (!CreatePipe(&out_, &out_wr, &sa, 0)) {
        CloseHandle(in_rd);
        Close();
        return false;
    }
    SetHandleInformation(in_, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_, HANDLE_FLAG_INHERIT, 0);

    // same care as in RunHidden
    HANDLE shared[2] = {in_rd, out_wr};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &attr_size);
    std::string attr_buf(attr_size, '\0');
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    BOOL ok = InitializeProcThreadAttributeList(attrs, 2, 0, &attr_size);
    if (ok) {
        ok = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, shared, sizeof shared, nullptr, nullptr);
        HANDLE job = ChildJob();
        if (job) UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, nullptr, nullptr);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in_rd;
        si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out_wr;
        si.lpAttributeList = attrs;
        std::wstring cmd = L"\"" + exe + L"\" " + args;
        PROCESS_INFORMATION pi{};
        ok = ok && CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                  nullptr, nullptr, &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(attrs);
        if (ok) {
            CloseHandle(pi.hThread);
            proc_ = pi.hProcess;
        }
    }
    CloseHandle(in_rd);
    CloseHandle(out_wr);
    if (!ok) Close();
    return ok;
}

void HiddenShell::Close() {
    if (in_) CloseHandle(in_);  // the shell ends by itself once nothing can be typed anymore
    in_ = nullptr;
    if (proc_) {
        if (WaitForSingleObject(proc_, 300) != WAIT_OBJECT_0) TerminateProcess(proc_, 1);
        CloseHandle(proc_);
    }
    proc_ = nullptr;
    if (out_) CloseHandle(out_);
    out_ = nullptr;
}

ProcResult HiddenShell::Run(const std::string& cmd, DWORD timeout_ms, const std::atomic<bool>* cancel) {
    ProcResult r;
    if (!proc_) return r;
    // a line of its own after each command says it's done, and how it went
    const std::string mark = "quest_done_" + std::to_string(++count_) + ":";
    const std::string text = "( " + cmd + "\n) </dev/null 2>&1; r=$?; echo; echo " + mark + "$r\n";
    DWORD wrote = 0;
    if (!WriteFile(in_, text.data(), (DWORD)text.size(), &wrote, nullptr) || wrote != text.size()) {
        Close();
        return r;
    }
    r.ran = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    for (;;) {
        DWORD avail = 0, n = 0;
        const bool alive = PeekNamedPipe(out_, nullptr, 0, nullptr, &avail, nullptr);
        if (alive && avail) {
            if (ReadFile(out_, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr)) r.out.append(buf, n);
            const size_t at = r.out.find("\n" + mark);
            if (at != std::string::npos && r.out.find('\n', at + 1) != std::string::npos) {
                r.exit_code = (DWORD)atoi(r.out.c_str() + at + 1 + mark.size());
                r.out.resize(at);
                return r;
            }
            continue;
        }
        if (!alive || (cancel && cancel->load()) || std::chrono::steady_clock::now() > deadline) {
            r.timed_out = true;
            Close();
            return r;
        }
        Sleep(5);
    }
}
