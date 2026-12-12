#include "adb.h"

#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sstream>

static bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

bool Adb::Locate(const std::string& configured) {
    path_.clear();

    if (!configured.empty() && configured != "adb" && configured != "adb.exe") {
        std::wstring p = Widen(configured);
        if (FileExists(p)) {
            path_ = p;
            return true;
        }
        Log("adb_path '%s' doesn't exist, searching instead", configured.c_str());
    }

    wchar_t found[MAX_PATH];
    if (SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, found, nullptr)) {
        path_ = found;
        return true;
    }

    std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    std::wstring profile = KnownFolder(FOLDERID_Profile);
    std::wstring pf = KnownFolder(FOLDERID_ProgramFiles);
    const std::wstring candidates[] = {
        local + L"\\Android\\Sdk\\platform-tools\\adb.exe",
        local + L"\\Programs\\SideQuest\\resources\\app.asar.unpacked\\build\\platform-tools\\adb.exe",
        pf + L"\\Meta Quest Developer Hub\\resources\\bin\\adb.exe",
        profile + L"\\platform-tools\\adb.exe",
        profile + L"\\Downloads\\platform-tools\\adb.exe",
        L"C:\\platform-tools\\adb.exe",
        L"C:\\adb\\adb.exe",
    };
    for (const auto& c : candidates) {
        if (FileExists(c)) {
            path_ = c;
            return true;
        }
    }
    return false;
}

ProcResult Adb::Run(const std::string& args, DWORD timeout_ms) {
    if (path_.empty()) return {};
    return RunHidden(path_, Widen(args), timeout_ms, cancel_);
}

std::vector<AdbDevice> Adb::Devices() {
    std::vector<AdbDevice> list;
    ProcResult r = Run("devices");
    std::istringstream in(r.out);
    std::string line;
    bool started = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("List of devices", 0) == 0) {
            started = true;
            continue;
        }
        if (!started || line.empty() || line[0] == '*') continue;
        size_t tab = line.find_first_of("\t ");
        if (tab == std::string::npos) continue;
        AdbDevice d;
        d.serial = line.substr(0, tab);
        size_t st = line.find_first_not_of("\t ", tab);
        d.state = st == std::string::npos ? "" : line.substr(st);
        list.push_back(d);
    }
    return list;
}

bool Adb::Connect(const std::string& addr) {
    ProcResult r = Run("connect " + addr, 8000);
    return r.out.find("connected to") != std::string::npos;
}

void Adb::Disconnect(const std::string& addr) { Run("disconnect " + addr, 5000); }

bool Adb::IsQuest(const std::string& serial) {
    ProcResult r = Run("-s " + serial + " shell service check OVRRemoteService", 5000);
    return r.out.find("OVRRemoteService: found") != std::string::npos;
}

Probe Adb::Check(const std::string& serial) {
    // one round trip: quest check, then root and the display service
    ProcResult r = Run("-s " + serial +
                       " shell \"service check OVRRemoteService; echo ---; su -c 'id -u; vndservice check display.qservice'\"",
                       15000);
    if (!r.ran || r.timed_out || r.out.find("---") == std::string::npos) return Probe::Unreachable;
    if (r.out.find("OVRRemoteService: found") == std::string::npos) return Probe::NotQuest;
    std::string after;
    for (char c : r.out.substr(r.out.find("---") + 3))
        if (c != '\r') after += c;
    // "id -u" prints 0 when su worked
    if ((after + "\n").find("\n0\n") == std::string::npos) return Probe::NoRoot;
    if (after.find("display.qservice: found") == std::string::npos) return Probe::NoService;
    return Probe::Ok;
}

bool Adb::SetBrightness(const std::string& serial, int percent) {
    // display.qservice call 48 is SetDisplayBrightnessScale(display, percent)
    ProcResult r = Run("-s " + serial + " shell \"su -c 'vndservice call display.qservice 48 i32 0 i32 " +
                           std::to_string(percent) + "'\"",
                       8000);
    return r.out.find("Result: Parcel") != std::string::npos;
}

bool Adb::FadeBrightness(const std::string& serial, int from, int to) {
    if (from < 1 || from == to) return SetBrightness(serial, to);

    // equal ratios between steps, since eyes notice brightness changes in proportion
    std::string steps;
    int n = std::min(12, std::abs(to - from));
    int last = from;
    for (int i = 1; i < n; i++) {
        int p = (int)std::lround(from * std::pow((double)to / from, (double)i / n));
        if (p == last || p == to) continue;
        steps += " " + std::to_string(p);
        last = p;
    }
    if (steps.empty()) return SetBrightness(serial, to);

    ProcResult r = Run("-s " + serial + " shell \"su -c 'for p in" + steps +
                           "; do vndservice call display.qservice 48 i32 0 i32 $p >/dev/null; sleep 0.025; done; "
                           "vndservice call display.qservice 48 i32 0 i32 " +
                           std::to_string(to) + "'\"",
                       10000);
    return r.out.find("Result: Parcel") != std::string::npos;
}

// the kernel re-sends the unscaled backlight level on every refresh rate change. the scale itself
// survives, so writing the backlight's own value back makes the kernel apply it again.
static const char kWatcherScript[] = R"SH(#!/system/bin/sh
pidf=/data/local/tmp/quest_brightness.pid
if [ -f $pidf ] && grep -q quest_brightness /proc/$(cat $pidf)/cmdline 2>/dev/null; then exit 0; fi
echo $$ > $pidf
b=/sys/class/backlight/panel0-backlight/brightness
last=
while :; do
  f=
  for c in /sys/class/drm/sde-crtc-*/backlight_timing; do
    case "$(cat $c 2>/dev/null)" in 0,*|"") ;; *) f=$c; break;; esac
  done
  if [ -n "$f" ]; then
    d=$(cut -d, -f1 $f)
    if [ -n "$last" ] && [ "$d" != "$last" ]; then
      v=$(cat $b); echo $v > $b
      sleep 0.2
      d=$(cut -d, -f1 $f)
    fi
    last=$d
  fi
  sleep 0.2
done
)SH";
static const char kWatcherPath[] = "/data/local/tmp/quest_brightness_watch.sh";

bool Adb::StartWatcher(const std::string& serial) {
    wchar_t dir[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, dir)) return false;
    std::wstring local = std::wstring(dir) + L"quest_brightness_watch.sh";
    HANDLE h = CreateFileW(local.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, kWatcherScript, (DWORD)strlen(kWatcherScript), &wrote, nullptr);
    CloseHandle(h);
    if (!ok) return false;

    // pushed under another name and renamed, so a copy that's already running isn't disturbed
    std::string tmp = std::string(kWatcherPath) + ".new";
    ProcResult r = Run("-s " + serial + " push \"" + Narrow(local) + "\" " + tmp, 8000);
    DeleteFileW(local.c_str());
    if (r.out.find("pushed") == std::string::npos) return false;
    r = Run("-s " + serial + " shell \"su -c 'mv " + tmp + " " + kWatcherPath + " && nohup sh " + kWatcherPath +
                " >/dev/null 2>&1 &'\"",
            8000);
    return r.ran && !r.timed_out;
}

void Adb::StopWatcher(const std::string& serial) {
    Run("-s " + serial +
            " shell \"su -c 'kill $(cat /data/local/tmp/quest_brightness.pid) 2>/dev/null; rm -f "
            "/data/local/tmp/quest_brightness.pid'\"",
        8000);
}

std::string Adb::WifiIp(const std::string& serial) {
    ProcResult r = Run("-s " + serial + " shell ip -f inet addr show wlan0", 5000);
    size_t p = r.out.find("inet ");
    if (p == std::string::npos) return {};
    p += 5;
    size_t end = r.out.find_first_of("/ \r\n", p);
    return r.out.substr(p, end == std::string::npos ? std::string::npos : end - p);
}

bool Adb::EnableWireless(const std::string& serial, int port) {
    ProcResult r = Run("-s " + serial + " tcpip " + std::to_string(port), 8000);
    return r.ran && !r.timed_out && r.out.find("restarting") != std::string::npos;
}
