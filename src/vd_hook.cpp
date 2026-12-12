#include "vd_hook.h"

#include "util.h"

#include <openvr_driver.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

namespace vdhook {
namespace {

constexpr wchar_t kModule[] = L"driver_VirtualDesktop.dll";
constexpr char kClass[] = ".?AVCHMDShimDriver@@";  // msvc's type info name for its headset class
constexpr int kGetComponentSlot = 3;              // ITrackedDeviceServerDriver: Activate, Deactivate, EnterStandby, GetComponent

using GetComponentFn = void* (*)(void* self, const char* name);
using DeviceAddedFn = bool (*)(void* self, const char* serial, vr::ETrackedDeviceClass cls, vr::ITrackedDeviceServerDriver* drv);
constexpr int kDeviceAddedSlot = 0;  // IVRServerDriverHost::TrackedDeviceAdded

std::mutex g_m;
GetComponentFn g_original = nullptr;
void** g_vd_vt = nullptr;    // virtual desktop's table we patched
void** g_host_vt = nullptr;  // and steamvr's
std::atomic<void*> g_camera{nullptr};
std::set<std::string> g_seen;
DeviceAddedFn g_added_original = nullptr;

void* Hooked(void* self, const char* name) {
    void* r = g_original(self, name);
    bool camera = name && strcmp(name, vr::IVRCameraComponent_Version) == 0;
    {
        std::lock_guard<std::mutex> lk(g_m);
        if (name && g_seen.insert(name).second)
            Log("steamvr asked the headset for %s", name);
    }
    if (camera && !r) {
        void* cam = g_camera.load();
        if (cam) return cam;
    }
    return r;
}

struct Section {
    uint8_t* start;
    size_t size;
};

// image sections that are mapped and readable
int Sections(uint8_t* base, Section* out, int max) {
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    int n = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && n < max; i++) {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_READ)) continue;
        out[n++] = {base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize};
    }
    return n;
}

template <typename T>
uint8_t* FindValue(const Section* secs, int n, T value, uint8_t* after = nullptr) {
    for (int s = 0; s < n; s++) {
        uint8_t* p = secs[s].start;
        uint8_t* end = secs[s].start + secs[s].size - sizeof(T);
        if (after && after >= p && after < end) p = after + 1;
        else if (after && after >= end) continue;
        for (; p <= end; p++)
            if (memcmp(p, &value, sizeof(T)) == 0) return p;
    }
    return nullptr;
}

// finds a class's table of virtual functions through its type info:
// type name -> type descriptor -> complete object locator -> the table, which follows a pointer to it
void** FindVtable(HMODULE mod, const char* type_name) {
    auto base = (uint8_t*)mod;
    Section secs[16];
    int n = Sections(base, secs, 16);

    uint8_t* name = nullptr;
    size_t len = strlen(type_name) + 1;
    for (int s = 0; s < n && !name; s++)
        for (uint8_t* p = secs[s].start; p + len <= secs[s].start + secs[s].size; p++)
            if (memcmp(p, type_name, len) == 0) { name = p; break; }
    if (!name) return nullptr;
    uint32_t td_rva = (uint32_t)(name - 16 - base);

    // x64 locator: signature 1, offset, cd offset, type rva, hierarchy rva, its own rva
    uint8_t* col = nullptr;
    for (uint8_t* p = FindValue(secs, n, td_rva); p; p = FindValue(secs, n, td_rva, p)) {
        auto c = (const uint32_t*)(p - 12);
        if (c[0] == 1 && c[1] == 0 && c[5] == (uint32_t)((uint8_t*)c - base)) { col = (uint8_t*)c; break; }
    }
    if (!col) return nullptr;

    uint8_t* ref = FindValue(secs, n, (uint64_t)col);
    return ref ? (void**)(ref + 8) : nullptr;
}

}  // namespace

bool Install() {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_original) return true;
    HMODULE mod = GetModuleHandleW(kModule);
    if (!mod) return false;

    void** vt = FindVtable(mod, kClass);
    if (!vt) {
        Log("couldn't find virtual desktop's headset, so passthrough can't be added");
        return false;
    }
    // sanity check: the entry should point into virtual desktop's own code
    auto base = (uint8_t*)mod;
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto fn = (uint8_t*)vt[kGetComponentSlot];
    if (fn < base || fn >= base + nt->OptionalHeader.SizeOfImage) {
        Log("virtual desktop's headset looks different than expected, so passthrough can't be added");
        return false;
    }

    DWORD old;
    if (!VirtualProtect(&vt[kGetComponentSlot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    g_original = (GetComponentFn)fn;
    g_vd_vt = vt;
    vt[kGetComponentSlot] = (void*)&Hooked;
    VirtualProtect(&vt[kGetComponentSlot], sizeof(void*), old, &old);
    Log("hooked virtual desktop's headset for passthrough");
    return true;
}

void SetCamera(void* camera_component) { g_camera = camera_component; }

static bool HookedDeviceAdded(void* self, const char* serial, vr::ETrackedDeviceClass cls,
                              vr::ITrackedDeviceServerDriver* drv) {
    if (cls == vr::TrackedDeviceClass_HMD) Install();  // before steamvr activates it and asks for a camera
    return g_added_original(self, serial, cls, drv);
}

void WatchDeviceAdded() {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_added_original) return;
    auto host = (void***)vr::VRServerDriverHost();
    if (!host) return;
    void** vt = *host;
    DWORD old;
    if (!VirtualProtect(&vt[kDeviceAddedSlot], sizeof(void*), PAGE_READWRITE, &old)) return;
    g_added_original = (DeviceAddedFn)vt[kDeviceAddedSlot];
    g_host_vt = vt;
    vt[kDeviceAddedSlot] = (void*)&HookedDeviceAdded;
    VirtualProtect(&vt[kDeviceAddedSlot], sizeof(void*), old, &old);
}

static void Restore(void** slot, void* original) {
    DWORD old;
    if (*slot == original || !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return;
    *slot = original;
    VirtualProtect(slot, sizeof(void*), old, &old);
}

void Uninstall() {
    std::lock_guard<std::mutex> lk(g_m);
    g_camera = nullptr;
    // only if virtual desktop is still loaded; if it's gone, so is its table
    if (g_vd_vt && g_original && GetModuleHandleW(kModule) && g_vd_vt[kGetComponentSlot] == (void*)&Hooked)
        Restore(&g_vd_vt[kGetComponentSlot], (void*)g_original);
    if (g_host_vt && g_added_original && g_host_vt[kDeviceAddedSlot] == (void*)&HookedDeviceAdded)
        Restore(&g_host_vt[kDeviceAddedSlot], (void*)g_added_original);
    g_vd_vt = g_host_vt = nullptr;
    g_original = nullptr;
    g_added_original = nullptr;
}

}  // namespace vdhook
