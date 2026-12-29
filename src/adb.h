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

// how warm the headset is, from its own sensors (no root needed)
struct Heat {
    bool ok = false;
    double cpu = 0, gpu = 0, battery = 0;  // hottest sensor of each, celsius
    bool capped = false;                   // the cpu or gpu is held below full speed to cool off
    std::string capped_what;               // which, for the log
    int android_status = 0;                // android's thermal status: 0 none ... 6 shutdown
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
    bool CheckScripts(const std::string& serial);
    // whether the watcher and fan boost scripts were running at the last check or brightness call.
    // the headset restarting (a flat battery, say) ends them without adb noticing a thing
    bool WatcherAlive() const { return watcher_alive_; }
    bool FanAlive() const { return fan_alive_; }

    // a small script on the headset that puts the brightness back after refresh rate changes.
    // starting it replaces a copy that's already running.
    bool StartWatcher(const std::string& serial);
    void StopWatcher(const std::string& serial);

    // runs the fan at full power, past its normal limit, until stopped or the headset restarts
    // percent of full power, 40-100 (lower could let the headset overheat)
    bool StartFanBoost(const std::string& serial, int percent);
    void StopFanBoost(const std::string& serial);
    // sets the fan boost's speed, which also tells it the add-on is still running; it stops by
    // itself after 3 minutes without
    void KeepFanBoost(const std::string& serial, int percent);

    // reads the headset's temperatures and whether it's slowing down to cool off
    Heat ReadHeat(const std::string& serial);

    // the quest's own night display (a warmer picture), kept in meta's preference store. needs root.
    bool GetNightDisplay(const std::string& serial, bool* on, int* kelvin);
    bool SetNightDisplay(const std::string& serial, bool on, int kelvin);

    // how hard the headset filters its microphone: 0 as normal, 1 gentler, 2 not at all. android puts
    // its own values back each time the microphone opens. true if anything had to change. needs root.
    bool SetMicNoise(const std::string& serial, int mode);

    // starts the camera helper (qcam) on the headset: it hands over the camera images once, then
    // serves the chosen cameras (bit per camera) on a tcp port over wifi
    bool StartCamera(const std::string& serial, const std::wstring& local_binary, const std::string& view_key, int factor, int top_factor, int port,
                     int mask);
    void StopCamera(const std::string& serial);
    // makes a port on the headset reachable on this pc's localhost (for usb)
    bool Forward(const std::string& serial, int port);
    // a file on the headset, read as root (empty if it couldn't be read)
    std::string ReadRootFile(const std::string& serial, const std::string& path);
    // what the guardian service reports: the boundary in use, the play area and the head's pose
    std::string GuardianDump(const std::string& serial);

    // virtual desktop's own "hands and controllers at once" mode (its UseMultiModal setting). vd
    // only offers it on headsets it thinks support it, so this sets it in vd's settings file and
    // restarts vd if it's running. needs root. *on gets the state it ended in.
    bool GetVdMultiModal(const std::string& serial, bool* on);
    bool SetVdMultiModal(const std::string& serial, bool on);
    // restarts virtual desktop on the headset with a small hook that saves meta's hand mesh, then
    // copies it here as handmesh_1.bin (left) and handmesh_2.bin (right). needs root, and hand
    // tracking turned on in vd. *why says what went wrong.
    bool GrabHandMesh(const std::string& serial, const std::wstring& injector, const std::wstring& hook,
                      const std::wstring& out_dir, std::string* why);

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
    ProcResult RunRoot(const std::string& serial, const std::string& cmd, DWORD timeout_ms);
    bool PushScript(const std::string& serial, const std::string& text, const std::string& remote);
    bool RunScript(const std::string& serial, const char* script, const std::string& remote);
    void KillScript(const std::string& serial, const std::string& pidfile, const std::string& script);
    // pushes a script and runs it as root, waiting for it to finish
    ProcResult RunRootScript(const std::string& serial, const char* script, const std::string& remote,
                             const std::string& args, DWORD timeout_ms);
    bool Push(const std::string& serial, const std::wstring& local, const std::string& remote, const char* mode);

    void NoteAlive(const std::string& out);

    std::wstring path_;
    HiddenShell root_;
    std::string root_for_;
    const std::atomic<bool>* cancel_;
    bool watcher_alive_ = false, fan_alive_ = false;
};
