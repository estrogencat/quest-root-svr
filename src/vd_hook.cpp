#include "vd_hook.h"

#include "util.h"

#include <openvr_driver.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <map>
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

using ActivateFn = vr::EVRInitError (*)(void* self, uint32_t object_id);
constexpr int kActivateSlot = 0;  // ITrackedDeviceServerDriver::Activate
void** g_hand_vt = nullptr;       // vd's hand device table we patched
ActivateFn g_activate_original = nullptr;
struct HandModel {
    std::string wanted, original, applied;
    vr::PropertyContainerHandle_t container = vr::k_ulInvalidPropertyContainer;
};
std::mutex g_model_mutex;
HandModel g_hands[2];

// activation and later settings changes must share the same original model
void ApplyHandModel(vr::PropertyContainerHandle_t h) {
    if (h == vr::k_ulInvalidPropertyContainer) return;
    auto props = vr::VRProperties();
    vr::ETrackedPropertyError e = vr::TrackedProp_Success;
    std::string serial = props->GetStringProperty(h, vr::Prop_SerialNumber_String, &e);
    if (e != vr::TrackedProp_Success || (serial != "HANDL" && serial != "HANDR")) return;

    std::lock_guard<std::mutex> lk(g_model_mutex);
    auto& hand = g_hands[serial == "HANDL" ? 0 : 1];
    if (hand.wanted.empty() && (hand.original.empty() || hand.container != h)) return;
    auto current = props->GetStringProperty(h, vr::Prop_RenderModelName_String, &e);
    if (e != vr::TrackedProp_Success || current.empty()) return;
    if (hand.wanted.empty()) {
        if (current == hand.applied &&
            props->SetStringProperty(h, vr::Prop_RenderModelName_String, hand.original.c_str()) != vr::TrackedProp_Success)
            return;
        hand = {};
    } else if (current != hand.wanted) {
        if (props->SetStringProperty(h, vr::Prop_RenderModelName_String, hand.wanted.c_str()) != vr::TrackedProp_Success)
            return;
        hand.original = current;
        hand.applied = hand.wanted;
        hand.container = h;
    }
}

vr::EVRInitError HookedActivate(void* self, uint32_t object_id) {
    vr::EVRInitError r = g_activate_original(self, object_id);
    if (r == vr::VRInitError_None)
        ApplyHandModel(vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id));
    return r;
}

// wraps the hand device's Activate, so our model is set before steamvr reads it
void HookHandActivate(vr::ITrackedDeviceServerDriver* drv) {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_activate_original || !drv) return;
    void** vt = *(void***)drv;
    DWORD old;
    if (!VirtualProtect(&vt[kActivateSlot], sizeof(void*), PAGE_READWRITE, &old)) return;
    g_activate_original = (ActivateFn)vt[kActivateSlot];
    g_hand_vt = vt;
    vt[kActivateSlot] = (void*)&HookedActivate;
    VirtualProtect(&vt[kActivateSlot], sizeof(void*), old, &old);
    Log("watching virtual desktop's hands start, for the hand models");
}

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

// --- finger curl from vd's skeleton ---
namespace {

using CreateSkelFn = vr::EVRInputError (*)(void*, vr::PropertyContainerHandle_t, const char*, const char*, const char*,
                                           vr::EVRSkeletalTrackingLevel, const vr::VRBoneTransform_t*, uint32_t,
                                           vr::VRInputComponentHandle_t*);
using UpdateSkelFn = vr::EVRInputError (*)(void*, vr::VRInputComponentHandle_t, vr::EVRSkeletalMotionRange,
                                           const vr::VRBoneTransform_t*, uint32_t);
constexpr int kCreateSkelSlot = 5, kUpdateSkelSlot = 6;  // IVRDriverInput, same in _004 and _005

struct InputTable {
    void** vt;
    CreateSkelFn create;
    UpdateSkelFn update;
};
InputTable g_input[2];
int g_input_count = 0;
handmodel::Rig g_rig[2];

struct HandSkel {
    int hand;                             // 0 left, 1 right
    vr::VRInputComponentHandle_t x[handmodel::kParts], y[handmodel::kParts];
    bool saw_free = false;                // vd sends a pose without a controller, prefer that one
};
std::map<vr::VRInputComponentHandle_t, HandSkel> g_skel;

const InputTable* TableOf(void* self) {
    void** vt = *(void***)self;
    for (int i = 0; i < g_input_count; i++)
        if (g_input[i].vt == vt) return &g_input[i];
    return nullptr;
}

struct Q {
    float w, x, y, z;
};
Q Mul(Q a, Q b) {
    return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z, a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}
void Rotate(Q q, const float v[3], float out[3]) {
    Q p{0, v[0], v[1], v[2]};
    Q r = Mul(Mul(q, p), Q{q.w, -q.x, -q.y, -q.z});
    out[0] = r.x;
    out[1] = r.y;
    out[2] = r.z;
}

// steamvr's hand skeleton: thumb bones 2-5, then four bones and a tip per finger from 6
const int kFingerBones[5][2] = {{2, 5}, {6, 10}, {11, 15}, {16, 20}, {21, 25}};

int Parent(int b) {
    if (b <= 1) return b - 1;
    for (auto& f : kFingerBones)
        if (b == f[0]) return 1;
    return b - 1;
}

// the skeleton's bone positions, all in the hand's own frame (bones are given relative to their parent)
void BonePositions(const vr::VRBoneTransform_t* t, float out[26][3]) {
    Q rot[26];
    for (int b = 0; b < 26; b++) {
        Q local{t[b].orientation.w, t[b].orientation.x, t[b].orientation.y, t[b].orientation.z};
        int par = Parent(b);
        if (par < 0) {
            rot[b] = local;
            memcpy(out[b], t[b].position.v, sizeof out[b]);
            continue;
        }
        float moved[3];
        Rotate(rot[par], t[b].position.v, moved);
        for (int k = 0; k < 3; k++) out[b][k] = out[par][k] + moved[k];
        rot[b] = Mul(rot[par], local);
    }
}

// for testing: while %TEMP%\quest_hand_capture exists, saves vd's skeleton ten times a second
void Capture(int hand, vr::EVRSkeletalMotionRange range, const vr::VRBoneTransform_t* bones, uint32_t count,
             const float* x, const float* y) {
    static ULONGLONG next[2];
    static std::wstring dir;
    ULONGLONG now = GetTickCount64();
    if (now < next[hand]) return;
    next[hand] = now + 100;
    if (dir.empty()) {
        wchar_t tmp[MAX_PATH];
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        if (!n || n >= MAX_PATH) return;
        dir = tmp;
    }
    if (GetFileAttributesW((dir + L"quest_hand_capture").c_str()) == INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, (dir + (hand ? L"quest_hand_capture_right.jsonl" : L"quest_hand_capture_left.jsonl")).c_str(), L"a") || !f)
        return;
    fprintf(f, "{\"t\":%llu,\"range\":%d,\"bones\":[", now, (int)range);
    for (uint32_t b = 0; b < count; b++) {
        const vr::VRBoneTransform_t& t = bones[b];
        fprintf(f, "%s[%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f]", b ? "," : "", t.position.v[0], t.position.v[1], t.position.v[2],
                t.orientation.w, t.orientation.x, t.orientation.y, t.orientation.z);
    }
    fprintf(f, "],\"x\":[");
    for (int p = 0; p < handmodel::kParts; p++) fprintf(f, "%s%.5f", p ? "," : "", x[p]);
    fprintf(f, "],\"y\":[");
    for (int p = 0; p < handmodel::kParts; p++) fprintf(f, "%s%.5f", p ? "," : "", y[p]);
    fprintf(f, "]}\n");
    fclose(f);
}

vr::EVRInputError HookedCreateSkel(void* self, vr::PropertyContainerHandle_t container, const char* name,
                                   const char* skel_path, const char* base_pose, vr::EVRSkeletalTrackingLevel level,
                                   const vr::VRBoneTransform_t* grip, uint32_t grip_count,
                                   vr::VRInputComponentHandle_t* handle) {
    const InputTable* t = TableOf(self);
    vr::EVRInputError r = t->create(self, container, name, skel_path, base_pose, level, grip, grip_count, handle);
    vr::ETrackedPropertyError e = vr::TrackedProp_Success;
    std::string serial = vr::VRProperties()->GetStringProperty(container, vr::Prop_SerialNumber_String, &e);
    if (r != vr::VRInputError_None || !handle || (serial != "HANDL" && serial != "HANDR")) return r;
    HandSkel h{};
    h.hand = serial == "HANDR" ? 1 : 0;
    for (int part = 0; part < handmodel::kParts; part++) {
        std::string base = std::string("/input/hand_") + handmodel::PartName(part);
        vr::VRDriverInput()->CreateScalarComponent(container, (base + "/x").c_str(), &h.x[part],
                                                   vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
        vr::VRDriverInput()->CreateScalarComponent(container, (base + "/y").c_str(), &h.y[part],
                                                   vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
    }
    std::lock_guard<std::mutex> lk(g_m);
    g_skel[*handle] = h;
    Log("following virtual desktop's finger pose on %s", serial.c_str());
    return r;
}

vr::EVRInputError HookedUpdateSkel(void* self, vr::VRInputComponentHandle_t handle, vr::EVRSkeletalMotionRange range,
                                   const vr::VRBoneTransform_t* bones, uint32_t count) {
    const InputTable* t = TableOf(self);
    vr::EVRInputError r = t->update(self, handle, range, bones, count);
    if (count < 26 || !bones) return r;
    HandSkel h;
    {
        std::lock_guard<std::mutex> lk(g_m);
        auto it = g_skel.find(handle);
        if (it == g_skel.end()) return r;
        if (range == vr::VRSkeletalMotionRange_WithoutController) it->second.saw_free = true;
        else if (it->second.saw_free) return r;
        h = it->second;
    }
    float pos[26][3], x[handmodel::kParts], y[handmodel::kParts];
    BonePositions(bones, pos);
    handmodel::PoseInputs(g_rig[h.hand], pos, x, y);
    for (int part = 0; part < handmodel::kParts; part++) {
        vr::VRDriverInput()->UpdateScalarComponent(h.x[part], x[part], 0);
        vr::VRDriverInput()->UpdateScalarComponent(h.y[part], y[part], 0);
    }
    Capture(h.hand, range, bones, count, x, y);
    return r;
}

}  // namespace

void WatchHandInput(const handmodel::Rig rigs[2]) {
    std::lock_guard<std::mutex> lk(g_m);
    g_rig[0] = rigs[0];
    g_rig[1] = rigs[1];
    for (const char* ver : {"IVRDriverInput_004", "IVRDriverInput_005"}) {
        vr::EVRInitError err = vr::VRInitError_None;
        void* iface = vr::VRDriverContext()->GetGenericInterface(ver, &err);
        if (!iface || g_input_count >= 2) continue;
        void** vt = *(void***)iface;
        bool seen = false;
        for (int i = 0; i < g_input_count; i++) seen |= g_input[i].vt == vt;
        if (seen) continue;
        DWORD old;
        if (!VirtualProtect(&vt[kCreateSkelSlot], 2 * sizeof(void*), PAGE_READWRITE, &old)) continue;
        g_input[g_input_count++] = {vt, (CreateSkelFn)vt[kCreateSkelSlot], (UpdateSkelFn)vt[kUpdateSkelSlot]};
        vt[kCreateSkelSlot] = (void*)&HookedCreateSkel;
        vt[kUpdateSkelSlot] = (void*)&HookedUpdateSkel;
        VirtualProtect(&vt[kCreateSkelSlot], 2 * sizeof(void*), old, &old);
    }
}

void SetHandModels(const std::string& left, const std::string& right) {
    std::lock_guard<std::mutex> lk(g_model_mutex);
    g_hands[0].wanted = left;
    g_hands[1].wanted = right;
}

void RefreshHandModels() {
    {
        std::lock_guard<std::mutex> lk(g_model_mutex);
        if (g_hands[0].wanted.empty() && g_hands[1].wanted.empty() &&
            g_hands[0].original.empty() && g_hands[1].original.empty()) return;
    }
    for (vr::TrackedDeviceIndex_t i = 1; i < vr::k_unMaxTrackedDeviceCount; i++)
        ApplyHandModel(vr::VRProperties()->TrackedDeviceToPropertyContainer(i));
}

static bool HookedDeviceAdded(void* self, const char* serial, vr::ETrackedDeviceClass cls,
                              vr::ITrackedDeviceServerDriver* drv) {
    if (cls == vr::TrackedDeviceClass_HMD) Install();  // before steamvr activates it and asks for a camera
    if (cls == vr::TrackedDeviceClass_Controller && serial && (!strcmp(serial, "HANDL") || !strcmp(serial, "HANDR")))
        HookHandActivate(drv);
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
    {
        std::lock_guard<std::mutex> lk(g_model_mutex);
        for (auto& hand : g_hands) hand = {};
    }
    std::lock_guard<std::mutex> lk(g_m);
    g_camera = nullptr;
    // only if virtual desktop is still loaded; if it's gone, so is its table
    if (g_vd_vt && g_original && GetModuleHandleW(kModule) && g_vd_vt[kGetComponentSlot] == (void*)&Hooked)
        Restore(&g_vd_vt[kGetComponentSlot], (void*)g_original);
    for (int i = 0; i < g_input_count; i++) {
        InputTable& t = g_input[i];
        if (t.vt[kCreateSkelSlot] == (void*)&HookedCreateSkel) Restore(&t.vt[kCreateSkelSlot], (void*)t.create);
        if (t.vt[kUpdateSkelSlot] == (void*)&HookedUpdateSkel) Restore(&t.vt[kUpdateSkelSlot], (void*)t.update);
    }
    g_input_count = 0;
    g_skel.clear();
    HMODULE owner = nullptr;
    bool loaded = g_activate_original &&
                  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     (LPCWSTR)g_activate_original, &owner);
    if (g_hand_vt && loaded && g_hand_vt[kActivateSlot] == (void*)&HookedActivate)
        Restore(&g_hand_vt[kActivateSlot], (void*)g_activate_original);
    g_hand_vt = nullptr;
    g_activate_original = nullptr;
    if (g_host_vt && g_added_original && g_host_vt[kDeviceAddedSlot] == (void*)&HookedDeviceAdded)
        Restore(&g_host_vt[kDeviceAddedSlot], (void*)g_added_original);
    g_vd_vt = g_host_vt = nullptr;
    g_original = nullptr;
    g_added_original = nullptr;
}

}  // namespace vdhook
