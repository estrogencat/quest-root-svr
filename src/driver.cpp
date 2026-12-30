// steamvr driver that controls a rooted quest's real backlight brightness.
// turns on steamvr's own display brightness slider for the headset, and sends the level over adb.
#include "address_dialog.h"
#include "adb.h"
#include "headset_finder.h"
#include "guardian.h"
#include "hand_model.h"
#include "quest_camera.h"
#include "util.h"
#include "vd_hook.h"
#include "vr_paths.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include "pacing.h"
#include "view_pacing.h"
#include "unpacker.h"

#include <openvr_driver.h>
#include <shellapi.h>
#include <objbase.h>
#include <timeapi.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <utility>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <functional>
#include <future>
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
constexpr char fan_mode[] = "fan_mode";  // a FanMode
constexpr char fan_speed[] = "fan_speed";  // percent, 40-100
constexpr char guardian_sync[] = "guardian_play_area";
constexpr char hand_controller[] = "one_hand_one_controller";
constexpr char hand_models[] = "hand_models";
constexpr char night_display[] = "night_display";
constexpr char night_warmth[] = "night_display_kelvin";
constexpr char mic_noise[] = "mic_noise_reduction";  // a MicNoise
constexpr char passthrough[] = "camera_passthrough";
constexpr char passthrough_factor[] = "passthrough_factor";      // hidden: 1 = full size, 2 = half
constexpr char passthrough_top_factor[] = "passthrough_top_factor";  // hidden: same, for the upper cameras
constexpr char passthrough_nr[] = "passthrough_noise_reduction";  // 0 (off) to 100
constexpr char passthrough_size[] = "passthrough_size";          // hidden: percent
constexpr char passthrough_distance_cm[] = "passthrough_distance_cm";  // hidden: how far away things are assumed to be
constexpr char passthrough_rgbx[] = "passthrough_rgbx";  // hidden: older frame format, in case yuyv misbehaves
constexpr char calibration[] = "camera_calibration";             // hidden, remembered between launches
}  // namespace key

enum class Status { Starting, Searching, Active, Off, NoAdb, NeedsPermission, CantReach, NotSetUp, NoWifi, WirelessFailed, NotFound, NoRoot, NotSupported };

// values match the buttons in settingsschema.vrsettings
enum FanMode { kFanOff = 0, kFanWhenHot = 1, kFanAlways = 2 };
// night display's range. any lower and the headset's own math turns back around, even to blue
constexpr int kWarmest = 2200, kCoolest = 10000;

enum MicNoise { kMicNormal = 0, kMicGentle = 1, kMicOff = 2 };

enum class HeatLevel { Unknown, Normal, SlowingDown, VeryHot };

const char* HeatText(HeatLevel h) {
    switch (h) {
    case HeatLevel::Normal: return "at a normal temperature";
    case HeatLevel::SlowingDown: return "slowing down to cool off";
    case HeatLevel::VeryHot: return "very hot";
    default: return "unknown";
    }
}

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

// the same, short enough for the settings page
const char* StatusLabel(Status s) {
    switch (s) {
    case Status::Starting: return "Starting up";
    case Status::Searching: return "Searching";
    case Status::Active:
    case Status::Off: return "Connected";
    case Status::NoAdb: return "ADB not installed";
    case Status::NeedsPermission: return "Allow USB debugging";
    case Status::CantReach: return "Can't reach headset";
    case Status::NotSetUp: return "Not set up yet";
    case Status::NoWifi: return "Headset not on Wi-Fi";
    case Status::WirelessFailed: return "Wireless setup failed";
    case Status::NotFound: return "Headset not found";
    case Status::NoRoot: return "Root access needed";
    case Status::NotSupported: return "Headset not supported";
    }
    return "";
}

// where steamvr keeps the values its own pages listen to. 0 looks right but gets refused
constexpr PropertyContainerHandle_t kPagePaths = 6ull << 32;

// text for a label on the settings page, which shows whatever is at that path
bool ShowText(const char* path, const std::string& text) {
    IVRPaths* paths = VRPaths();
    if (!paths) return false;
    PathWrite_t w{};
    if (paths->StringToHandle(&w.ulPath, path) != TrackedProp_Success) return false;
    w.writeType = PropertyWrite_Set;
    w.unTag = k_unStringPropertyTag;
    w.pvBuffer = const_cast<char*>(text.c_str());
    w.unBufferSize = (uint32_t)text.size() + 1;
    ETrackedPropertyError err = paths->WritePathBatch(kPagePaths, &w, 1);
    if (err == TrackedProp_Success) err = w.eError;
    static bool told = false;
    if (err != TrackedProp_Success && !told) {
        told = true;
        Log("couldn't show text on the settings page (error %d)", (int)err);
    }
    return err == TrackedProp_Success;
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

std::future<void> OpenUrl(const wchar_t* url) {
    std::wstring u = url;
    return std::async(std::launch::async, [u] {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(hr)) CoUninitialize();
    });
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
    int fan_speed = 100;
    bool fan_when_hot = false;
    bool guardian_sync = true;
    bool night_display = false;
    int night_kelvin = 2856;
    int mic_noise = kMicNormal;
    bool hand_controller = false;
    bool hand_models = false;
    bool passthrough = false;
    int passthrough_factor = 1;
    int passthrough_top_factor = 2;
    int passthrough_size = 100;
    int passthrough_nr = 60;

    bool operator==(const Config& o) const {
        return ip == o.ip && port == o.port && auto_find == o.auto_find && reapply_seconds == o.reapply_seconds &&
               adb_path == o.adb_path && enable == o.enable && restore_on_exit == o.restore_on_exit &&
               smooth == o.smooth && off_when_removed == o.off_when_removed && tell_steamvr == o.tell_steamvr &&
               fan_boost == o.fan_boost && fan_speed == o.fan_speed && fan_when_hot == o.fan_when_hot &&
               guardian_sync == o.guardian_sync && night_display == o.night_display && night_kelvin == o.night_kelvin &&
               mic_noise == o.mic_noise &&
               hand_controller == o.hand_controller && hand_models == o.hand_models &&
               passthrough == o.passthrough &&
               passthrough_factor == o.passthrough_factor && passthrough_top_factor == o.passthrough_top_factor &&
               passthrough_size == o.passthrough_size &&
               passthrough_nr == o.passthrough_nr;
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
        // and these for what the page now shows as text
        for (const char* k : {"status", "headset_heat", "headset_temperature"}) VRSettings()->RemoveKeyInSection(kSection, k);
        // the fan had two toggles
        if (GetInt(key::fan_mode, -1) < 0) {
            VRSettings()->SetInt32(kSection, key::fan_mode, GetBool("fan_boost", false) ? kFanAlways : GetBool("fan_when_hot", false) ? kFanWhenHot : kFanOff);
            for (const char* k : {"fan_boost", "fan_when_hot"}) VRSettings()->RemoveKeyInSection(kSection, k);
        }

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
        if (cfg_.hand_models) {
            // vd's hands start just after the headset, and need our model by then. models from an
            // older version get made again from the saved hand shape first (it's quick)
            std::wstring models = ResourcesDir() + L"\\rendermodels";
            std::string why;
            if (!handmodel::Exist(models) && handmodel::Build(ResourcesDir() + L"\\handmesh", models, &why))
                Log("updated the hand models");
            UpdateHandModels(true);
            if (GetInt("loadPriority", 0) < 100) VRSettings()->SetInt32(kSection, "loadPriority", 100);
            vdhook::WatchDeviceAdded();
            static handmodel::Rig rigs[2];
            if (handmodel::LoadRigs(ResourcesDir() + L"\\handmesh", rigs)) vdhook::WatchHandInput(rigs);
        }

        stop_ = false;
        worker_ = std::thread(&Provider::WorkerLoop, this);
        wear_thread_ = std::thread(&Provider::WearLoop, this);
        extras_thread_ = std::thread(&Provider::ExtrasLoop, this);
        camera_thread_ = std::thread(&Provider::CameraLoop, this);
        placeholder_thread_ = std::thread(&Provider::PlaceholderLoop, this);
        view_thread_ = std::thread(&Provider::ViewLoop, this);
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

        // finish brightness and fan work before reading its state or restoring the headset
        if (worker_.joinable()) worker_.join();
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
                    bool reset = cfg_.restore_on_exit || !cfg_.enable;
                    int to = reset ? 100 : std::max(want_percent_, 1);
                    if (reset && !watcher_for_.empty()) adb.StopWatcher(watcher_for_);
                    if (sent_percent_ != to && adb.SetBrightness(serial_, to)) Log("set the headset back to %d%%", to);
                }
                if (camera_thread_.joinable()) camera_thread_.join();
                if (!camera_on_.empty()) adb.StopCamera(camera_on_);
            }
        }

        // steamvr can unload this dll as soon as cleanup returns
        for (std::thread* t : {&wear_thread_, &extras_thread_, &camera_thread_, &placeholder_thread_, &view_thread_})
            if (t->joinable()) t->join();
        if (guide_.valid()) guide_.wait();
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
        ApplyChaperone();
        ApplyHandModels(now);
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
        const int fan = GetInt(key::fan_mode, kFanOff);
        c.fan_boost = fan == kFanAlways;
        c.fan_when_hot = fan == kFanWhenHot;
        c.fan_speed = std::clamp(GetInt(key::fan_speed, 100), 40, 100);
        c.guardian_sync = GetBool(key::guardian_sync, true);
        c.night_display = GetBool(key::night_display, false);
        c.mic_noise = std::clamp(GetInt(key::mic_noise, kMicNormal), (int)kMicNormal, (int)kMicOff);
        c.night_kelvin = std::clamp(GetInt(key::night_warmth, 2856), kWarmest, kCoolest);
        c.hand_controller = GetBool(key::hand_controller, false);
        c.hand_models = GetBool(key::hand_models, false);
        c.passthrough = GetBool(key::passthrough, false);
        c.passthrough_factor = std::clamp(GetInt(key::passthrough_factor, 1), 1, 4);
        c.passthrough_top_factor = std::clamp(GetInt(key::passthrough_top_factor, 2), 1, 4);
        c.passthrough_size = std::clamp(GetInt(key::passthrough_size, 100), 50, 200);
        c.passthrough_nr = std::clamp(GetInt(key::passthrough_nr, 60), 0, 100);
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
                if (c.enable != cfg_.enable || c.off_when_removed != cfg_.off_when_removed || c.fan_boost != cfg_.fan_boost ||
                    c.fan_speed != cfg_.fan_speed || c.fan_when_hot != cfg_.fan_when_hot)
                    want_apply_ = true;
                if (c.hand_models != cfg_.hand_models) {
                    UpdateHandModels(c.hand_models);
                    next_hand_check_ = now;
                    if (c.hand_models) vdhook::WatchDeviceAdded();
                }
                if (c.night_display != cfg_.night_display || c.night_kelvin != cfg_.night_kelvin ||
                    c.mic_noise != cfg_.mic_noise || c.hand_controller != cfg_.hand_controller || c.hand_models != cfg_.hand_models)
                    extras_wake_ = true;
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
                if (!guide_.valid() || guide_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                    guide_ = OpenUrl(kGuideUrl);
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
        bool pull;
        {
            std::lock_guard<std::mutex> lk(m_);
            pull = night_pull_;
            night_pull_ = false;
        }
        if (pull) {
            VRSettings()->SetBool(kSection, key::night_display, night_on_);
            VRSettings()->SetInt32(kSection, key::night_warmth, night_kelvin_);
            // keep cfg_ in step so this doesn't look like a change made in steamvr
            std::lock_guard<std::mutex> lk(m_);
            cfg_.night_display = night_on_;
            cfg_.night_kelvin = night_kelvin_;
        }

        std::string status, heat;
        {
            std::lock_guard<std::mutex> lk(m_);
            status = StatusLabel(status_);
            if ((status_ == Status::Active || status_ == Status::Off) && heat_cpu_ > 0)
                heat = std::to_string(heat_cpu_) + " \xC2\xB0" "C" + (heat_level_ == HeatLevel::SlowingDown ? ", slowing down" : heat_level_ == HeatLevel::VeryHot ? ", very hot" : "");
        }
        if (status != shown_status_ && ShowText("/driver_quest_brightness/status_text", status)) shown_status_ = status;
        if (heat != shown_heat_ && ShowText("/driver_quest_brightness/heat_text", heat)) shown_heat_ = heat;
        // the page's reset button clears this one
        if (GetInt(key::fan_mode, -1) < 0) VRSettings()->SetInt32(kSection, key::fan_mode, kFanOff);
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
        std::lock_guard<std::mutex> lk(m_);
        if (cfg.off_when_removed && !worn_) return 0;
        return cfg.enable ? want_percent_ : 100;
    }

    bool Send(Adb& adb, const std::string& serial, int pct, const Config& cfg) {
        // the watcher can wake a blank screen even if steamvr crashes
        bool need_watcher = cfg.enable || pct == 0;
        int restore_to;
        {
            std::lock_guard<std::mutex> lk(m_);
            restore_to = cfg.enable ? want_percent_ : 100;
        }
        if (!cfg.enable && pct == 100 && sent_percent_ == 100 && serial == serial_) {
            if (!adb.CheckScripts(serial)) return false;
        } else if (cfg.smooth && serial == serial_) {
            if (!adb.FadeBrightness(serial, sent_percent_, pct, restore_to)) return false;
        } else if (!adb.SetBrightness(serial, pct, restore_to)) return false;
        if (pct != sent_percent_) Log("set brightness to %d%%", pct);
        sent_percent_ = pct;

        // the headset restarted (or something stopped them), so start them again
        if (watcher_for_ == serial && !adb.WatcherAlive()) {
            Log("the refresh rate watcher stopped on the headset, starting it again");
            watcher_for_.clear();
        }
        if (fan_for_ == serial && !adb.FanAlive()) fan_for_.clear();

        if (need_watcher && watcher_for_ != serial) {
            if (adb.StartWatcher(serial)) {
                watcher_for_ = serial;
                Log("started the refresh rate watcher on the headset");
            }
        } else if (!need_watcher && !watcher_for_.empty()) {
            adb.StopWatcher(watcher_for_);
            watcher_for_.clear();
        }

        bool want_fan = cfg.fan_boost || (cfg.fan_when_hot && hot_fan_);
        if (want_fan && fan_for_ != serial) {
            if (adb.StartFanBoost(serial, cfg.fan_speed)) {
                fan_for_ = serial;
                Log("started the fan boost");
            }
        } else if (want_fan) {
            adb.KeepFanBoost(serial, cfg.fan_speed);
        } else if (!fan_for_.empty()) {
            adb.StopFanBoost(fan_for_);
            fan_for_.clear();
            Log("stopped the fan boost");
        }
        return true;
    }

    // how warm the headset is, for the settings page, and to boost the fan while it's slowing down
    void UpdateHeat(Adb& adb, const std::string& serial, const Config& cfg) {
        Heat h = adb.ReadHeat(serial);
        if (!h.ok) return;
        HeatLevel seen = h.android_status >= 3 ? HeatLevel::VeryHot
                         : h.capped || h.android_status >= 1 ? HeatLevel::SlowingDown
                                                              : HeatLevel::Normal;
        // speed caps come and go briefly for other reasons, so only believe a change once it sticks
        if (seen != heat_seen_) {
            heat_seen_ = seen;
            heat_seen_count_ = 0;
        }
        auto now = Clock::now();
        {
            std::lock_guard<std::mutex> lk(m_);
            heat_cpu_ = (int)std::lround(h.cpu);
            if (++heat_seen_count_ >= 3 || (heat_level_ == HeatLevel::Unknown && seen == HeatLevel::Normal)) {
                if (seen != heat_level_)
                    Log("headset is %s (cpu %.0f C, gpu %.0f C, battery %.0f C%s%s)", HeatText(seen), h.cpu, h.gpu, h.battery,
                        h.capped_what.empty() ? "" : "; held back: ", h.capped_what.c_str());
                heat_level_ = seen;
            }
        }
        HeatLevel level;
        {
            std::lock_guard<std::mutex> lk(m_);
            level = heat_level_;
        }
        // boost while it's slowing down, until it's been back to normal for a couple of minutes
        if (level != HeatLevel::Normal) cool_since_ = now;
        bool hot = level != HeatLevel::Normal || (hot_fan_ && now - cool_since_ < std::chrono::minutes(2));
        if (hot != hot_fan_) {
            hot_fan_ = hot;
            if (cfg.fan_when_hot && !cfg.fan_boost) {
                Log(hot ? "boosting the fan while the headset cools off" : "headset has cooled off, fan back to normal");
                std::lock_guard<std::mutex> lk(m_);
                want_apply_ = true;
                cv_.notify_all();
            }
        }
    }

    // the slower checks (heat, guardian, night display) on their own thread, so they never hold up
    // brightness or fan changes
    void ExtrasLoop() {
        Adb adb(&stop_);
        auto next = Clock::now();
        while (!stop_) {
            Config cfg;
            std::string serial;
            bool woke;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait_for(lk, std::chrono::milliseconds(500), [this] { return stop_ || extras_wake_; });
                if (stop_) break;
                woke = extras_wake_;
                extras_wake_ = false;
                cfg = cfg_;
                serial = wear_serial_;
            }
            if (serial.empty() || (!adb.Found() && !adb.Locate(cfg.adb_path))) continue;
            if (woke) {  // a change made in steamvr goes out right away
                SyncNightDisplay(adb, serial, cfg);
                SyncMic(adb, serial, cfg);
            }
            SyncHands(adb, serial, cfg);
            if (Clock::now() < next) continue;
            next = Clock::now() + std::chrono::seconds(cfg.reapply_seconds);
            UpdateHeat(adb, serial, cfg);
            if (cfg.guardian_sync) SyncGuardian(adb, serial);
            SyncNightDisplay(adb, serial, cfg);
            SyncMic(adb, serial, cfg);
        }
    }

    void SyncMic(Adb& adb, const std::string& serial, const Config& cfg) {
        if (cfg.mic_noise == kMicNormal && !mic_changed_) return;
        if (adb.SetMicNoise(serial, cfg.mic_noise))
            Log("microphone noise reduction is %s", cfg.mic_noise == kMicOff ? "off" : cfg.mic_noise == kMicGentle ? "gentle" : "back to normal");
        mic_changed_ = cfg.mic_noise != kMicNormal;
    }

    // virtual desktop's hand + controller mode, and the hand models for its hand devices. both
    // restart vd on the headset, so they only run when the setting changes (or once at start)
    void SyncHands(Adb& adb, const std::string& serial, const Config& cfg) {
        if (cfg.hand_controller != vd_multimodal_set_) {
            vd_multimodal_set_ = cfg.hand_controller;
            if (!GetModuleHandleW(L"driver_VirtualDesktop.dll")) {
                if (cfg.hand_controller) Log("one hand, one controller only works with virtual desktop");
            } else if (adb.SetVdMultiModal(serial, cfg.hand_controller)) {
                Log(cfg.hand_controller ? "turned on virtual desktop's one hand, one controller mode"
                                        : "turned off virtual desktop's one hand, one controller mode");
            } else {
                Log("couldn't change virtual desktop's hand mode (this needs root)");
            }
        }

        if (!cfg.hand_models) {
            hand_models_tried_ = false;
            return;
        }
        std::wstring dir = ResourcesDir() + L"\\rendermodels";
        if (hand_models_tried_ || handmodel::Exist(dir)) return;
        hand_models_tried_ = true;
        if (!GetModuleHandleW(L"driver_VirtualDesktop.dll")) {
            Log("hand models only work with virtual desktop");
            return;
        }
        // the hand shape is kept next to the add-on, so newer models can be made without vd
        std::wstring mesh_dir = ResourcesDir() + L"\\handmesh";
        CreateDirectoryW(mesh_dir.c_str(), nullptr);
        std::string why;
        if (handmodel::Build(mesh_dir, dir, &why)) {
            std::lock_guard<std::mutex> lk(m_);
            UpdateHandModels(cfg_.hand_models);
            Log("updated the hand models. restart steamvr for their fingers to move");
            return;
        }
        Log("restarting virtual desktop on the headset to get meta's hand shape");
        if (!adb.GrabHandMesh(serial, HelperPath(), ResourcesDir() + L"\\libqhands.so", mesh_dir, &why) ||
            !handmodel::Build(mesh_dir, dir, &why)) {
            Log("couldn't make the hand models: %s", why.c_str());
            return;
        }
        std::lock_guard<std::mutex> lk(m_);
        UpdateHandModels(cfg_.hand_models);
        Log("made hand models from your headset's hand shape. restart steamvr for their fingers to move");
    }

    // the quest's night display, kept in step both ways: a change in steamvr's settings goes to
    // the headset, and one made on the headset (its quick settings) comes back to steamvr's
    void SyncNightDisplay(Adb& adb, const std::string& serial, const Config& cfg) {
        bool on;
        int kelvin;
        if (!adb.GetNightDisplay(serial, &on, &kelvin)) return;  // no root
        kelvin = std::clamp(kelvin, kWarmest, kCoolest);
        bool ours_changed = night_known_ && (cfg.night_display != night_on_ || cfg.night_kelvin != night_kelvin_);
        bool theirs_changed = !night_known_ || on != night_on_ || kelvin != night_kelvin_;
        if (ours_changed) {
            if (adb.SetNightDisplay(serial, cfg.night_display, cfg.night_kelvin)) {
                night_on_ = cfg.night_display;
                night_kelvin_ = cfg.night_kelvin;
                Log(cfg.night_display ? "turned night display on (%d K)" : "turned night display off", cfg.night_kelvin);
            }
        } else if (theirs_changed) {
            night_on_ = on;
            night_kelvin_ = kelvin;
            night_known_ = true;
            if (on != cfg.night_display || kelvin != cfg.night_kelvin) {
                std::lock_guard<std::mutex> lk(m_);
                night_pull_ = true;
            }
        }
    }

    // the quest's guardian as steamvr's play area. needs the head held still for a moment, to
    // match up the headset's own space with the one virtual desktop gives steamvr
    void SyncGuardian(Adb& adb, const std::string& serial) {
        auto now = Clock::now();
        if (now < next_guardian_) return;
        next_guardian_ = now + std::chrono::seconds(have_link_ ? 60 : 10);

        auto head = [](double m[3][4]) {
            TrackedDevicePose_t p{};
            VRServerDriverHost()->GetRawTrackedDevicePoses(0, &p, 1);
            if (!p.bPoseIsValid) return false;
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 4; c++) m[r][c] = p.mDeviceToAbsoluteTracking.m[r][c];
            return true;
        };
        double before[3][4], after[3][4];
        if (!head(before)) return;
        std::string dump = adb.GuardianDump(serial);
        if (!head(after)) return;
        // still enough? (the headset's own pose is from somewhere during that call)
        double moved = std::hypot(std::hypot(after[0][3] - before[0][3], after[1][3] - before[1][3]), after[2][3] - before[2][3]);
        double turned = 0;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) turned = std::max(turned, std::fabs(after[r][c] - before[r][c]));
        if (moved > 0.015 || turned > 0.03) {
            next_guardian_ = now + std::chrono::seconds(3);  // try again soon
            return;
        }
        guardian::State st = guardian::ParseDump(dump);
        guardian::Link sample;
        if (!st.ok || !guardian::LinkFromHead(st.head, after, &sample)) return;

        // a recenter or a new guardian moves things; small differences are just noise
        bool moved_space = false;
        if (!have_link_) {
            link_ = sample;
            have_link_ = moved_space = true;
        } else {
            double dyaw = std::fabs(std::remainder(sample.yaw - link_.yaw, 2 * 3.14159265358979));
            double dt = std::hypot(std::hypot(sample.t.x - link_.t.x, sample.t.y - link_.t.y), sample.t.z - link_.t.z);
            if (dyaw > 0.05 || dt > 0.10) {
                link_ = sample;
                moved_space = true;
            } else {
                link_ = guardian::Blend(link_, sample, 0.2);
            }
        }

        // the outline needs root; without it the play area rectangle stands in
        bool new_outline = false;
        if (st.uuid != outline_uuid_ || st.timestamp != outline_stamp_) {
            outline_ = guardian::ParseOutline(
                adb.ReadRootFile(serial, "/data/user/0/com.oculus.guardian/files/guardian/guardian_info.json"), st.uuid);
            outline_uuid_ = st.uuid;
            outline_stamp_ = st.timestamp;
            new_outline = true;
        }
        bool have_json;
        {
            std::lock_guard<std::mutex> lk(m_);
            have_json = !chaperone_json_.empty();
        }
        if (!moved_space && !new_outline && have_json) return;

        ETrackedPropertyError e;
        PropertyContainerHandle_t h = VRProperties()->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        uint64_t universe = VRProperties()->GetUint64Property(h, Prop_CurrentUniverseId_Uint64, &e);
        std::string json = guardian::ChaperoneJson(st, outline_, link_, universe);
        if (json.empty()) return;
        std::lock_guard<std::mutex> lk(m_);
        chaperone_json_ = json;
        chaperone_new_ = true;
        chaperone_outline_ = !outline_.empty();
    }

    // hands the play area to steamvr (main thread)
    void ApplyChaperone() {
        std::string json;
        bool outline, off;
        {
            std::lock_guard<std::mutex> lk(m_);
            off = !cfg_.guardian_sync;
            if (off) {
                // turned off: give the play area back to whoever set it before
                if (!chaperone_applied_) return;
                chaperone_json_.clear();
                chaperone_new_ = false;
            } else if (!chaperone_new_) {
                return;
            }
            chaperone_new_ = false;
            json = chaperone_json_;
            outline = chaperone_outline_;
        }
        PropertyContainerHandle_t h = VRProperties()->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        if (h == k_ulInvalidPropertyContainer) return;
        ETrackedPropertyError e;
        uint64_t universe = VRProperties()->GetUint64Property(h, Prop_CurrentUniverseId_Uint64, &e);
        VRProperties()->SetStringProperty(h, Prop_DriverProvidedChaperoneJson_String, json.c_str());
        VREvent_Data_t data{};
        data.chaperone.m_nCurrentUniverse = universe;
        VRServerDriverHost()->VendorSpecificEvent(k_unTrackedDeviceIndex_Hmd, VREvent_ChaperoneUniverseHasChanged, data, 0);
        chaperone_applied_ = !off;
        if (off) {
            Log("stopped using your guardian as steamvr's play area");
            return;
        }
        Log(outline ? "set steamvr's play area to your guardian" : "set steamvr's play area to your guardian's rectangle (the full outline needs root)");
    }

    // tells the hook which models vd's hands get as they start
    void UpdateHandModels(bool on) {
        if (on && handmodel::Exist(ResourcesDir() + L"\\rendermodels"))
            vdhook::SetHandModels(std::string("{quest_brightness}") + handmodel::kLeft,
                                  std::string("{quest_brightness}") + handmodel::kRight);
        else
            vdhook::SetHandModels("", "");
    }

    // vd's hand devices show a controller model, so give them meta's hand instead (main thread).
    // vd sets its model once as it adds them, so checking every couple of seconds is plenty
    void ApplyHandModels(Clock::time_point now) {
        if (now < next_hand_check_) return;
        next_hand_check_ = now + std::chrono::seconds(2);
        vdhook::RefreshHandModels();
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

        // the quick path: the headset we used last time
        if (!serial_.empty() && Send(adb, serial_, Target(cfg), cfg)) {
            SetStatus(cfg.enable ? Status::Active : Status::Off);
            return;
        }
        if (stop_) return;  // keep the script addresses for cleanup if adb was cancelled
        // lost it: its scripts may be gone by the time it's back
        watcher_for_.clear();
        fan_for_.clear();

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
    }

    // ---- camera passthrough ----

    static constexpr int kCameraPort = 27800;
    static constexpr int kCameraMask = 15;  // all four

    // quest_brightness\resources, next to the driver
    static std::wstring ResourcesDir() {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&ResourcesDir, &self);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(self, path, MAX_PATH);
        std::wstring p = path;
        for (int i = 0; i < 3; i++) p = p.substr(0, p.find_last_of(L'\\'));  // up from bin\win64\x.dll
        return p + L"\\resources";
    }

    // the camera helper ships next to the driver: quest_brightness\resources\qcam
    static std::wstring HelperPath() { return ResourcesDir() + L"\\qcam"; }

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

    bool RecvAll(SOCKET s, char* buf, int n) {
        while (n > 0) {
            if (stop_) return false;
            int got = recv(s, buf, n, 0);
            if (got <= 0) return false;
            buf += got;
            n -= got;
        }
        return true;
    }

    // what the camera helper asks for before it sends any pictures, so only this pc can watch
    static std::string NewViewKey() {
        std::random_device rd;  // windows' secure random numbers
        char key[33];
        for (int i = 0; i < 4; i++) snprintf(key + i * 8, 9, "%08x", rd());
        return key;
    }

    bool ConnectCamera(SOCKET s, const addrinfo& addr) {
        u_long mode = 1;
        if (ioctlsocket(s, FIONBIO, &mode)) return false;
        if (connect(s, addr.ai_addr, (int)addr.ai_addrlen) != 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) return false;
            auto deadline = Clock::now() + std::chrono::seconds(3);
            for (;;) {
                if (stop_ || Clock::now() >= deadline) return false;
                WSAPOLLFD poll{s, POLLWRNORM, 0};
                int ready = WSAPoll(&poll, 1, 100);
                if (ready < 0 || (poll.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                if (poll.revents & POLLWRNORM) break;
            }
        }
        mode = 0;
        return ioctlsocket(s, FIONBIO, &mode) == 0;
    }

    SOCKET ConnectTo(const std::string& host, int port) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return INVALID_SOCKET;
        SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (s != INVALID_SOCKET && !ConnectCamera(s, *res)) {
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

    // the headset's position at a moment in the last second, by this pc's clock (steamvr keeps a
    // short history)
    static bool HeadAt(double when, double head[3][4]) {
        LARGE_INTEGER now, fq;
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&now);
        TrackedDevicePose_t pose{};
        VRServerDriverHost()->GetRawTrackedDevicePoses((float)(when - (double)now.QuadPart / (double)fq.QuadPart), &pose, 1);
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) head[r][c] = pose.mDeviceToAbsoluteTracking.m[r][c];
        return pose.bPoseIsValid;
    }

    static TrackedDevicePose_t HeadAgo(double seconds) {
        TrackedDevicePose_t pose{};
        VRServerDriverHost()->GetRawTrackedDevicePoses((float)-seconds, &pose, 1);
        return pose;
    }

    // the usual time between the positions virtual desktop sends, which doubles when a game runs at
    // half rate. steamvr fills in the moments between them, but each real one has its own speed
    static double HeadGap() {
        std::vector<int> gaps;
        TrackedDevicePose_t last = HeadAgo(0.040);
        int since = -1;
        for (int i = 1; i <= 60; i++) {
            TrackedDevicePose_t p = HeadAgo(0.040 + i * 0.004);
            if (since >= 0) since++;
            if (memcmp(&p.vAngularVelocity, &last.vAngularVelocity, sizeof p.vAngularVelocity) != 0) {
                if (since > 0) gaps.push_back(since);
                since = 0;
            }
            last = p;
        }
        if (gaps.size() < 4) return 0;
        // the middle half's average, so a short freeze doesn't count
        std::sort(gaps.begin(), gaps.end());
        double sum = 0;
        const size_t from = gaps.size() / 4, to = gaps.size() - from;
        for (size_t i = from; i < to; i++) sum += gaps[i];
        return sum / (to - from) * 0.004;
    }

    // the cameras give 25 pictures a second, each a bit old by the time it gets here. this redraws
    // the newest for where the head is now: as soon as it's there, and again halfway to the next one
    void ViewLoop() {
        LARGE_INTEGER fq, now;
        QueryPerformanceFrequency(&fq);
        const int64_t freq = fq.QuadPart;
        timeBeginPeriod(1);
        int64_t next = 0;
        [[maybe_unused]] bool moving = false;
#ifdef QB_DEFER_REDRAW
        bool extra = false;
#endif
        while (!stop_) {
            QueryPerformanceCounter(&now);
            if (!passthrough_on_ || !camera_.Ready() || !camera_.Wanted() || now.QuadPart - last_real_frame_ > freq / 2) {
                Sleep(20);
                continue;
            }
            bool fresh;
            {
                std::unique_lock<std::mutex> lk(view_m_);
                if (now.QuadPart < next)
                    view_cv_.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(1, (next - now.QuadPart) * 1000 / freq)),
                                      [&] { return new_picture_; });
#ifdef QB_DEFER_REDRAW
                QueryPerformanceCounter(&now);
                if (extra && !new_picture_ && now.QuadPart >= next && publishing_view_) {
                    QB_START(defer);
                    view_cv_.wait_for(lk, std::chrono::milliseconds(view_pacing::kGraceMs),
                                      [&] { return new_picture_; });
                    QB_TRACE("defer", defer, new_picture_);
                }
#endif
#ifdef QB_VIEW_BUFFER
                if (new_picture_) {
                    QueryPerformanceCounter(&now);
                    auto remaining = view_due_ - now.QuadPart;
                    if (remaining > 0) {
                        QB_START(hold);
                        if (moving) remaining = std::min(remaining, std::max<int64_t>(next - now.QuadPart, 0));
                        auto due = view_due_;
                        view_cv_.wait_for(lk, std::chrono::duration<double>(double(remaining) / freq),
                                          [&] { return view_due_ != due; });
                        QB_TRACE("hold", hold, double(remaining) / freq);
                    }
                }
#endif
                fresh = std::exchange(new_picture_, false);
            }
            QueryPerformanceCounter(&now);
            if (!fresh && now.QuadPart < next) continue;
#ifdef QB_DEFER_REDRAW
            extra = !fresh;
#endif
            const TrackedDevicePose_t newest = HeadAgo(0);
            const float* v = newest.vVelocity.v;
            moving = v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > 0.1f * 0.1f;
            // about every refresh while leaning or walking, as steamvr only makes up for turning.
            // otherwise twice a picture, with some slack for one that's a bit late
            next = now.QuadPart + freq * (moving ? 12 : fresh ? 20 : 27) / 1000;
            double zoom;
            {
                std::lock_guard<std::mutex> lk(m_);
                zoom = cfg_.passthrough_size / 100.0;
            }
            // long enough ago that the next real position is in. anything newer is a guess that steamvr
            // corrects a moment later, which shakes the room
            const double gap = camera_.head_gap, settled = std::clamp((gap > 0 ? gap : 0.0125) + 0.008, 0.016, 0.036);
            int64_t at = now.QuadPart - (int64_t)(freq * settled);
            double head[3][4];
            QB_TRACE("wake", fresh, double(at) / freq);
            if (HeadAt((double)at / (double)freq, head)) {
                // drawn from where the head's about to be, or the room trails behind when leaning
                for (int i = 0; i < 3; i++) head[i][3] += v[i] * (settled + 0.020);
                camera_.PushView(head, zoom, at);
            } else {
                QB_TRACE("no_pose");
            }
        }
        timeEndPeriod(1);
    }

    static bool ParseAll(const std::string& json, CameraCal cal[QuestCamera::kCams]) {
        for (int c = 0; c < QuestCamera::kCams; c++)
            if (!ParseCalibration(json, c, &cal[c])) return false;
        return true;
    }

    // one picture, in strips that get unpacked while the next ones are still on their way
    bool ReceivePacked(SOCKET s, uint8_t* img, int w, int h, Unpacker::Strip (&strips)[SQ_STRIPS], Unpacker& unpacker) {
        for (int i = 0; i < SQ_STRIPS; i++) {
            Unpacker::Strip& strip = strips[i];
            strip.out = img + (size_t)sq_strip_top(h, i) * w;
            strip.w = w;
            strip.h = sq_strip_rows(h, i);
            const uint32_t raw = (uint32_t)(w * strip.h);
            uint32_t size;
            if (!RecvAll(s, (char*)&size, 4)) return false;
            if (size & 0x80000000u) {  // sent as is
                if ((size & 0x7fffffffu) != raw || !RecvAll(s, (char*)strip.out, (int)raw)) return false;
                continue;
            }
            if (size >= raw) return false;
            strip.packed.resize(size);
            if (!RecvAll(s, (char*)strip.packed.data(), (int)size)) return false;
            unpacker.Add(&strip);
        }
        return true;
    }

    // reads frames from the helper and hands them to steamvr, until it's no longer wanted
    void ReceiveFrames(SOCKET s, int factor, int top_factor) {
        int factors[4];
        for (int c = 0; c < 4; c++) factors[c] = (c == 0 || c == 3) ? top_factor : factor;
        std::vector<uint8_t> cells[4];
        bool have[4] = {}, fresh[4] = {};
#ifdef QB_PACING
        int64_t stamps[4] = {};
#endif
        LARGE_INTEGER fq;
        QueryPerformanceFrequency(&fq);
        const int64_t freq = fq.QuadPart;
        int64_t offsets[150];
        int noff = 0, ioff = 0;
        uint32_t last32 = 0;
        int64_t wraps = 0, set_stamp = 0;
#ifdef QB_VIEW_BUFFER
        view_pacing::Buffer buffer;
#endif
        bool first = true;
        int frames = 0;
        static const char kMagic[] = "QC4FRAME";  // QC6FRAME has packed pictures
        Unpacker::Strip strips[4][SQ_STRIPS];
        Unpacker unpacker;  // after what it writes to, so it stops first

        // one picture per round of camera frames. the cameras take their pictures together, but
        // they can arrive a few ms apart; mixing a new frame from one with an old one from another
        // would make the view jump
        auto push = [&] {
            int size, nr;
            {
                std::lock_guard<std::mutex> lk(m_);
                size = cfg_.passthrough_size;
                nr = cfg_.passthrough_nr;
            }
            int64_t best = offsets[0];
            for (int i = 1; i < noff; i++) best = std::min(best, offsets[i]);
            const uint8_t* pics[4] = {cells[0].data(), cells[1].data(), cells[2].data(), cells[3].data()};
#ifdef QB_PACING
            int mask = 0;
            for (int c = 0; c < 4; c++) if (fresh[c]) mask |= 1 << c;
            auto stamp = [&](int c) { return double(stamps[c] + best) / double(freq); };
            QB_TRACE("set", mask, stamp(0), stamp(1), stamp(2), stamp(3));
#endif
#ifdef QB_DEFER_REDRAW
            publishing_view_ = true;
#endif
            camera_.head_gap = HeadGap();
            QB_TRACE("head_gap", camera_.head_gap);
            camera_.PushFrame(pics, factors, size / 100.0, set_stamp + best, &Provider::HeadAt, nr);
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            last_real_frame_ = now.QuadPart;
            {
                std::lock_guard<std::mutex> lk(view_m_);
#ifdef QB_DEFER_REDRAW
                publishing_view_ = false;
#endif
#ifdef QB_VIEW_BUFFER
                view_due_ = buffer.Due(now.QuadPart, set_stamp, freq);
#endif
                new_picture_ = true;
            }
            view_cv_.notify_one();
            for (bool& f : fresh) f = false;
            if (++frames == 1) Log("passthrough is running");
        };

        while (!stop_ && passthrough_on_ && camera_.Wanted()) {
            char hdr[13];
            if (!RecvAll(s, hdr, 8)) return;
            auto known = [&] { return memcmp(hdr, kMagic, 2) == 0 && (hdr[2] == '4' || hdr[2] == '6') && memcmp(hdr + 3, kMagic + 3, 5) == 0; };
            while (!known()) {  // resync
                memmove(hdr, hdr + 1, 7);
                if (!RecvAll(s, hdr + 7, 1)) return;
            }
            if (!RecvAll(s, hdr + 8, 5)) return;
            const bool is_packed = hdr[2] == '6';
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
            QB_TRACE("header", mask, double(stamp_ticks) / freq);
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
                if (is_packed) {
                    if (!ReceivePacked(s, cells[c].data(), QuestCamera::kRawW / factors[c], QuestCamera::kRawH / factors[c], strips[c], unpacker)) return;
                } else if (!RecvAll(s, (char*)cells[c].data(), n)) return;
#ifdef QB_PACING
                stamps[c] = stamp_ticks;
                QB_TRACE("received", c, double(stamp_ticks) / freq);
#endif
                have[c] = fresh[c] = true;
            }
            if (!unpacker.Wait()) return;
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
    }

    // runs the camera helper on the headset while steamvr wants the camera, and feeds frames to it
    void CameraLoop() {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        Adb adb(&stop_);
        std::string running_on, adb_path, view_key;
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
                // the headset keeps refining its calibration as it's used (parts shift a little over
                // the years), so that beats the factory's. sanity check it against that, though
                CameraCal factory[QuestCamera::kCams], cal[QuestCamera::kCams];
                bool ok = ParseAll(adb.ReadRootFile(serial, "/persist/calibration/camera_calibration.json"), factory);
                bool newer = ParseAll(adb.ReadRootFile(serial, "$(ls -t /persist/calibration/online/* | head -n 1)"), cal);
                for (int c = 0; c < QuestCamera::kCams && ok && newer; c++) {
                    double same = 0, moved = 0;
                    for (int r = 0; r < 3; r++) {
                        for (int k = 0; k < 3; k++) same += cal[c].rot[r][k] * factory[c].rot[r][k];
                        moved = std::max(moved, std::fabs(cal[c].pos[r] - factory[c].pos[r]));
                    }
                    newer = same > 1 + 2 * std::cos(0.06) && moved < 0.01 && std::fabs(cal[c].f / factory[c].f - 1) < 0.05;
                }
                if (ok) {
                    if (!newer) std::copy(factory, factory + QuestCamera::kCams, cal);
                    std::string all;
                    for (int c = 0; c < QuestCamera::kCams; c++) all += (c ? ";" : "") + CalToString(cal[c]);
                    if (all != GetStr(key::calibration)) {
                        VRSettings()->SetString(kSection, key::calibration, all.c_str());
                        camera_.Recalibrate(cal);
                    }
                    Log("using the headset's %s camera calibration", newer ? "own up to date" : "factory");
                } else {
                    Log("couldn't read the headset's camera calibration, so %s values are used", cal_from_headset_ ? "last time's" : "typical");
                }
            }

            int factors = cfg.passthrough_factor * 10 + cfg.passthrough_top_factor;
            if (running_on != serial || running_factor != factors) {
                Log("starting the camera helper on the headset");
                view_key = NewViewKey();
                if (!adb.StartCamera(serial, HelperPath(), view_key, cfg.passthrough_factor, cfg.passthrough_top_factor,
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
                if (s == INVALID_SOCKET && !Wait(1000)) break;
            }
            if (s == INVALID_SOCKET) {
                Log("couldn't connect to the camera helper");
                running_on.clear();
                continue;
            }
            send(s, view_key.data(), (int)view_key.size(), 0);
            ReceiveFrames(s, cfg.passthrough_factor, cfg.passthrough_top_factor);
            if (!stop_ && camera_.Wanted()) Log("lost the camera feed, reconnecting");
            closesocket(s);
            idle_since = Clock::now();
        }

        WSACleanup();  // the helper itself is stopped by Cleanup
    }

    static constexpr int kOffDelayMs = 1500;

    // shared between threads, guarded by m_
    std::mutex m_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    Config cfg_;
    Status status_ = Status::Starting;
    std::string shown_status_, shown_heat_;  // main thread only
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
    Clock::time_point next_hand_check_{};
    bool vd_multimodal_set_ = false;  // off at start leaves vd's setting alone
    bool hand_models_tried_ = false;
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
    std::future<void> guide_;
    std::thread worker_;
    std::thread wear_thread_;

    // camera passthrough
    QuestCamera camera_;
    bool camera_failed_ = false;           // main thread
    bool camera_configured_ = false, cal_from_headset_ = false;
    std::atomic<bool> passthrough_on_{false};
    std::thread camera_thread_, placeholder_thread_, view_thread_, extras_thread_;
    std::atomic<int64_t> last_real_frame_{0};  // qpc ticks
    std::mutex view_m_;
    std::condition_variable view_cv_;
    bool new_picture_ = false;  // one that hasn't been drawn yet
#ifdef QB_DEFER_REDRAW
    std::atomic<bool> publishing_view_{false};
#endif
#ifdef QB_VIEW_BUFFER
    int64_t view_due_ = 0;
#endif
    Clock::time_point adb_ready_at_{};  // worker thread
    HeatLevel heat_level_ = HeatLevel::Unknown;  // under m_
    int heat_cpu_ = 0;                           // under m_
    HeatLevel heat_seen_ = HeatLevel::Unknown;   // extras thread
    int heat_seen_count_ = 0;                    // extras thread
    std::atomic<bool> hot_fan_{false};           // set by the extras thread, read by the worker
    bool extras_wake_ = false;                   // under m_
    // night display as last seen on the headset (extras thread; read by the main thread after night_pull_)
    std::atomic<bool> night_on_{false};
    std::atomic<int> night_kelvin_{2856};
    bool night_known_ = false;
    bool mic_changed_ = false;
    bool night_pull_ = false;  // under m_
    // guardian sync (extras thread, apart from the hand-over under m_)
    Clock::time_point next_guardian_{};
    bool have_link_ = false;
    guardian::Link link_;
    std::vector<guardian::Vec3> outline_;
    std::string outline_uuid_;
    uint64_t outline_stamp_ = 0;
    std::string chaperone_json_;  // under m_
    bool chaperone_new_ = false, chaperone_outline_ = false;  // under m_
    bool chaperone_applied_ = false;                          // main thread
    Clock::time_point cool_since_{};             // extras thread
    struct {
        Clock::duration devices{}, connect{}, check{}, send{};
    } took_;  // worker thread
    std::string camera_on_;  // where the camera helper is running, under m_
};

Provider g_provider;

}  // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* name, int* ret) {
    if (strcmp(name, IServerTrackedDeviceProvider_Version) == 0) return &g_provider;
    if (ret) *ret = VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
