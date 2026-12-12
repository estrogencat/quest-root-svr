// steamvr driver that controls a rooted quest's real backlight brightness.
// turns on steamvr's own display brightness slider for the headset, and sends the level over adb.
#include "address_dialog.h"
#include "adb.h"
#include "headset_finder.h"
#include "util.h"

#include <openvr_driver.h>
#include <shellapi.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using namespace vr;
using Clock = std::chrono::steady_clock;

namespace {

constexpr char kSection[] = "driver_quest_brightness";
constexpr wchar_t kGuideUrl[] = L"https://github.com/estrogencat/quest-root-svr#setting-up-wireless-adb";
constexpr int kDefaultPort = 5555;

// steamvr's own brightness setting, 1.0 = full. steamvr's slider shows it as 100 * gain^(1/2.2),
// and our slider uses the same numbers.
constexpr char kGainSection[] = "steamvr";
constexpr char kGainKey[] = "analogGain";
constexpr float kGamma = 2.2f;
const float kMinGain = std::pow(0.01f, kGamma);  // slider bottom = 1. 0 would turn the screen off.

namespace key {
constexpr char status[] = "status";
// not "enable": steamvr reads driver_<name>/enable to decide whether to load the driver at all
constexpr char enable[] = "control_brightness";
constexpr char brightness[] = "brightness";
constexpr char restore_on_exit[] = "restore_on_exit";
constexpr char smooth[] = "smooth_changes";
constexpr char headset_ip[] = "headset_ip";
constexpr char port[] = "port";
constexpr char auto_find[] = "auto_find";
constexpr char reapply_seconds[] = "reapply_seconds";
constexpr char adb_path[] = "adb_path";
constexpr char find_headset[] = "find_headset";
constexpr char enter_address[] = "enter_address";
constexpr char open_guide[] = "open_guide";
constexpr char supported[] = "headset_supported";  // hidden, remembered between launches
}  // namespace key

// values match the status dropdown in settingsschema.vrsettings
enum class Status : int {
    Starting = 0,
    Searching = 1,
    Active = 2,
    Off = 3,
    NoAdb = 4,
    NeedsPermission = 5,
    CantReach = 6,
    NotSetUp = 7,
    NoWifi = 8,
    WirelessFailed = 9,
    NotFound = 10,
    NoRoot = 11,
    NotSupported = 12,
};

const char* StatusText(Status s) {
    switch (s) {
    case Status::Starting: return "starting up";
    case Status::Searching: return "looking for the headset";
    case Status::Active: return "connected";
    case Status::Off: return "turned off";
    case Status::NoAdb: return "adb isn't installed";
    case Status::NeedsPermission: return "waiting for usb debugging to be allowed in the headset";
    case Status::CantReach: return "can't reach the headset";
    case Status::NotSetUp: return "not set up yet";
    case Status::NoWifi: return "the headset isn't on wifi";
    case Status::WirelessFailed: return "couldn't switch the headset to wireless";
    case Status::NotFound: return "couldn't find the headset";
    case Status::NoRoot: return "the headset isn't rooted, or root access wasn't allowed";
    case Status::NotSupported: return "this headset's display service isn't supported";
    }
    return "?";
}

// what the headset gets, 1-100
// the slider position, 1-100, as steamvr's slider shows it
float GainToSlider(float g) { return std::clamp(100.0f * std::pow(std::max(g, 0.0f), 1.0f / kGamma), 1.0f, 100.0f); }
int GainToLevel(float g) { return (int)std::lround(GainToSlider(g)); }
float LevelToGain(int level) { return std::pow(std::clamp(level, 1, 100) / 100.0f, kGamma); }

// the backlight percent for a slider position. eyes see brightness changes in proportion, so a
// straight line would barely change at the top and drop off fast at the bottom. this curve makes
// each step look about the same, and still runs from 1% at the bottom to 100% at the top.
int GainToBacklight(float g) {
    float t = (GainToSlider(g) - 1.0f) / 99.0f;
    return std::clamp((int)std::lround(1.0f + 99.0f * std::pow(t, kGamma)), 1, 100);
}

std::string GetStr(const char* k, const char* def = "") {
    char buf[512] = {};
    EVRSettingsError e = VRSettingsError_None;
    VRSettings()->GetString(kSection, k, buf, sizeof buf, &e);
    return e == VRSettingsError_None ? buf : def;
}

int GetInt(const char* k, int def) {
    EVRSettingsError e = VRSettingsError_None;
    int v = VRSettings()->GetInt32(kSection, k, &e);
    return e == VRSettingsError_None ? v : def;
}

bool GetBool(const char* k, bool def) {
    EVRSettingsError e = VRSettingsError_None;
    bool v = VRSettings()->GetBool(kSection, k, &e);
    return e == VRSettingsError_None ? v : def;
}

// steamvr's settings slider can save the value as text, so accept any type
int GetLevel(const char* k, int def) {
    EVRSettingsError e = VRSettingsError_None;
    int v = VRSettings()->GetInt32(kSection, k, &e);
    if (e == VRSettingsError_None) return v;
    float f = VRSettings()->GetFloat(kSection, k, &e);
    if (e == VRSettingsError_None) return (int)std::lround(f);
    std::string str = GetStr(k);
    return str.empty() ? def : atoi(str.c_str());
}

float GetGain() {
    EVRSettingsError e = VRSettingsError_None;
    float g = VRSettings()->GetFloat(kGainSection, kGainKey, &e);
    return e == VRSettingsError_None ? g : 1.0f;
}

void OpenUrl(const wchar_t* url) {
    std::wstring u = url;
    std::thread([u] {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(hr)) CoUninitialize();
    }).detach();
}

struct Config {
    std::string ip;
    int port = kDefaultPort;
    bool auto_find = true;
    int reapply_seconds = 15;
    std::string adb_path;
    bool enable = true;
    bool restore_on_exit = true;
    bool smooth = true;

    bool operator==(const Config& o) const {
        return ip == o.ip && port == o.port && auto_find == o.auto_find && reapply_seconds == o.reapply_seconds &&
               adb_path == o.adb_path && enable == o.enable && restore_on_exit == o.restore_on_exit &&
               smooth == o.smooth;
    }
    std::string Address() const { return ip.empty() ? "" : ip + ":" + std::to_string(port); }
};

class Provider : public IServerTrackedDeviceProvider {
public:
    EVRInitError Init(IVRDriverContext* ctx) override {
        VR_INIT_SERVER_DRIVER_CONTEXT(ctx);

        // buttons left switched on from last time shouldn't fire again
        VRSettings()->SetBool(kSection, key::find_headset, false);
        VRSettings()->SetBool(kSection, key::enter_address, false);
        VRSettings()->SetBool(kSection, key::open_guide, false);

        // older builds used this for the on/off toggle
        VRSettings()->RemoveKeyInSection(kSection, "enable");

        cfg_ = ReadConfig();
        status_ = Status::Starting;
        last_gain_ = GetGain();
        last_level_ = GainToLevel(last_gain_);
        VRSettings()->SetInt32(kSection, key::brightness, last_level_);
        want_percent_ = GainToBacklight(last_gain_);
        // show steamvr's slider straight away if this headset worked last time, since the
        // dashboard pages read it once when they load, long before adb has answered
        supported_ = saved_supported_ = GetBool(key::supported, false);
        WriteStatus();
        Log("starting, address='%s', brightness=%d%%", cfg_.Address().c_str(), want_percent_);

        stop_ = false;
        worker_ = std::thread(&Provider::WorkerLoop, this);
        return VRInitError_None;
    }

    void Cleanup() override {
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        dialog_.Close();

        // put the headset back to normal so its own menus aren't dim
        // (with it off, the watcher keeps running so the level survives refresh changes)
        if (cfg_.restore_on_exit && !serial_.empty()) {
            std::atomic<bool> no_cancel{false};
            Adb adb(&no_cancel);
            if (adb.Locate(cfg_.adb_path)) {
                if (!watcher_for_.empty()) adb.StopWatcher(watcher_for_);
                if (sent_percent_ != 100 && adb.SetBrightness(serial_, 100)) Log("set the headset back to 100%%");
            }
        }
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char* const* GetInterfaceVersions() override { return k_InterfaceVersions; }

    void RunFrame() override {
        auto now = Clock::now();
        if (now < next_tick_) return;
        next_tick_ = now + std::chrono::milliseconds(250);

        HandleSettings(now);
        SyncBrightness();
        WriteStatus();
        ApplyHmdProps();
    }

    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {
        // the headset may have reset its brightness while asleep
        std::lock_guard<std::mutex> lk(m_);
        want_apply_ = true;
        cv_.notify_all();
    }

private:
    // ---- main thread ----

    Config ReadConfig() {
        Config c;
        c.ip = GetStr(key::headset_ip);
        c.port = GetInt(key::port, kDefaultPort);
        if (c.port < 1 || c.port > 65535) c.port = kDefaultPort;
        c.auto_find = GetBool(key::auto_find, true);
        c.reapply_seconds = std::max(5, GetInt(key::reapply_seconds, 15));
        c.adb_path = GetStr(key::adb_path, "adb");
        c.enable = GetBool(key::enable, true);
        c.restore_on_exit = GetBool(key::restore_on_exit, true);
        c.smooth = GetBool(key::smooth, true);
        return c;
    }

    void HandleSettings(Clock::time_point now) {
        // save an address found by the worker or typed into the window
        std::optional<std::pair<std::string, int>> found;
        {
            std::lock_guard<std::mutex> lk(m_);
            found.swap(new_address_);
        }
        if (found) {
            VRSettings()->SetString(kSection, key::headset_ip, found->first.c_str());
            VRSettings()->SetInt32(kSection, key::port, found->second);
            Log("saved headset address %s:%d", found->first.c_str(), found->second);
        }

        Config c = ReadConfig();
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!(c == cfg_)) {
                bool address_changed = c.ip != cfg_.ip || c.port != cfg_.port;
                if (c.enable != cfg_.enable) want_apply_ = true;
                cfg_ = c;
                if (address_changed) want_poll_ = true;
                cv_.notify_all();
            }
        }

        // the "buttons" are toggles that switch themselves back off
        if (GetBool(key::find_headset, false)) {
            if (!find_pending_) {
                find_pending_ = true;
                find_reset_after_ = now + std::chrono::milliseconds(1500);
                std::lock_guard<std::mutex> lk(m_);
                want_find_ = true;
                find_running_ = true;
                cv_.notify_all();
            } else if (!FindRunning() && now >= find_reset_after_) {
                VRSettings()->SetBool(kSection, key::find_headset, false);
            }
        } else if (find_pending_ && !FindRunning()) {
            find_pending_ = false;
        }
        if (find_pending_ && FindRunning()) find_reset_after_ = now + std::chrono::milliseconds(1500);

        if (GetBool(key::enter_address, false)) {
            if (!enter_handled_) {
                enter_handled_ = true;
                enter_reset_after_ = now + std::chrono::milliseconds(1500);
                Log("opening the address window");
                dialog_.Open(c.ip, c.port, [this](const std::string& ip, int port) {
                    std::lock_guard<std::mutex> lk(m_);
                    new_address_ = {ip, port};
                    cfg_.ip = ip;  // so the worker uses it right away
                    cfg_.port = port;
                    want_poll_ = true;
                    cv_.notify_all();
                });
            } else if (now >= enter_reset_after_) {
                VRSettings()->SetBool(kSection, key::enter_address, false);
            }
        } else {
            enter_handled_ = false;
        }

        if (GetBool(key::open_guide, false)) {
            if (!guide_handled_) {
                guide_handled_ = true;
                guide_reset_after_ = now + std::chrono::milliseconds(1500);
                OpenUrl(kGuideUrl);
            } else if (now >= guide_reset_after_) {
                VRSettings()->SetBool(kSection, key::open_guide, false);
            }
        } else {
            guide_handled_ = false;
        }
    }

    bool FindRunning() {
        std::lock_guard<std::mutex> lk(m_);
        return find_running_;
    }

    // keeps steamvr's slider and ours in step, and tells the worker about changes
    void SyncBrightness() {
        float gain = GetGain();
        int level = std::clamp(GetLevel(key::brightness, last_level_), 1, 100);

        if (level != last_level_) {
            gain = LevelToGain(level);
            VRSettings()->SetFloat(kGainSection, kGainKey, gain);
            last_level_ = level;
        } else if (std::fabs(gain - last_gain_) > 1e-5f) {
            int d = GainToLevel(gain);
            if (d != level || GetInt(key::brightness, INT_MIN) != d) VRSettings()->SetInt32(kSection, key::brightness, d);
            last_level_ = d;
        }
        last_gain_ = gain;

        int pct = GainToBacklight(gain);
        std::lock_guard<std::mutex> lk(m_);
        if (pct != want_percent_) {
            want_percent_ = pct;
            want_apply_ = true;
            cv_.notify_all();
        }
    }

    void WriteStatus() {
        int s;
        {
            std::lock_guard<std::mutex> lk(m_);
            s = (int)status_;
        }
        if (GetInt(key::status, INT_MIN) != s) VRSettings()->SetInt32(kSection, key::status, s);
    }

    // marks the headset as supporting brightness, which makes steamvr show its slider
    void ApplyHmdProps() {
        bool want;
        {
            std::lock_guard<std::mutex> lk(m_);
            want = cfg_.enable && supported_;
            if (supported_ != saved_supported_) {
                saved_supported_ = supported_;
                VRSettings()->SetBool(kSection, key::supported, supported_);
            }
        }

        CVRPropertyHelpers* props = VRProperties();
        PropertyContainerHandle_t h = props->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        if (h == k_ulInvalidPropertyContainer) return;
        ETrackedPropertyError e = TrackedProp_Success;
        if (props->GetInt32Property(h, Prop_DeviceClass_Int32, &e) != TrackedDeviceClass_HMD) return;

        bool has = props->GetBoolProperty(h, Prop_DisplaySupportsAnalogGain_Bool, &e);
        bool has_ok = e == TrackedProp_Success;
        if (want) {
            if (!has_ok || !has) {
                if (!props_written_) Log("turning on steamvr's brightness slider");
                props->SetFloatProperty(h, Prop_DisplayMinAnalogGain_Float, kMinGain);
                props->SetFloatProperty(h, Prop_DisplayMinUIAnalogGain_Float, kMinGain);
                props->SetFloatProperty(h, Prop_DisplayMaxAnalogGain_Float, 1.0f);
                props->SetBoolProperty(h, Prop_DisplaySupportsAnalogGain_Bool, true);
                props_written_ = true;
            }
        } else if (props_written_ && has_ok && has) {
            props->SetBoolProperty(h, Prop_DisplaySupportsAnalogGain_Bool, false);
            props_written_ = false;
        }
    }

    // ---- worker thread ----

    void SetStatus(Status s) {
        std::lock_guard<std::mutex> lk(m_);
        if (status_ != s) Log("%s", StatusText(s));
        status_ = s;
    }

    void SaveAddress(Config& cfg, const std::string& ip, int port) {
        if (cfg.ip == ip && cfg.port == port) return;
        cfg.ip = ip;
        cfg.port = port;
        std::lock_guard<std::mutex> lk(m_);
        new_address_ = {ip, port};
        cfg_.ip = ip;  // avoids an extra poll once the main thread saves it
        cfg_.port = port;
    }

    // false if steamvr is shutting down
    bool Wait(int ms) {
        std::unique_lock<std::mutex> lk(m_);
        return !cv_.wait_for(lk, std::chrono::milliseconds(ms), [this] { return stop_.load(); });
    }

    bool EnsureAdb(Adb& adb, const Config& cfg) {
        if (adb.Found() && cfg.adb_path == located_for_) return true;
        located_for_ = cfg.adb_path;
        if (adb.Locate(cfg.adb_path)) {
            Log("using adb at %s", Narrow(adb.Path()).c_str());
            return true;
        }
        return false;
    }

    // the level to send right now
    int Target(const Config& cfg) {
        if (!cfg.enable) return 100;
        std::lock_guard<std::mutex> lk(m_);
        return want_percent_;
    }

    bool Send(Adb& adb, const std::string& serial, int pct, const Config& cfg) {
        bool enable = cfg.enable;
        bool ok = cfg.smooth && serial == serial_ ? adb.FadeBrightness(serial, sent_percent_, pct)
                                                   : adb.SetBrightness(serial, pct);
        if (!ok) return false;
        if (pct != sent_percent_) Log("set brightness to %d%%", pct);
        sent_percent_ = pct;

        if (enable && watcher_for_ != serial) {
            if (adb.StartWatcher(serial)) {
                watcher_for_ = serial;
                Log("started the refresh rate watcher on the headset");
            }
        } else if (!enable && !watcher_for_.empty()) {
            adb.StopWatcher(watcher_for_);
            watcher_for_.clear();
        }
        return true;
    }

    // checks a connected device, and sends the brightness if it works
    std::optional<Probe> TryUse(Adb& adb, const std::string& serial, const Config& cfg) {
        Probe p = adb.Check(serial);
        if (p == Probe::Unreachable || p == Probe::NotQuest) return std::nullopt;
        if (p == Probe::NoRoot || p == Probe::NoService) {
            SetStatus(p == Probe::NoRoot ? Status::NoRoot : Status::NotSupported);
            std::lock_guard<std::mutex> lk(m_);
            supported_ = false;
            return p;
        }
        if (!Send(adb, serial, Target(cfg), cfg)) return std::nullopt;
        serial_ = serial;
        {
            std::lock_guard<std::mutex> lk(m_);
            supported_ = true;
        }
        SetStatus(cfg.enable ? Status::Active : Status::Off);
        return p;
    }

    std::optional<Probe> TryAddress(Adb& adb, const std::string& addr, const Config& cfg) {
        for (const auto& d : adb.Devices()) {
            if (d.serial != addr) continue;
            if (d.Ready()) {
                if (auto p = TryUse(adb, addr, cfg)) return p;
                if (adb.Connect(addr)) return TryUse(adb, addr, cfg);
                return std::nullopt;
            }
            adb.Disconnect(addr);  // offline or stuck, start fresh
            break;
        }
        if (!adb.Connect(addr)) return std::nullopt;
        return TryUse(adb, addr, cfg);
    }

    static std::optional<std::pair<std::string, int>> SplitAddress(const std::string& serial) {
        size_t colon = serial.rfind(':');
        if (colon == std::string::npos) return std::nullopt;
        int port = atoi(serial.c_str() + colon + 1);
        if (port < 1 || port > 65535) return std::nullopt;
        return std::make_pair(serial.substr(0, colon), port);
    }

    void Poll(Adb& adb, Config& cfg) {
        if (!EnsureAdb(adb, cfg)) {
            SetStatus(Status::NoAdb);
            return;
        }

        // nothing to undo while it's off and we never changed it
        if (!cfg.enable && (sent_percent_ == 100 || sent_percent_ < 0)) {
            SetStatus(Status::Off);
            return;
        }

        // the quick path: the headset we used last time
        if (!serial_.empty() && Send(adb, serial_, Target(cfg), cfg)) {
            SetStatus(cfg.enable ? Status::Active : Status::Off);
            return;
        }

        std::string target = cfg.Address();
        if (!target.empty() && TryAddress(adb, target, cfg)) return;
        if (stop_) return;

        // the headset might have a new address, so check where virtual desktop is streaming to
        if (cfg.auto_find) {
            std::string ip = FindHeadsetIpFromVirtualDesktop();
            if (!ip.empty() && ip != cfg.ip && TryAddress(adb, ip + ":" + std::to_string(cfg.port), cfg)) {
                SaveAddress(cfg, ip, cfg.port);
                return;
            }
        }
        if (stop_) return;

        // anything else that's already connected, like a usb cable
        auto devices = adb.Devices();
        for (const auto& d : devices) {
            if (!d.Ready() || d.serial == target) continue;
            if (TryUse(adb, d.serial, cfg)) {
                auto a = SplitAddress(d.serial);
                if (a && cfg.ip.empty()) SaveAddress(cfg, a->first, a->second);
                return;
            }
        }

        bool unauthorized = false;
        for (const auto& d : devices) unauthorized |= d.state == "unauthorized";
        SetStatus(unauthorized ? Status::NeedsPermission : target.empty() ? Status::NotSetUp : Status::CantReach);
    }

    // the find headset button: sets up wifi over usb if plugged in, otherwise searches
    bool Find(Adb& adb, Config& cfg) {
        SetStatus(Status::Searching);
        if (!EnsureAdb(adb, cfg)) {
            SetStatus(Status::NoAdb);
            return false;
        }

        for (const auto& usb : adb.Devices()) {
            if (usb.IsNetwork()) continue;
            if (usb.state == "unauthorized") {
                SetStatus(Status::NeedsPermission);
                return false;
            }
            if (!usb.Ready() || !adb.IsQuest(usb.serial)) continue;

            std::string ip = adb.WifiIp(usb.serial);
            if (ip.empty()) {
                SetStatus(Status::NoWifi);
                return false;
            }
            std::string addr = ip + ":" + std::to_string(cfg.port);
            adb.EnableWireless(usb.serial, cfg.port);
            for (int attempt = 0; attempt < 6; attempt++) {
                if (!Wait(1500)) return false;
                if (adb.Connect(addr) && TryUse(adb, addr, cfg)) {
                    SaveAddress(cfg, ip, cfg.port);
                    return true;
                }
            }
            SetStatus(Status::WirelessFailed);
            return false;
        }

        std::string vd_ip = FindHeadsetIpFromVirtualDesktop();
        if (!vd_ip.empty() && TryAddress(adb, vd_ip + ":" + std::to_string(cfg.port), cfg)) {
            SaveAddress(cfg, vd_ip, cfg.port);
            return true;
        }
        if (!cfg.ip.empty() && TryAddress(adb, cfg.Address(), cfg)) return true;

        for (const auto& d : adb.Devices()) {
            if (!d.Ready() || !d.IsNetwork()) continue;
            auto a = SplitAddress(d.serial);
            if (a && TryUse(adb, d.serial, cfg)) {
                SaveAddress(cfg, a->first, a->second);
                return true;
            }
        }

        SetStatus(Status::NotFound);
        return false;
    }

    void WorkerLoop() {
        Adb adb(&stop_);
        auto next_poll = Clock::now();
        std::unique_lock<std::mutex> lk(m_);
        while (!stop_) {
            cv_.wait_until(lk, next_poll, [this] { return stop_ || want_find_ || want_poll_ || want_apply_; });
            if (stop_) break;
            bool do_find = want_find_;
            want_find_ = want_poll_ = want_apply_ = false;
            Config cfg = cfg_;
            lk.unlock();

            if (do_find) {
                serial_.clear();  // look again from scratch
                watcher_for_.clear();
                Find(adb, cfg);
            } else {
                Poll(adb, cfg);
            }

            lk.lock();
            if (do_find) find_running_ = false;
            next_poll = Clock::now() + std::chrono::seconds(cfg_.reapply_seconds);
        }
    }

    // shared between threads, guarded by m_
    std::mutex m_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    Config cfg_;
    Status status_ = Status::Starting;
    int want_percent_ = 100;
    bool supported_ = false;  // a rooted quest answered, so the slider can be shown
    bool saved_supported_ = false;
    std::optional<std::pair<std::string, int>> new_address_;
    bool want_find_ = false, want_poll_ = false, want_apply_ = false, find_running_ = false;

    // main thread only
    Clock::time_point next_tick_{};
    float last_gain_ = 1.0f;
    int last_level_ = 100;
    bool props_written_ = false;
    bool find_pending_ = false, enter_handled_ = false, guide_handled_ = false;
    Clock::time_point find_reset_after_{}, enter_reset_after_{}, guide_reset_after_{};
    AddressDialog dialog_;

    // worker thread only, and Cleanup once it has stopped
    std::string located_for_;
    std::string serial_;       // the headset that worked last
    std::string watcher_for_;  // the headset the watcher script runs on
    int sent_percent_ = -1;  // last level the headset accepted
    std::thread worker_;
};

Provider g_provider;

}  // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* name, int* ret) {
    if (strcmp(name, IServerTrackedDeviceProvider_Version) == 0) return &g_provider;
    if (ret) *ret = VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
