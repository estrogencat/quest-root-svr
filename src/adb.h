#pragma once

#include "util.h"

#include <string>
#include <vector>

struct AdbDevice {
    std::string serial;  // "ip:port" for wifi, hardware serial for usb
    std::string state;   // device, offline, unauthorized, ...
    bool IsNetwork() const { return serial.find(':') != std::string::npos; }
    bool Ready() const { return state == "device"; }
};

// what the headset can do, from Adb::Probe
enum class Probe {
    Unreachable,  // adb couldn't talk to it
    NotQuest,
    NoRoot,       // su is missing or wasn't allowed
    NoService,    // rooted, but the display service isn't there
    Ok,
};

class Adb {
public:
    explicit Adb(const std::atomic<bool>* cancel) : cancel_(cancel) {}

    // finds adb.exe: the setting first, then PATH, then common install spots
    bool Locate(const std::string& configured);
    bool Found() const { return !path_.empty(); }
    const std::wstring& Path() const { return path_; }

    std::vector<AdbDevice> Devices();
    bool Connect(const std::string& addr);
    void Disconnect(const std::string& addr);

    bool IsQuest(const std::string& serial);
    Probe Check(const std::string& serial);

    // sets the backlight scale, 0-100. 0 turns the backlight off; restore_to is the level the
    // headset puts back by itself if it's worn again while steamvr isn't around to do it.
    bool SetBrightness(const std::string& serial, int percent, int restore_to = 100);
    // fades from one level to another in small steps, all on the headset
    bool FadeBrightness(const std::string& serial, int from, int to, int restore_to = 100);

    // a small script on the headset that puts the brightness back after refresh rate changes.
    // starting it replaces a copy that's already running.
    bool StartWatcher(const std::string& serial);
    void StopWatcher(const std::string& serial);

    // runs the fan at full power, past its normal limit, until stopped or the headset restarts
    bool StartFanBoost(const std::string& serial);
    void StopFanBoost(const std::string& serial);
    // tells the fan boost the add-on is still running; it stops by itself after 3 minutes without
    void KeepFanBoost(const std::string& serial);

    // starts the camera helper (qcam) on the headset: it hands over the camera images once, then
    // serves the chosen cameras (bit per camera) on a tcp port over wifi
    bool StartCamera(const std::string& serial, const std::wstring& local_binary, int factor, int top_factor, int port,
                     int mask);
    void StopCamera(const std::string& serial);
    // makes a port on the headset reachable on this pc's localhost (for usb)
    bool Forward(const std::string& serial, int port);
    // a file on the headset, read as root (empty if it couldn't be read)
    std::string ReadRootFile(const std::string& serial, const std::string& path);

    // follows the face sensor through the headset's log, which works without root.
    // calls on_change(worn) with the last known state first, then on every change, until the
    // connection drops or cancel becomes true.
    void WatchWear(const std::string& serial, const std::function<void(bool)>& on_change,
                   const std::atomic<bool>* cancel);

    // the headset's wifi address, read while it's plugged in by usb
    std::string WifiIp(const std::string& serial);
    bool EnableWireless(const std::string& serial, int port);

private:
    ProcResult Run(const std::string& args, DWORD timeout_ms = 10000);
    bool RunScript(const std::string& serial, const char* script, const std::string& remote);
    void KillScript(const std::string& serial, const std::string& pidfile);

    std::wstring path_;
    const std::atomic<bool>* cancel_;
};
