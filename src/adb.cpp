#include "adb.h"

#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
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

// while the screen is off for being taken off, this file holds the level to go back to
static const char kScreenOffMarker[] = "/data/local/tmp/quest_screen_off";

static std::string MarkerCmd(int to, int restore_to) {
    if (to > 0) return std::string("; rm -f ") + kScreenOffMarker;
    return "; echo " + std::to_string(std::clamp(restore_to, 1, 100)) + " > " + kScreenOffMarker;
}

bool Adb::SetBrightness(const std::string& serial, int percent, int restore_to) {
    // display.qservice call 48 is SetDisplayBrightnessScale(display, percent)
    ProcResult r = Run("-s " + serial + " shell \"su -c 'vndservice call display.qservice 48 i32 0 i32 " +
                           std::to_string(percent) + MarkerCmd(percent, restore_to) + "'\"",
                       8000);
    return r.out.find("Result: Parcel") != std::string::npos;
}

bool Adb::FadeBrightness(const std::string& serial, int from, int to, int restore_to) {
    if (from < 0 || from == to) return SetBrightness(serial, to, restore_to);

    // equal ratios between steps, since eyes notice brightness changes in proportion.
    // 0 is off, so fades to or from it run through 1.
    int a = std::max(from, 1), b = std::max(to, 1);
    std::string steps;
    int n = std::min(12, std::abs(b - a));
    int last = from;
    for (int i = 1; i < n; i++) {
        int p = (int)std::lround(a * std::pow((double)b / a, (double)i / n));
        if (p == last || p == to) continue;
        steps += " " + std::to_string(p);
        last = p;
    }
    if (steps.empty()) return SetBrightness(serial, to, restore_to);

    ProcResult r = Run("-s " + serial + " shell \"su -c 'for p in" + steps +
                           "; do vndservice call display.qservice 48 i32 0 i32 $p >/dev/null; sleep 0.025; done; "
                           "vndservice call display.qservice 48 i32 0 i32 " +
                           std::to_string(to) + MarkerCmd(to, restore_to) + "'\"",
                       10000);
    return r.out.find("Result: Parcel") != std::string::npos;
}

static std::optional<bool> ParseWear(const std::string& line) {
    if (line.find("Powerstate PROX_ON") != std::string::npos) return true;
    if (line.find("Powerstate PROX_OFF") != std::string::npos) return false;
    return std::nullopt;
}

void Adb::WatchWear(const std::string& serial, const std::function<void(bool)>& on_change,
                    const std::atomic<bool>* cancel) {
    if (path_.empty()) return;

    // the state before we started listening, from what's still in the log
    ProcResult r = RunHidden(path_, Widen("-s " + serial + " shell logcat -d -s SensorService:D"), 10000, cancel);
    std::optional<bool> worn;
    std::istringstream in(r.out);
    std::string line;
    while (std::getline(in, line))
        if (auto w = ParseWear(line)) worn = w;
    on_change(worn.value_or(true));  // nothing in the log, so assume it's on

    std::string pending;
    RunHidden(path_, Widen("-s " + serial + " shell logcat -T 1 -s SensorService:D"), INFINITE, cancel,
              [&](const char* data, size_t n) {
                  pending.append(data, n);
                  size_t nl;
                  while ((nl = pending.find('\n')) != std::string::npos) {
                      if (auto w = ParseWear(pending.substr(0, nl))) on_change(*w);
                      pending.erase(0, nl + 1);
                  }
              });
}

// the kernel re-sends the unscaled backlight level on every refresh rate change. the scale itself
// survives, so writing the backlight's own value back makes the kernel apply it again.
static const char kWatcherScript[] = R"SH(#!/system/bin/sh
pidf=/data/local/tmp/quest_brightness.pid
if [ -f $pidf ] && grep -q quest_brightness /proc/$(cat $pidf)/cmdline 2>/dev/null; then exit 0; fi
echo $$ > $pidf
b=/sys/class/backlight/panel0-backlight/brightness
m=/data/local/tmp/quest_screen_off
last=
n=0
on=0
while :; do
  # the screen was turned off for being taken off. if it's been worn again for a few seconds and
  # nothing turned it back on, steamvr isn't around anymore, so do it here.
  n=$((n+1))
  if [ -f $m ] && [ $((n % 5)) = 0 ]; then
    case "$(logcat -d -s SensorService:D 2>/dev/null | grep Powerstate | tail -n 1)" in
      *PROX_ON*) on=$((on+1));;
      *) on=0;;
    esac
    if [ $on -ge 3 ]; then
      vndservice call display.qservice 48 i32 0 i32 $(cat $m) >/dev/null
      rm -f $m
      on=0
    fi
  elif [ ! -f $m ]; then
    on=0
  fi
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

// the driver's own speed control pulls the fan back down to its 7000 rpm limit within a few
// seconds, so this keeps writing full power straight to it. that runs it at about 10000 rpm.
// steamvr can close without the add-on getting to stop it (another add-on crashing it, say), so
// the add-on touches a file now and then, and this stops by itself once that's gone quiet.
static const char kFanScript[] = R"SH(#!/system/bin/sh
pidf=/data/local/tmp/quest_fan.pid
alive=/data/local/tmp/quest_fan.alive
if [ -f $pidf ] && grep -q quest_fan /proc/$(cat $pidf)/cmdline 2>/dev/null; then exit 0; fi
p=
for h in /sys/class/hwmon/hwmon*; do [ "$(cat $h/name 2>/dev/null)" = pwmfan ] && p=$h/pwm; done
[ -n "$p" ] || exit 1
echo $$ > $pidf
touch $alive
n=0
while :; do
  echo 255 > $p
  sleep 0.5
  n=$((n+1))
  if [ $((n % 20)) = 0 ] && [ $(( $(date +%s) - $(stat -c %Y $alive 2>/dev/null || echo 0) )) -gt 180 ]; then
    rm -f $pidf $alive
    exit 0
  fi
done
)SH";
static const char kFanPath[] = "/data/local/tmp/quest_fan_boost.sh";

bool Adb::RunScript(const std::string& serial, const char* script, const std::string& remote) {
    wchar_t dir[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, dir)) return false;
    std::wstring local = std::wstring(dir) + Widen(remote.substr(remote.rfind('/') + 1));
    HANDLE h = CreateFileW(local.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, script, (DWORD)strlen(script), &wrote, nullptr);
    CloseHandle(h);
    if (!ok) return false;

    // pushed under another name and renamed, so a copy that's already running isn't disturbed
    std::string tmp = remote + ".new";
    ProcResult r = Run("-s " + serial + " push \"" + Narrow(local) + "\" " + tmp, 8000);
    DeleteFileW(local.c_str());
    if (r.out.find("pushed") == std::string::npos) return false;
    // only the script goes in the background, cut off from adb's session, or adb waits for it
    r = Run("-s " + serial + " shell \"su -c 'mv " + tmp + " " + remote + " || exit 1; nohup sh " + remote +
                " </dev/null >/dev/null 2>&1 &'\"",
            8000);
    return r.ran && !r.timed_out;
}

void Adb::KillScript(const std::string& serial, const std::string& pidfile) {
    Run("-s " + serial + " shell \"su -c 'kill $(cat " + pidfile + ") 2>/dev/null; rm -f " + pidfile + "'\"", 8000);
}

// replaces any copy left running from before, so an updated script takes over
bool Adb::StartWatcher(const std::string& serial) {
    StopWatcher(serial);
    return RunScript(serial, kWatcherScript, kWatcherPath);
}
void Adb::StopWatcher(const std::string& serial) { KillScript(serial, "/data/local/tmp/quest_brightness.pid"); }
// replaces any copy left running from before, so an updated script takes over
bool Adb::StartFanBoost(const std::string& serial) {
    StopFanBoost(serial);
    return RunScript(serial, kFanScript, kFanPath);
}
void Adb::KeepFanBoost(const std::string& serial) {
    Run("-s " + serial + " shell \"su -c 'touch /data/local/tmp/quest_fan.alive'\"", 5000);
}
void Adb::StopFanBoost(const std::string& serial) { KillScript(serial, "/data/local/tmp/quest_fan.pid"); }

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

static const char kCameraPath[] = "/data/local/tmp/qcam";
static const char kCameraLog[] = "/data/local/tmp/qcam.log";
// stops every running copy of the helper, found by process name
static const char kKillCamera[] =
    "pkill -9 -x qcam; true";

bool Adb::StartCamera(const std::string& serial, const std::wstring& local_binary, int factor, int top_factor, int port,
                      int mask) {
    StopCamera(serial);
    ProcResult r = Run("-s " + serial + " push \"" + Narrow(local_binary) + "\" " + kCameraPath, 15000);
    if (r.out.find("pushed") == std::string::npos) {
        Log("couldn't copy the camera helper to the headset: %s", r.out.c_str());
        return false;
    }
    char cmd[256];
    snprintf(cmd, sizeof cmd, "chmod 755 %s; nohup %s net %d %d %d %d >%s 2>&1 &", kCameraPath, kCameraPath, factor,
             port, mask, top_factor, kCameraLog);
    r = Run("-s " + serial + " shell \"su -c '" + cmd + "'\"", 8000);
    if (!r.ran || r.timed_out) return false;
    // it injects into the sensors service and then starts listening
    for (int i = 0; i < 20; i++) {
        if (cancel_ && *cancel_) return false;
        Sleep(300);
        r = Run("-s " + serial + " shell cat " + kCameraLog, 5000);
        if (r.out.find("QCAM_LISTENING") != std::string::npos) return true;
        if (r.out.find("not found") != std::string::npos || r.out.find("failed") != std::string::npos) break;
    }
    Log("the camera helper didn't start: %s", r.out.c_str());
    return false;
}

void Adb::StopCamera(const std::string& serial) {
    Run("-s " + serial + " shell \"su -c '" + std::string(kKillCamera) + "'\"", 8000);
}

std::string Adb::ReadRootFile(const std::string& serial, const std::string& path) {
    ProcResult r = Run("-s " + serial + " shell \"su -c 'cat " + path + "'\"", 8000);
    return r.ran && !r.timed_out && r.exit_code == 0 ? r.out : "";
}

bool Adb::Forward(const std::string& serial, int port) {
    std::string p = "tcp:" + std::to_string(port);
    ProcResult r = Run("-s " + serial + " forward " + p + " " + p, 8000);
    return r.ran && !r.timed_out && r.exit_code == 0;
}
