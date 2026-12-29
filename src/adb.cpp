#include "adb.h"

#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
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

// asking for root each time makes magisk start a whole android process to log it, so this asks once
// and keeps that shell open
ProcResult Adb::RunRoot(const std::string& serial, const std::string& cmd, DWORD timeout_ms) {
    if (path_.empty()) return {};
    if (root_for_ != serial) root_.Close();
    const bool was_open = root_.IsOpen();
    for (int i = 0; i < 2; i++) {
        if (!root_.IsOpen()) {
            root_for_ = serial;
            if (!root_.Open(path_, Widen("-s " + serial + " shell su"))) return {};
            // without root it would quietly be a normal shell, or none at all
            ProcResult id = root_.Run("id -u", 8000, cancel_);
            if (id.timed_out || id.out.substr(0, 1) != "0" || id.out.find_first_of("123456789") != std::string::npos) {
                root_.Close();
                return id;
            }
        }
        ProcResult r = root_.Run(cmd, timeout_ms, cancel_);
        // the headset slept or restarted since the last one: try once more from scratch
        if (root_.IsOpen() || !was_open || (cancel_ && *cancel_)) return r;
    }
    return {};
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

static const char kScriptChecks[] =
        "; grep -q quest_brightness /proc/$(cat /data/local/tmp/quest_brightness.pid)/cmdline 2>/dev/null && echo WATCH_ALIVE"
        "; grep -q quest_fan /proc/$(cat /data/local/tmp/quest_fan.pid)/cmdline 2>/dev/null && echo FAN_ALIVE";

bool Adb::CheckScripts(const std::string& serial) {
    ProcResult r = RunRoot(serial, std::string("echo CONNECTED") + kScriptChecks, 8000);
    NoteAlive(r.out);
    return !r.timed_out && r.out.find("CONNECTED") != std::string::npos;
}

static std::string MarkerCmd(int to, int restore_to) {
    if (to > 0) return std::string("; rm -f ") + kScreenOffMarker + kScriptChecks;
    return "; echo " + std::to_string(std::clamp(restore_to, 1, 100)) + " > " + kScreenOffMarker + kScriptChecks;
}

void Adb::NoteAlive(const std::string& out) {
    watcher_alive_ = out.find("WATCH_ALIVE") != std::string::npos;
    fan_alive_ = out.find("FAN_ALIVE") != std::string::npos;
}

bool Adb::SetBrightness(const std::string& serial, int percent, int restore_to) {
    // display.qservice call 48 is SetDisplayBrightnessScale(display, percent)
    ProcResult r = RunRoot(serial, "vndservice call display.qservice 48 i32 0 i32 " +
                           std::to_string(percent) + MarkerCmd(percent, restore_to),
                       8000);
    NoteAlive(r.out);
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

    ProcResult r = RunRoot(serial, "for p in" + steps +
                           "; do vndservice call display.qservice 48 i32 0 i32 $p >/dev/null; sleep 0.025; done; "
                           "vndservice call display.qservice 48 i32 0 i32 " +
                           std::to_string(to) + MarkerCmd(to, restore_to),
                       10000);
    NoteAlive(r.out);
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
// seconds, so this keeps writing the chosen power (0-255) straight to it; full power runs it at
// about 10000 rpm. it only ever raises the fan, so if the headset wants more on its own, it gets it.
// steamvr can close without the add-on getting to stop it (another add-on crashing it, say), so
// the add-on rewrites the level file now and then, and this stops by itself once that's gone quiet.
static const char kFanScript[] = R"SH(#!/system/bin/sh
pidf=/data/local/tmp/quest_fan.pid
lvl=/data/local/tmp/quest_fan.level
if [ -f $pidf ] && grep -q quest_fan /proc/$(cat $pidf)/cmdline 2>/dev/null; then exit 0; fi
p=
for h in /sys/class/hwmon/hwmon*; do [ "$(cat $h/name 2>/dev/null)" = pwmfan ] && p=$h/pwm; done
[ -n "$p" ] || exit 1
echo $$ > $pidf
[ -f $lvl ] || echo 255 > $lvl
n=0
while :; do
  want=$(cat $lvl 2>/dev/null)
  [ -n "$want" ] || want=255
  [ "$(cat $p)" -lt "$want" ] && echo $want > $p
  sleep 0.5
  n=$((n+1))
  if [ $((n % 20)) = 0 ] && [ $(( $(date +%s) - $(stat -c %Y $lvl 2>/dev/null || echo 0) )) -gt 180 ]; then
    rm -f $pidf $lvl
    exit 0
  fi
done
)SH";
static const char kFanPath[] = "/data/local/tmp/quest_fan_boost.sh";

bool Adb::PushScript(const std::string& serial, const std::string& text, const std::string& remote) {
    wchar_t dir[MAX_PATH], local[MAX_PATH];
    DWORD len = GetTempPathW(MAX_PATH, dir);
    if (!len || len >= MAX_PATH || !GetTempFileNameW(dir, L"qrs", 0, local)) return false;
    HANDLE h = CreateFileW(local, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DeleteFileW(local);
        return false;
    }
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, text.data(), (DWORD)text.size(), &wrote, nullptr);
    CloseHandle(h);
    if (!ok || wrote != text.size()) {
        DeleteFileW(local);
        return false;
    }
    ProcResult r = Run("-s " + serial + " push \"" + Narrow(local) + "\" " + remote, 8000);
    DeleteFileW(local);
    return r.ran && !r.timed_out && r.exit_code == 0 && r.out.find("pushed") != std::string::npos;
}

bool Adb::RunScript(const std::string& serial, const char* script, const std::string& remote) {
    // replace a running script only after the upload finishes
    std::string tmp = remote + ".new";
    if (!PushScript(serial, script, tmp)) return false;
    // only the script goes in the background, cut off from adb's session, or adb waits for it
    ProcResult r = Run("-s " + serial + " shell \"su -c 'mv " + tmp + " " + remote + " || exit 1; nohup sh " + remote +
                " </dev/null >/dev/null 2>&1 &'\"",
            8000);
    return r.ran && !r.timed_out;
}

void Adb::KillScript(const std::string& serial, const std::string& pidfile, const std::string& script) {
    // pid files survive reboots. only stop the exact shell command RunScript started.
    RunRoot(serial, "file=" + pidfile + "; script=" + script + R"SH(
pid=$(cat "$file" 2>/dev/null)
case "$pid" in
  ''|0*|1|*[!0-9]*) ;;
  *)
    args=$(tr '\000' ' ' < "/proc/$pid/cmdline" 2>/dev/null)
    case "$args" in
      "sh $script "|"/system/bin/sh $script ") kill "$pid" 2>/dev/null ;;
    esac ;;
esac
rm -f "$file"
)SH", 8000);
}

// replaces any copy left running from before, so an updated script takes over
bool Adb::StartWatcher(const std::string& serial) {
    StopWatcher(serial);
    return RunScript(serial, kWatcherScript, kWatcherPath);
}
void Adb::StopWatcher(const std::string& serial) { KillScript(serial, "/data/local/tmp/quest_brightness.pid", kWatcherPath); }
// replaces any copy left running from before, so an updated script takes over
static int FanPwm(int percent) { return (std::clamp(percent, 40, 100) * 255 + 50) / 100; }

// replaces any copy left running from before, so an updated script takes over
bool Adb::StartFanBoost(const std::string& serial, int percent) {
    StopFanBoost(serial);
    KeepFanBoost(serial, percent);
    return RunScript(serial, kFanScript, kFanPath);
}
Heat Adb::ReadHeat(const std::string& serial) {
    // grep -H prints file:value for many files from one process, which keeps this quick
    ProcResult r = Run("-s " + serial +
                           " shell \"cd /sys/class/thermal && grep -H . thermal_zone*/type thermal_zone*/temp cooling_device*/type cooling_device*/cur_state 2>/dev/null;"
                           " cd /sys/devices/system/cpu/cpufreq && grep -H . policy*/scaling_max_freq policy*/cpuinfo_max_freq;"
                           " echo gpu:$(cat /sys/class/kgsl/kgsl-3d0/max_gpuclk) $(cat /sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies);"
                           " dumpsys thermalservice | grep -m1 'Thermal Status'\"",
                       8000);
    Heat h;
    if (!r.ran || r.timed_out || r.exit_code != 0) return h;
    std::map<std::string, std::string> type;
    std::map<std::string, double> temp, cooling;
    std::map<std::string, double> scaling, full;
    double gpu_max = 0, gpu_top = 0;
    size_t at = 0;
    while (at < r.out.size()) {
        size_t nl = r.out.find('\n', at);
        std::string line = r.out.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        at = nl == std::string::npos ? r.out.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon), val = line.substr(colon + 1);
        size_t slash = key.find('/');
        std::string dir = slash == std::string::npos ? key : key.substr(0, slash);
        std::string file = slash == std::string::npos ? "" : key.substr(slash + 1);
        if (file == "type") type[dir] = val;
        else if (file == "temp") temp[dir] = atof(val.c_str());
        else if (file == "cur_state") cooling[dir] = atof(val.c_str());
        else if (file == "scaling_max_freq") scaling[dir] = atof(val.c_str());
        else if (file == "cpuinfo_max_freq") full[dir] = atof(val.c_str());
        else if (key == "gpu") {
            gpu_max = atof(val.c_str());
            gpu_top = atof(val.c_str() + std::min(val.size(), val.find(' ') + 1));
        } else if (key == "Thermal Status") h.android_status = atoi(val.c_str());
    }
    auto starts = [](const std::string& s, const char* p) { return s.rfind(p, 0) == 0; };
    auto ends = [](const std::string& s, const char* p) {
        size_t n = strlen(p);
        return s.size() >= n && s.compare(s.size() - n, n, p) == 0;
    };
    for (auto& [dir, name] : type) {
        auto t = temp.find(dir);
        if (t == temp.end() || t->second < -100000) continue;
        double c = t->second / 1000.0;
        if (starts(name, "cpu-") && ends(name, "-usr")) h.cpu = std::max(h.cpu, c);
        else if (starts(name, "gpuss-") && ends(name, "-usr")) h.gpu = std::max(h.gpu, c);
        else if (name == "battery") h.battery = c;
    }
    // the headset also lowers its speed limits for a second at a time just to save power, so they
    // only count while something is being held back because of heat
    bool heat_limit = false;
    for (auto& [dir, state] : cooling) {
        const std::string& name = type[dir];
        if (state > 0 && (starts(name, "thermal-") || starts(name, "cpu-isolate"))) heat_limit = true;
    }
    if (!heat_limit) {
        h.ok = h.cpu > 0;
        return h;
    }
    h.capped = true;
    for (auto& [dir, f] : full)
        if (scaling.count(dir) && scaling[dir] < f * 0.95) {
            h.capped_what += (h.capped_what.empty() ? "" : ", ") + dir + " at " + std::to_string((int)(scaling[dir] / f * 100)) + "%";
        }
    if (gpu_top > 0 && gpu_max < gpu_top * 0.95) {
        h.capped_what += (h.capped_what.empty() ? "" : ", ") + std::string("gpu at ") + std::to_string((int)(gpu_max / gpu_top * 100)) + "%";
    }
    h.ok = h.cpu > 0;
    return h;
}

bool Adb::GetNightDisplay(const std::string& serial, bool* on, int* kelvin) {
    ProcResult r = RunRoot(serial, "oculuspreferences --getc night_shift_activated night_shift_color_temperature",
                       8000);
    if (!r.ran || r.timed_out) return false;
    // [night_shift_activated : true] retrieved (user 0) successfully
    size_t a = r.out.find("[night_shift_activated : "), k = r.out.find("[night_shift_color_temperature : ");
    if (a == std::string::npos || k == std::string::npos) return false;
    *on = r.out.compare(a + 25, 4, "true") == 0;
    *kelvin = atoi(r.out.c_str() + k + 33);
    return *kelvin > 0;
}

bool Adb::SetNightDisplay(const std::string& serial, bool on, int kelvin) {
    // the compositor picks up each change straight away
    ProcResult r = RunRoot(serial, "oculuspreferences --setc night_shift_color_temperature " +
                           std::to_string(kelvin) + " night_shift_activated " + (on ? "true" : "false"),
                       8000);
    return r.ran && !r.timed_out && r.out.find("successfully") != std::string::npos;
}

bool Adb::SetMicNoise(const std::string& serial, int mode) {
    // the filter may turn sound down by at most this much: 0 is no limit, 10362 is 10 db
    const std::string most = mode == 1 ? "10362" : "0", bypass = mode == 2 ? "On" : "Off";
    ProcResult r = RunRoot(serial,
        "if tinymix 'Mic DSP Enable' | grep -q On; then "
        "tinymix 'Mic DSP Bypass' | grep -q ': " + bypass + "' || { tinymix 'Mic DSP Bypass' " + (mode == 2 ? "1" : "0") + " && echo changed; }; "
        "tinymix 'MIC DSP MaxNR for AEC' | grep -q ': " + most + " ' || { tinymix 'MIC DSP MaxNR for AEC' " + most + " && echo changed; }; fi",
        8000);
    return r.ran && !r.timed_out && r.out.find("changed") != std::string::npos;
}

void Adb::KeepFanBoost(const std::string& serial, int percent) {
    RunRoot(serial, "echo " + std::to_string(FanPwm(percent)) + " > /data/local/tmp/quest_fan.level",
        5000);
}
void Adb::StopFanBoost(const std::string& serial) { KillScript(serial, "/data/local/tmp/quest_fan.pid", kFanPath); }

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

bool Adb::StartCamera(const std::string& serial, const std::wstring& local_binary, const std::string& view_key,
                      int factor, int top_factor, int port, int mask) {
    StopCamera(serial);
    ProcResult r = Run("-s " + serial + " push \"" + Narrow(local_binary) + "\" " + kCameraPath, 15000);
    if (r.out.find("pushed") == std::string::npos) {
        Log("couldn't copy the camera helper to the headset: %s", r.out.c_str());
        return false;
    }
    char cmd[256];
    snprintf(cmd, sizeof cmd, "chmod 755 %s; QCAM_KEY=%s nohup %s net %d %d %d %d 1 </dev/null >%s 2>&1 &", kCameraPath,
             view_key.c_str(), kCameraPath, factor, port, mask, top_factor, kCameraLog);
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
    RunRoot(serial, std::string(kKillCamera), 8000);
}

std::string Adb::ReadRootFile(const std::string& serial, const std::string& path) {
    ProcResult r = RunRoot(serial, "cat " + path, 8000);
    return r.ran && !r.timed_out && r.exit_code == 0 ? r.out : "";
}

std::string Adb::GuardianDump(const std::string& serial) {
    ProcResult r = Run("-s " + serial + " shell dumpsys activity service com.oculus.guardian", 8000);
    return r.ran && !r.timed_out && r.exit_code == 0 ? r.out : "";
}

bool Adb::Forward(const std::string& serial, int port) {
    std::string p = "tcp:" + std::to_string(port);
    ProcResult r = Run("-s " + serial + " forward " + p + " " + p, 8000);
    return r.ran && !r.timed_out && r.exit_code == 0;
}

// --- virtual desktop ---

static const char kVdCommon[] = R"SH(
pkg=VirtualDesktop.Android
start_vd() { am start -n "$(cmd package resolve-activity --brief $pkg | tail -1)" >/dev/null 2>&1; }
)SH";

// get | on | off. vd is stopped while its file changes, so it can't write over it.
static const char kVdMultiModalScript[] = R"SH(
f="/data/data/$pkg/files/.config/Virtual Desktop/SharedUserSettings.json"
cur=$(cat "$f" 2>/dev/null)
case "$cur" in *'"UseMultiModal":true'*) on=1;; *) on=0;; esac
want=$on
[ "$1" = on ] && want=1
[ "$1" = off ] && want=0
if [ "$want" != "$on" ]; then
  running=$(pidof $pkg)
  am force-stop $pkg
  cur=$(cat "$f" 2>/dev/null)
  [ -n "$cur" ] || cur='{}'
  cur=$(printf '%s\n' "$cur" | sed -e 's/,"UseMultiModal":[a-z]*//' -e 's/"UseMultiModal":[a-z]*,\{0,1\}//')
  if [ $want = 1 ]; then
    case "$cur" in '{}') cur='{"UseMultiModal":true}';; *) cur="${cur%\}},\"UseMultiModal\":true}";; esac
  fi
  mkdir -p "$(dirname "$f")"
  printf '%s' "$cur" > "$f"
  chown $(stat -c %u:%g "/data/data/$pkg/files") "$f"
  chmod 600 "$f"
  restorecon "$f" 2>/dev/null
  [ -n "$running" ] && start_vd
fi
echo "VD_MULTIMODAL=$want"
)SH";
static const char kVdMultiModalPath[] = "/data/local/tmp/quest_vd_multimodal.sh";

// args: injector, hook. vd makes its hand trackers a moment after it starts; the hook saves the
// mesh then
static const char kHandMeshScript[] = R"SH(
c=/data/data/$pkg/cache
rm -f $c/handmesh_1.bin $c/handmesh_2.bin /data/local/tmp/handmesh_*.bin
am force-stop $pkg
chmod 755 $1
chmod 644 $2
$1 inject $pkg $2 20 </dev/null >/data/local/tmp/qhands.log 2>&1 &
sleep 0.3
start_vd
n=0
while [ $n -lt 60 ] && ! { [ -s $c/handmesh_1.bin ] && [ -s $c/handmesh_2.bin ]; }; do sleep 0.5; n=$((n+1)); done
if [ -s $c/handmesh_1.bin ] && [ -s $c/handmesh_2.bin ]; then
  cp $c/handmesh_1.bin $c/handmesh_2.bin /data/local/tmp/ && chmod 644 /data/local/tmp/handmesh_*.bin
  echo HANDMESH_OK
else
  echo HANDMESH_NONE
  cat /data/local/tmp/qhands.log
fi
rm -f $1 $2 /data/local/tmp/qhands.log
)SH";
static const char kHandMeshPath[] = "/data/local/tmp/quest_handmesh.sh";

ProcResult Adb::RunRootScript(const std::string& serial, const char* script, const std::string& remote,
                              const std::string& args, DWORD timeout_ms) {
    if (!PushScript(serial, std::string(kVdCommon) + script, remote)) return {};
    return Run("-s " + serial + " shell \"su -c 'sh " + remote + " " + args + "; rm -f " + remote + "'\"", timeout_ms);
}

bool Adb::Push(const std::string& serial, const std::wstring& local, const std::string& remote, const char* mode) {
    ProcResult r = Run("-s " + serial + " push \"" + Narrow(local) + "\" " + remote, 15000);
    if (r.out.find("pushed") == std::string::npos) return false;
    Run("-s " + serial + " shell chmod " + mode + " " + remote, 5000);
    return true;
}

static bool ParseMultiModal(const ProcResult& r, bool* on) {
    size_t p = r.out.find("VD_MULTIMODAL=");
    if (p == std::string::npos) return false;
    *on = r.out[p + 14] == '1';
    return true;
}

bool Adb::GetVdMultiModal(const std::string& serial, bool* on) {
    return ParseMultiModal(RunRootScript(serial, kVdMultiModalScript, kVdMultiModalPath, "get", 10000), on);
}

bool Adb::SetVdMultiModal(const std::string& serial, bool on) {
    bool now = false;
    ProcResult r = RunRootScript(serial, kVdMultiModalScript, kVdMultiModalPath, on ? "on" : "off", 20000);
    return ParseMultiModal(r, &now) && now == on;
}

bool Adb::GrabHandMesh(const std::string& serial, const std::wstring& injector, const std::wstring& hook,
                       const std::wstring& out_dir, std::string* why) {
    const std::string inj = "/data/local/tmp/quest_handinject", lib = "/data/local/tmp/libqhands.so";
    if (!Push(serial, injector, inj, "755") || !Push(serial, hook, lib, "644")) {
        *why = "couldn't copy the helper to the headset";
        return false;
    }
    ProcResult r = RunRootScript(serial, kHandMeshScript, kHandMeshPath, inj + " " + lib, 60000);
    if (r.out.find("HANDMESH_OK") == std::string::npos) {
        if (r.out.find("isn't running") != std::string::npos || r.out.find("attach") != std::string::npos)
            *why = "couldn't get into virtual desktop on the headset (this needs root)";
        else if (r.out.find("HANDMESH_NONE") != std::string::npos)
            *why = "virtual desktop didn't start hand tracking; check that hand tracking is on in its settings";
        else
            *why = "this needs root";
        return false;
    }
    for (int h = 1; h <= 2; h++) {
        std::string name = "handmesh_" + std::to_string(h) + ".bin";
        ProcResult p = Run("-s " + serial + " pull /data/local/tmp/" + name + " \"" + Narrow(out_dir + L"\\" + Widen(name)) + "\"", 15000);
        if (p.out.find("pulled") == std::string::npos) {
            *why = "couldn't copy the hand shape from the headset";
            return false;
        }
    }
    Run("-s " + serial + " shell \"su -c 'rm -f /data/local/tmp/handmesh_*.bin'\"", 5000);
    return true;
}
