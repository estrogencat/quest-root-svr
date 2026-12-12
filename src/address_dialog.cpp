#include "address_dialog.h"

#include "util.h"

#include <commctrl.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace {

constexpr wchar_t kClass[] = L"QuestBrightnessAddressWindow";
constexpr wchar_t kTitle[] = L"Quest Headset Brightness";
enum { kIdIp = 101, kIdPort = 102 };

struct State {
    std::mutex m;
    std::thread thread;
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> running{false};
    std::atomic<bool> closing{false};
};
State& g = *new State;  // never destroyed, so unloading the dll can't hit it in the wrong order

struct WindowData {
    std::string ip;
    int port;
    AddressDialog::SaveFn on_save;
    HFONT font = nullptr;
    UINT dpi = 96;
};

UINT DpiFor(HWND h) {
    using Fn = UINT(WINAPI*)(HWND);
    static auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    return fn ? fn(h) : 96;
}

HFONT MakeFont(UINT dpi) {
    NONCLIENTMETRICSW ncm{sizeof ncm};
    using Fn = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT, UINT);
    static auto fn = reinterpret_cast<Fn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SystemParametersInfoForDpi"));
    if (fn) fn(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
    else SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    return CreateFontIndirectW(&ncm.lfMessageFont);
}

std::wstring GetText(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    // trim spaces people paste in
    size_t a = s.find_first_not_of(L" \t"), b = s.find_last_not_of(L" \t");
    return a == std::wstring::npos ? L"" : s.substr(a, b - a + 1);
}

void Layout(HWND hwnd, WindowData* d) {
    auto S = [d](int v) { return MulDiv(v, d->dpi, 96); };
    if (d->font) DeleteObject(d->font);
    d->font = MakeFont(d->dpi);

    struct Item { int id; const wchar_t* cls; const wchar_t* text; DWORD style; int x, y, w, h; };
    const Item items[] = {
        {0, L"STATIC",
         L"Type in your headset's IP address. You can find it in your headset's Wi-Fi settings by "
         L"selecting the network you're connected to.",
         SS_LEFT, 16, 14, 328, 48},
        {0, L"STATIC", L"IP address", SS_LEFT, 16, 70, 220, 18},
        {kIdIp, L"EDIT", nullptr, WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, 16, 90, 220, 24},
        {0, L"STATIC", L"Port", SS_LEFT, 248, 70, 96, 18},
        {kIdPort, L"EDIT", nullptr, WS_TABSTOP | WS_BORDER | ES_NUMBER, 248, 90, 96, 24},
        {0, L"STATIC", L"Leave the port as 5555 unless you changed it yourself.", SS_LEFT, 16, 122, 328, 18},
        {IDOK, L"BUTTON", L"Save", WS_TABSTOP | BS_DEFPUSHBUTTON, 168, 152, 84, 28},
        {IDCANCEL, L"BUTTON", L"Cancel", WS_TABSTOP | BS_PUSHBUTTON, 260, 152, 84, 28},
    };
    for (const auto& it : items) {
        HWND c = it.id ? GetDlgItem(hwnd, it.id) : nullptr;
        if (!c) {
            c = CreateWindowExW(0, it.cls, it.text, WS_CHILD | WS_VISIBLE | it.style, 0, 0, 0, 0, hwnd,
                                (HMENU)(INT_PTR)it.id, GetModuleHandleW(nullptr), nullptr);
        }
        SetWindowPos(c, nullptr, S(it.x), S(it.y), S(it.w), S(it.h), SWP_NOZORDER);
        SendMessageW(c, WM_SETFONT, (WPARAM)d->font, TRUE);
    }
}

bool TrySave(HWND hwnd, WindowData* d) {
    std::wstring ip = GetText(GetDlgItem(hwnd, kIdIp));
    std::wstring port_s = GetText(GetDlgItem(hwnd, kIdPort));

    // let people paste "192.168.1.20:5555" into the ip box
    size_t colon = ip.find(L':');
    if (colon != std::wstring::npos) {
        if (port_s.empty() || port_s == L"5555") port_s = ip.substr(colon + 1);
        ip = ip.substr(0, colon);
    }

    in_addr tmp{};
    if (ip.empty() || inet_pton(AF_INET, Narrow(ip).c_str(), &tmp) != 1) {
        MessageBoxW(hwnd, L"That doesn't look like an IP address. It should look something like 192.168.1.20.",
                    kTitle, MB_ICONWARNING | MB_OK);
        SetFocus(GetDlgItem(hwnd, kIdIp));
        return false;
    }
    int port = port_s.empty() ? 5555 : _wtoi(port_s.c_str());
    if (port < 1 || port > 65535) {
        MessageBoxW(hwnd, L"The port should be a number between 1 and 65535. Most people should use 5555.",
                    kTitle, MB_ICONWARNING | MB_OK);
        SetFocus(GetDlgItem(hwnd, kIdPort));
        return false;
    }
    if (d->on_save) d->on_save(Narrow(ip), port);
    return true;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto d = reinterpret_cast<WindowData*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        d = reinterpret_cast<WindowData*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)d);
        d->dpi = DpiFor(hwnd);
        Layout(hwnd, d);
        SetDlgItemTextW(hwnd, kIdIp, Widen(d->ip).c_str());
        SetDlgItemTextW(hwnd, kIdPort, std::to_wstring(d->port).c_str());
        SendDlgItemMessageW(hwnd, kIdIp, EM_SETCUEBANNER, TRUE, (LPARAM)L"192.168.1.20");
        return 0;
    }
    case WM_DPICHANGED: {
        d->dpi = HIWORD(wp);
        auto r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        Layout(hwnd, d);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            if (TrySave(hwnd, d)) DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (d && d->font) DeleteObject(d->font), d->font = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void Run(WindowData data) {
    using SetCtx = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto set_ctx = reinterpret_cast<SetCtx>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));
    if (set_ctx) set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);  // fails harmlessly if already registered

    // size the window for the monitor the mouse is on
    POINT pt{};
    GetCursorPos(&pt);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    UINT dpi = 96;
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        auto fn = reinterpret_cast<Fn>(GetProcAddress(shcore, "GetDpiForMonitor"));
        UINT x = 96, y = 96;
        if (fn && SUCCEEDED(fn(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), 0, &x, &y))) dpi = x;
        FreeLibrary(shcore);
    }

    DWORD style = WS_CAPTION | WS_SYSMENU;
    DWORD ex = WS_EX_TOPMOST | WS_EX_DLGMODALFRAME;
    RECT r{0, 0, MulDiv(360, dpi, 96), MulDiv(196, dpi, 96)};
    using AdjFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    auto adj = reinterpret_cast<AdjFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi"));
    if (adj) adj(&r, style, FALSE, ex, dpi);
    else AdjustWindowRectEx(&r, style, FALSE, ex);
    int w = r.right - r.left, h = r.bottom - r.top;
    int x = (mi.rcWork.left + mi.rcWork.right - w) / 2;
    int y = (mi.rcWork.top + mi.rcWork.bottom - h) / 2;

    HWND hwnd = CreateWindowExW(ex, kClass, kTitle, style, x, y, w, h, nullptr, nullptr, inst, &data);
    if (!hwnd) Log("couldn't open the address window (error %lu)", GetLastError());
    if (hwnd && g.closing) DestroyWindow(hwnd), hwnd = nullptr;  // closed while opening
    if (hwnd) {
        g.hwnd = hwnd;
        // vrserver is started hidden, and windows applies that to the first ShowWindow call in the
        // process, so show it twice and force it with SetWindowPos as well
        ShowWindow(hwnd, SW_SHOW);
        ShowWindow(hwnd, SW_SHOW);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        Log("address window opened, visible=%d", IsWindowVisible(hwnd));
        SetFocus(GetDlgItem(hwnd, kIdIp));

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    g.hwnd = nullptr;
    g.running = false;
}

}  // namespace

void AddressDialog::Open(const std::string& ip, int port, SaveFn on_save) {
    std::lock_guard<std::mutex> lk(g.m);
    if (g.running) {
        if (HWND h = g.hwnd) SetForegroundWindow(h);
        return;
    }
    if (g.thread.joinable()) g.thread.join();  // last one already finished
    g.running = true;
    g.closing = false;
    g.thread = std::thread(Run, WindowData{ip, port, std::move(on_save)});
}

void AddressDialog::Close() {
    std::lock_guard<std::mutex> lk(g.m);
    g.closing = true;
    // the window might not exist yet if it's still opening, so keep asking
    while (g.running) {
        if (HWND h = g.hwnd) PostMessageW(h, WM_CLOSE, 0, 0);
        Sleep(20);
    }
    if (g.thread.joinable()) g.thread.join();
}

bool AddressDialog::IsOpen() const { return g.running; }
