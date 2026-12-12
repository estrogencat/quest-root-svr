// steamvr driver that controls a rooted quest's real backlight brightness.
// turns on steamvr's own display brightness slider for the headset, and sends the level over adb.
#include "address_dialog.h"
#include "adb.h"
#include "headset_finder.h"
#include "quest_camera.h"
#include "util.h"
#include "vd_hook.h"

#include <winsock2.h>
#include <ws2tcpip.h>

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
#include <functional>
#include <vector>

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
constexpr char off_when_removed[] = "display_off_when_removed";
constexpr char tell_steamvr[] = "report_wear_to_steamvr";
constexpr char fan_boost[] = "fan_boost";
constexpr char passthrough[] = "camera_passthrough";
constexpr char passthrough_factor[] = "passthrough_factor";      // hidden: 1 = full size, 2 = half
constexpr char passthrough_top_factor[] = "passthrough_top_factor";  // hidden: same, for the upper cameras
constexpr char passthrough_lead_ms[] = "passthrough_lead_ms";    // camera delay correction
constexpr char passthrough_size[] = "passthrough_size";          // hidden: percent
constexpr char passthrough_distance_cm[] = "passthrough_distance_cm";  // hidden: how far away things are assumed to be
constexpr char passthrough_rgbx[] = "passthrough_rgbx";  // hidden: older frame format, in case yuyv misbehaves
constexpr char calibration[] = "camera_calibration";             // hidden, remembered between launches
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
    char buf[4096] = {};  // the camera calibration is long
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
    bool off_when_removed = true;
    bool tell_steamvr = true;
    bool fan_boost = false;
    bool passthrough = false;
    int passthrough_factor = 1;
    int passthrough_top_factor = 2;
    int passthrough_lead_ms = 18;
    int passthrough_size = 100;

    bool operator==(const Config& o) const {
        return ip == o.ip && port == o.port && auto_find == o.auto_find && reapply_seconds == o.reapply_seconds &&
               adb_path == o.adb_path && enable == o.enable && restore_on_exit == o.restore_on_exit &&
               smooth == o.smooth && off_when_removed == o.off_when_removed && tell_steamvr == o.tell_steamvr &&
               fan_boost == o.fan_boost && passthrough == o.passthrough &&
               passthrough_factor == o.passthrough_factor && passthrough_top_factor == o.passthrough_top_factor &&
               passthrough_lead_ms == o.passthrough_lead_ms && passthrough_size == o.passthrough_size;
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

        if (cfg_.passthrough) {
            ConfigureCamera();
            vdhook::SetCamera(&camera_);
            // load among the headset drivers next time, ahead of the one that adds the headset
            if (GetInt("loadPriority", 0) < 100) VRSettings()->SetInt32(kSection, "loadPriority", 100);
            vdhook::WatchDeviceAdded();
            if (vdhook::Install()) Log("note: the headset was added before this driver loaded");
        }

        stop_ = false;
        worker_ = std::thread(&Provider::WorkerLoop, this);
        wear_thread_ = std::thread(&Provider::WearLoop, this);
        camera_thread_ = std::thread(&Provider::CameraLoop, this);
        placeholder_thread_ = std::thread(&Provider::PlaceholderLoop, this);
        return VRInitError_None;
    }

    void Cleanup() override {
        Log("steamvr is closing, cleaning up");
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        wear_cancel_ = true;
        camera_.Close();

        // steamvr gives drivers about 10 seconds to close before it gives up on them, so put the
        // headset back to normal first, then wait for the threads only briefly
        std::string camera_on;
        {
            std::lock_guard<std::mutex> lk(m_);
            camera_on = camera_on_;
        }
        {
            std::atomic<bool> no_cancel{false};
            Adb adb(&no_cancel);
            if (adb.Locate(cfg_.adb_path)) {
                if (!fan_for_.empty()) {
                    adb.StopFanBoost(fan_for_);
                    Log("stopped the fan boost");
                }
                // the screen is always turned back on if it was off for being taken off.
                // (with reset off, the watcher keeps running so the level survives refresh changes)
                bool screen_off = sent_percent_ == 0;
                if ((cfg_.restore_on_exit || screen_off) && !serial_.empty()) {
                    int to = cfg_.restore_on_exit ? 100 : std::max(want_percent_, 1);
                    if (cfg_.restore_on_exit && !watcher_for_.empty()) adb.StopWatcher(watcher_for_);
                    if (sent_percent_ != to && adb.SetBrightness(serial_, to)) Log("set the headset back to %d%%", to);
                }
                if (!camera_on.empty()) adb.StopCamera(camera_on);
            }
        }

        auto give_up = Clock::now() + std::chrono::seconds(4);
        auto done = [&] { return worker_done_ && wear_done_ && camera_done_ && placeholder_done_; };
        while (!done() && Clock::now() < give_up) Sleep(20);
        bool all_done = done();
        for (std::thread* t : {&worker_, &wear_thread_, &camera_thread_, &placeholder_thread_})
            if (t->joinable()) all_done ? t->join() : t->detach();
        if (!all_done) Log("some background work was still busy, left it to finish");
        vdhook::Uninstall();
        dialog_.Close();
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char* const* GetInterfaceVersions() override { return k_InterfaceVersions; }

    void RunFrame() override {
        auto now = Clock::now();
        if (now < next_tick_) return;
        next_tick_ = now + std::chrono::milliseconds(250);

        HandleSettings(now);
        SyncBrightness();
        UpdateWear(now);
        WriteStatus();
        ApplyHmdProps();
        SetupCamera();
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
        c.reapply_seconds = std::clamp(GetInt(key::reapply_seconds, 15), 5, 120);  // fan boost wants a sign of life within 3 minutes
        c.adb_path = GetStr(key::adb_path, "adb");
        c.enable = GetBool(key::enable, true);
        c.restore_on_exit = GetBool(key::restore_on_exit, true);
        c.smooth = GetBool(key::smooth, true);
        c.off_when_removed = GetBool(key::off_when_removed, true);
        c.tell_steamvr = GetBool(key::tell_steamvr, true);
        c.fan_boost = GetBool(key::fan_boost, false);
        c.passthrough = GetBool(key::passthrough, false);
        c.passthrough_factor = std::clamp(GetInt(key::passthrough_factor, 1), 1, 4);
        c.passthrough_top_factor = std::clamp(GetInt(key::passthrough_top_factor, 2), 1, 4);
        c.passthrough_lead_ms = std::clamp(GetInt(key::passthrough_lead_ms, 18), 0, 30);
        c.passthrough_size = std::clamp(GetInt(key::passthrough_size, 100), 50, 200);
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
                if (c.enable != cfg_.enable || c.off_when_removed != cfg_.off_when_removed || c.fan_boost != cfg_.fan_boost)
                    want_apply_ = true;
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

    // the sensor flickers while the headset is being adjusted, so taking it off only counts
    // once it has stayed off for a moment. putting it on counts straight away.
    void UpdateWear(Clock::time_point now) {
        bool worn;
        bool tell;
        {
            std::lock_guard<std::mutex> lk(m_);
            bool settled = now - raw_changed_at_ >= std::chrono::milliseconds(kOffDelayMs);
            worn = raw_worn_ || !settled;
            if (worn != worn_) {
                worn_ = worn;
                Log(worn ? "headset put on" : "headset taken off");
                if (cfg_.off_when_removed) {
                    want_apply_ = true;
                    cv_.notify_all();
                }
            }
            tell = cfg_.tell_steamvr;
        }
        if (prox_input_ != k_ulInvalidInputComponentHandle) {
            bool report = worn || !tell;
            if (report != prox_reported_) {
                VRDriverInput()->UpdateBooleanComponent(prox_input_, report, 0);
                prox_reported_ = report;
            }
        }
    }

    // gives the headset a face sensor input, which steamvr uses to tell whether it's being worn
    void AddProximityInput(PropertyContainerHandle_t h) {
        if (prox_tried_) return;
        prox_tried_ = true;
        EVRInputError e = VRDriverInput()->CreateBooleanComponent(h, "/proximity", &prox_input_);
        if (e != VRInputError_None) {
            prox_input_ = k_ulInvalidInputComponentHandle;
            Log("couldn't add the face sensor to steamvr's headset (error %d)", (int)e);
            return;
        }
        VRProperties()->SetBoolProperty(h, Prop_ContainsProximitySensor_Bool, true);
        VRDriverInput()->UpdateBooleanComponent(prox_input_, true, 0);
        prox_reported_ = true;
        Log("added the face sensor to steamvr's headset");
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

        bool tell;
        {
            std::lock_guard<std::mutex> lk(m_);
            tell = cfg_.tell_steamvr && wear_seen_;
        }
        if (tell) AddProximityInput(h);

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
        if (cfg.off_when_removed && !worn_) return 0;
        return want_percent_;
    }

    bool Send(Adb& adb, const std::string& serial, int pct, const Config& cfg) {
        bool enable = cfg.enable;
        int restore_to;
        {
            std::lock_guard<std::mutex> lk(m_);
            restore_to = want_percent_;
        }
        bool ok = cfg.smooth && serial == serial_ ? adb.FadeBrightness(serial, sent_percent_, pct, restore_to)
                                                   : adb.SetBrightness(serial, pct, restore_to);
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

        if (cfg.fan_boost && fan_for_ != serial) {
            if (adb.StartFanBoost(serial)) {
                fan_for_ = serial;
                Log("started the fan boost");
            }
        } else if (cfg.fan_boost) {
            adb.KeepFanBoost(serial);
        } else if (!cfg.fan_boost && !fan_for_.empty()) {
            adb.StopFanBoost(fan_for_);
            fan_for_.clear();
            Log("stopped the fan boost");
        }
        return true;
    }

    // checks a connected device, and sends the brightness if it works
    std::optional<Probe> TryUse(Adb& adb, const std::string& serial, const Config& cfg) {
        auto t = Clock::now();
        Probe p = adb.Check(serial);
        took_.check += Clock::now() - t;
        if (p == Probe::Unreachable || p == Probe::NotQuest) return std::nullopt;
        if (p == Probe::NoRoot || p == Probe::NoService) {
            SetStatus(p == Probe::NoRoot ? Status::NoRoot : Status::NotSupported);
            std::lock_guard<std::mutex> lk(m_);
            supported_ = false;
            return p;
        }
        t = Clock::now();
        bool sent = Send(adb, serial, Target(cfg), cfg);
        took_.send += Clock::now() - t;
        if (!sent) return std::nullopt;
        serial_ = serial;
        {
            std::lock_guard<std::mutex> lk(m_);
            supported_ = true;
            if (wear_serial_ != serial) {
                wear_serial_ = serial;
                wear_cancel_ = true;  // listen to the new one
            }
        }
        SetStatus(cfg.enable ? Status::Active : Status::Off);
        return p;
    }

    std::optional<Probe> TryAddress(Adb& adb, const std::string& addr, const Config& cfg) {
        auto t = Clock::now();
        auto devices = adb.Devices();
        took_.devices += Clock::now() - t;
        auto connect = [&] {
            auto t = Clock::now();
            bool ok = adb.Connect(addr);
            took_.connect += Clock::now() - t;
            return ok;
        };
        for (const auto& d : devices) {
            if (d.serial != addr) continue;
            if (d.Ready()) {
                if (auto p = TryUse(adb, addr, cfg)) return p;
                if (connect()) return TryUse(adb, addr, cfg);
                return std::nullopt;
            }
            adb.Disconnect(addr);  // offline or stuck, start fresh
            break;
        }
        if (!connect()) return std::nullopt;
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
        // how long the first connection takes, to spot slow starts
        auto t0 = Clock::now();
        auto secs = [](Clock::duration d) { return std::chrono::duration<double>(d).count(); };
        bool first = serial_.empty();
        struct Report {
            std::function<void()> f;
            ~Report() { f(); }
        } report{[&] {
            double total = secs(Clock::now() - t0);
            if (first && !serial_.empty() && total > 3)
                Log("connecting to the headset took %.1f s (adb %.1f, device list %.1f, connect %.1f, check %.1f, setup %.1f)",
                    total, secs(adb_ready_at_ - t0), secs(took_.devices), secs(took_.connect), secs(took_.check),
                    secs(took_.send));
            took_ = {};
        }};
        if (!EnsureAdb(adb, cfg)) {
            SetStatus(Status::NoAdb);
            return;
        }

        adb_ready_at_ = Clock::now();

        // nothing to undo while it's off and we never changed it
        if (!cfg.enable && (sent_percent_ == 100 || sent_percent_ < 0) && !cfg.fan_boost && fan_for_.empty()) {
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
                fan_for_.clear();
                Find(adb, cfg);
            } else {
                Poll(adb, cfg);
            }

            lk.lock();
            if (do_find) find_running_ = false;
            next_poll = Clock::now() + std::chrono::seconds(cfg_.reapply_seconds);
        }
        worker_done_ = true;
    }

    // follows the face sensor on whichever headset the worker is using
    void WearLoop() {
        while (!stop_) {
            std::string serial, adb_path;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait_for(lk, std::chrono::seconds(2), [this] { return stop_.load(); });
                if (stop_) break;
                serial = wear_serial_;
                adb_path = cfg_.adb_path;
                wear_cancel_ = false;
            }
            if (serial.empty()) continue;

            Adb adb(&wear_cancel_);
            if (!adb.Locate(adb_path)) continue;
            adb.WatchWear(serial, [this](bool worn) {
                std::lock_guard<std::mutex> lk(m_);
                if (worn != raw_worn_) raw_changed_at_ = Clock::now();
                raw_worn_ = worn;
                wear_seen_ = true;
            }, &wear_cancel_);
        }
        wear_done_ = true;
    }

    // ---- camera passthrough ----

    static constexpr int kCameraPort = 27800;
    static constexpr int kCameraMask = 15;  // all four

    // the camera helper ships next to the driver: quest_brightness\resources\qcam
    static std::wstring HelperPath() {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&HelperPath, &self);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(self, path, MAX_PATH);
        std::wstring p = path;
        for (int i = 0; i < 3; i++) p = p.substr(0, p.find_last_of(L'\\'));  // up from bin\win64\x.dll
        return p + L"\\resources\\qcam";
    }

    // calibration is remembered as numbers: f cx cy k0-k5 rot(9) pos(3) p0 p1, cameras split by ';'
    static std::string CalToString(const CameraCal& c) {
        std::string s;
        char b[40];
        auto add = [&](double d) { snprintf(b, sizeof b, "%.9g ", d); s += b; };
        add(c.f); add(c.cx); add(c.cy);
        for (double k : c.k) add(k);
        for (auto& r : c.rot) for (double v : r) add(v);
        for (double v : c.pos) add(v);
        add(c.p[0]); add(c.p[1]);
        return s;
    }

    static bool CalFromString(const std::string& s, CameraCal* c) {
        double v[23];
        const char* p = s.c_str();
        for (int i = 0; i < 23; i++) {
            char* e = nullptr;
            v[i] = strtod(p, &e);
            if (e == p) return false;
            p = e;
        }
        c->f = v[0]; c->cx = v[1]; c->cy = v[2];
        for (int i = 0; i < 6; i++) c->k[i] = v[3 + i];
        for (int i = 0; i < 9; i++) c->rot[i / 3][i % 3] = v[9 + i];
        for (int i = 0; i < 3; i++) c->pos[i] = v[18 + i];
        c->p[0] = v[21]; c->p[1] = v[22];
        return true;
    }

    // sets up the camera on steamvr's headset once passthrough is on and virtual desktop is in use
    void SetupCamera() {
        bool want;
        {
            std::lock_guard<std::mutex> lk(m_);
            want = cfg_.passthrough;
        }
        passthrough_on_ = want;
        if (!want || camera_.Ready() || camera_failed_) return;
        if (!vdhook::Install()) return;

        CVRPropertyHelpers* props = VRProperties();
        PropertyContainerHandle_t h = props->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        if (h == k_ulInvalidPropertyContainer) return;
        ETrackedPropertyError e = TrackedProp_Success;
        if (props->GetInt32Property(h, Prop_DeviceClass_Int32, &e) != TrackedDeviceClass_HMD) return;

        if (!camera_configured_) ConfigureCamera();
        if (camera_.Setup(h)) {
            vdhook::SetCamera(&camera_);
            Log(cal_from_headset_ ? "using the headset's own camera calibration" : "using typical camera calibration for now");
        } else {
            camera_failed_ = true;
        }
    }

    // the saved calibration from the headset, or typical values until it's been read
    void ConfigureCamera() {
        CameraCal cal[QuestCamera::kCams];
        std::string saved = GetStr(key::calibration);
        cal_from_headset_ = true;
        size_t at = 0;
        for (int c = 0; c < QuestCamera::kCams; c++) {
            size_t semi = saved.find(';', at);
            if (!CalFromString(saved.substr(at, semi == std::string::npos ? std::string::npos : semi - at), &cal[c]))
                cal_from_headset_ = false;
            at = semi == std::string::npos ? saved.size() : semi + 1;
        }
        if (!cal_from_headset_)
            for (int c = 0; c < QuestCamera::kCams; c++) cal[c] = DefaultCalibration(c);
        camera_.Configure(cal, GetInt(key::passthrough_distance_cm, 150) / 100.0, !GetBool(key::passthrough_rgbx, false));
        camera_configured_ = true;
    }

    static bool RecvAll(SOCKET s, char* buf, int n) {
        while (n > 0) {
            int got = recv(s, buf, n, 0);
            if (got <= 0) return false;
            buf += got;
            n -= got;
        }
        return true;
    }

    static SOCKET ConnectTo(const std::string& host, int port) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return INVALID_SOCKET;
        SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (s != INVALID_SOCKET && connect(s, res->ai_addr, (int)res->ai_addrlen) != 0) {
            closesocket(s);
            s = INVALID_SOCKET;
        }
        freeaddrinfo(res);
        if (s == INVALID_SOCKET) return s;
        DWORD timeout = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout);
        BOOL one = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
        return s;
    }

    // reads frames from the helper and hands them to steamvr, until it's no longer wanted
    void ReceiveFrames(SOCKET s, int factor, int top_factor) {
        int factors[4];
        for (int c = 0; c < 4; c++) factors[c] = (c == 0 || c == 3) ? top_factor : factor;
        std::vector<uint8_t> cells[4];
        bool have[4] = {}, fresh[4] = {};
        LARGE_INTEGER fq;
        QueryPerformanceFrequency(&fq);
        const int64_t freq = fq.QuadPart;
        int64_t offsets[150];
        int noff = 0, ioff = 0;
        uint32_t last32 = 0;
        int64_t wraps = 0, set_stamp = 0;
        bool first = true;
        int frames = 0;
        static const char kMagic[] = "QC4FRAME";

        // one picture per round of camera frames. the cameras take their pictures together, but
        // they can arrive a few ms apart; mixing a new frame from one with an old one from another
        // would make the view jump
        auto push = [&] {
            int lead_ms, size;
            {
                std::lock_guard<std::mutex> lk(m_);
                lead_ms = cfg_.passthrough_lead_ms;
                size = cfg_.passthrough_size;
            }
            int64_t best = offsets[0];
            for (int i = 1; i < noff; i++) best = std::min(best, offsets[i]);
            int64_t capture = set_stamp + best - (int64_t)lead_ms * freq / 1000;
            const uint8_t* pics[4] = {cells[0].data(), cells[1].data(), cells[2].data(), cells[3].data()};
            camera_.PushFrame(pics, factors, size / 100.0, capture);
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            last_real_frame_ = now.QuadPart;
            for (bool& f : fresh) f = false;
            if (++frames == 1) Log("passthrough is running");
        };

        while (!stop_ && passthrough_on_ && camera_.Wanted()) {
            char hdr[13];
            if (!RecvAll(s, hdr, 8)) return;
            while (memcmp(hdr, kMagic, 8) != 0) {  // resync
                memmove(hdr, hdr + 1, 7);
                if (!RecvAll(s, hdr + 7, 1)) return;
            }
            if (!RecvAll(s, hdr + 8, 5)) return;
            uint8_t mask = (uint8_t)hdr[8];
            uint32_t stamp32;
            memcpy(&stamp32, hdr + 9, 4);

            // headset clock -> this pc's: the quickest recent delivery is closest to the real offset
            if (!first && stamp32 < last32 && last32 - stamp32 > 0x80000000u) wraps += 1LL << 32;
            first = false;
            last32 = stamp32;
            int64_t stamp_ticks = (int64_t)(((double)wraps + stamp32) / 1000.0 * (double)freq);
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            offsets[ioff] = now.QuadPart - stamp_ticks;
            ioff = (ioff + 1) % 150;
            if (noff < 150) noff++;

            // a camera that's already new again means the last round is as complete as it gets
            bool any_fresh = false, repeat = false;
            for (int c = 0; c < 4; c++) {
                any_fresh |= fresh[c];
                repeat |= fresh[c] && (mask & (1 << c));
            }
            if (repeat && have[0] && have[1] && have[2] && have[3]) push();
            if (!any_fresh || repeat) set_stamp = stamp_ticks;

            for (int c = 0; c < 4; c++) {
                if (!(mask & (1 << c))) continue;
                int n = (QuestCamera::kRawW / factors[c]) * (QuestCamera::kRawH / factors[c]);
                cells[c].resize((size_t)n);
                if (!RecvAll(s, (char*)cells[c].data(), n)) return;
                have[c] = fresh[c] = true;
            }
            if (fresh[0] && fresh[1] && fresh[2] && fresh[3]) push();
        }
    }

    // steamvr gives up on a camera that sends nothing for a while, so show plain gray while the
    // real feed is starting up (connecting to the headset can take several seconds)
    void PlaceholderLoop() {
        LARGE_INTEGER fq;
        QueryPerformanceFrequency(&fq);
        while (!stop_) {
            Sleep(100);
            if (!passthrough_on_ || !camera_.Ready() || !camera_.Wanted()) continue;
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            if (now.QuadPart - last_real_frame_ < fq.QuadPart / 2) continue;
            camera_.PushPlaceholder(now.QuadPart);
        }
        placeholder_done_ = true;
    }

    // runs the camera helper on the headset while steamvr wants the camera, and feeds frames to it
    void CameraLoop() {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        Adb adb(&stop_);
        std::string running_on, adb_path;
        int running_factor = 0;
        bool cal_read = false;
        auto idle_since = Clock::now();

        while (!stop_) {
            Config cfg;
            std::string serial;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait_for(lk, std::chrono::milliseconds(500), [this] { return stop_.load(); });
                if (stop_) break;
                cfg = cfg_;
                serial = wear_serial_;
                adb_path = cfg_.adb_path;
            }
            bool want = cfg.passthrough && camera_.Ready() && camera_.Wanted() && !serial.empty();
            if (!want) {
                if (!running_on.empty() && Clock::now() - idle_since > std::chrono::seconds(60)) {
                    adb.StopCamera(running_on);
                    running_on.clear();
                    Log("stopped the camera helper, since nothing is using the camera");
                }
                continue;
            }
            if (!adb.Found() && !adb.Locate(cfg.adb_path)) continue;

            if (!cal_read) {
                cal_read = true;
                std::string json = adb.ReadRootFile(serial, "/persist/calibration/camera_calibration.json");
                std::string s;
                bool ok = true;
                for (int c = 0; c < QuestCamera::kCams && ok; c++) {
                    CameraCal cal;
                    ok = ParseCalibration(json, c, &cal);
                    s += (c ? ";" : "") + CalToString(cal);
                }
                if (ok) {
                    if (s != GetStr(key::calibration)) {
                        VRSettings()->SetString(kSection, key::calibration, s.c_str());
                        Log("read the headset's camera calibration; it'll be used from the next time steamvr starts");
                    }
                } else {
                    Log("couldn't read the headset's camera calibration, so typical values are used");
                }
            }

            int factors = cfg.passthrough_factor * 10 + cfg.passthrough_top_factor;
            if (running_on != serial || running_factor != factors) {
                Log("starting the camera helper on the headset");
                if (!adb.StartCamera(serial, HelperPath(), cfg.passthrough_factor, cfg.passthrough_top_factor,
                                     kCameraPort, kCameraMask)) {
                    running_on.clear();
                    std::unique_lock<std::mutex> lk(m_);
                    cv_.wait_for(lk, std::chrono::seconds(5), [this] { return stop_.load(); });
                    continue;
                }
                running_on = serial;
                running_factor = factors;
                std::lock_guard<std::mutex> lk(m_);
                camera_on_ = serial;
            }

            auto addr = SplitAddress(serial);
            std::string host = addr ? addr->first : "127.0.0.1";
            if (!addr) adb.Forward(serial, kCameraPort);  // usb: through adb instead of wifi
            SOCKET s = INVALID_SOCKET;
            for (int i = 0; i < 3 && s == INVALID_SOCKET && !stop_; i++) {
                s = ConnectTo(host, kCameraPort);
                if (s == INVALID_SOCKET) Sleep(1000);
            }
            if (s == INVALID_SOCKET) {
                Log("couldn't connect to the camera helper");
                running_on.clear();
                continue;
            }
            ReceiveFrames(s, cfg.passthrough_factor, cfg.passthrough_top_factor);
            if (!stop_ && camera_.Wanted()) Log("lost the camera feed, reconnecting");
            closesocket(s);
            idle_since = Clock::now();
        }

        WSACleanup();  // the helper itself is stopped by Cleanup
        camera_done_ = true;
    }

    static constexpr int kOffDelayMs = 1500;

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
    bool raw_worn_ = true;   // what the sensor said last
    bool worn_ = true;       // after the short wait for taking it off
    bool wear_seen_ = false;
    Clock::time_point raw_changed_at_{};
    std::string wear_serial_;
    std::atomic<bool> wear_cancel_{false};

    // main thread only
    Clock::time_point next_tick_{};
    float last_gain_ = 1.0f;
    int last_level_ = 100;
    bool props_written_ = false;
    VRInputComponentHandle_t prox_input_ = k_ulInvalidInputComponentHandle;
    bool prox_tried_ = false, prox_reported_ = false;
    bool find_pending_ = false, enter_handled_ = false, guide_handled_ = false;
    Clock::time_point find_reset_after_{}, enter_reset_after_{}, guide_reset_after_{};
    AddressDialog dialog_;

    // worker thread only, and Cleanup once it has stopped
    std::string located_for_;
    std::string serial_;       // the headset that worked last
    std::string watcher_for_;  // the headset the watcher script runs on
    std::string fan_for_;      // the headset the fan boost runs on
    int sent_percent_ = -1;  // last level the headset accepted
    std::thread worker_;
    std::thread wear_thread_;

    // camera passthrough
    QuestCamera camera_;
    bool camera_failed_ = false;           // main thread
    bool camera_configured_ = false, cal_from_headset_ = false;
    std::atomic<bool> passthrough_on_{false};
    std::thread camera_thread_, placeholder_thread_;
    std::atomic<int64_t> last_real_frame_{0};  // qpc ticks
    Clock::time_point adb_ready_at_{};  // worker thread
    struct {
        Clock::duration devices{}, connect{}, check{}, send{};
    } took_;  // worker thread
    std::atomic<bool> worker_done_{false}, wear_done_{false}, camera_done_{false}, placeholder_done_{false};
    std::string camera_on_;  // where the camera helper is running, under m_
};

Provider g_provider;

}  // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* name, int* ret) {
    if (strcmp(name, IServerTrackedDeviceProvider_Version) == 0) return &g_provider;
    if (ret) *ret = VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
