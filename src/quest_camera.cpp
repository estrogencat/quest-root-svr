#include "quest_camera.h"

#include "util.h"
#include "vr_paths.h"
#include "pacing.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

using namespace vr;

namespace {

// numbers inside the first [...] after `from`
std::vector<double> NumberList(const std::string& s, size_t from) {
    std::vector<double> out;
    size_t open = s.find('[', from);
    size_t close = s.find(']', open);
    if (open == std::string::npos || close == std::string::npos) return out;
    const char* p = s.c_str() + open + 1;
    const char* end = s.c_str() + close;
    while (p < end) {
        char* next = nullptr;
        double d = strtod(p, &next);
        if (next == p) { p++; continue; }
        out.push_back(d);
        p = next;
    }
    return out;
}

}  // namespace

bool ParseCalibration(const std::string& json, int id, CameraCal* out) {
    // find "Id": "<id>"
    std::string want = "\"" + std::to_string(id) + "\"";
    size_t at = 0;
    for (;;) {
        at = json.find("\"Id\"", at);
        if (at == std::string::npos) return false;
        size_t colon = json.find(':', at);
        size_t val = json.find_first_not_of(" \t\r\n", colon + 1);
        if (val != std::string::npos && json.compare(val, want.size(), want) == 0) break;
        at++;
    }
    size_t next_cam = json.find("\"Id\"", at + 4);
    auto within = [&](size_t p) { return p != std::string::npos && (next_cam == std::string::npos || p < next_cam); };

    size_t dfc = json.find("\"DeviceFromCamera\"", at);
    size_t proj = json.find("\"Projection\"", at);
    size_t dist = json.find("\"Distortion\"", at);
    if (!within(dfc) || !within(proj) || !within(dist)) return false;
    auto m = NumberList(json, dfc);
    auto p = NumberList(json, json.find("\"Coefficients\"", proj));
    auto d = NumberList(json, json.find("\"Coefficients\"", dist));
    if (m.size() < 12 || p.size() < 3 || d.size() < 6) return false;

    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) out->rot[r][c] = m[r * 4 + c];
        out->pos[r] = m[r * 4 + 3];
    }
    out->f = p[0];
    out->cx = p[1];
    out->cy = p[2];
    for (int i = 0; i < 6; i++) out->k[i] = d[i];
    out->p[0] = d.size() >= 8 ? d[6] : 0;
    out->p[1] = d.size() >= 8 ? d[7] : 0;
    return true;
}

CameraCal DefaultCalibration(int id) {
    // from a quest 2's factory file; every unit is close to this
    static const CameraCal cams[4] = {
        {{{0.6347, 0.1192, -0.7635}, {0.7009, -0.5050, 0.5037}, {-0.3255, -0.8548, -0.4041}}, {-0.0717, 0.0313, -0.0629}, 241.76, 319.86, 241.71, {-0.02032, 0.08553, -0.05009, -0.00133, 0.00534, -0.00087}, {-0.00082, -0.00050}},
        {{{0.2040, 0.9632, -0.1750}, {0.7317, -0.2688, -0.6264}, {-0.6504, -0.0003, -0.7596}}, {-0.0477, -0.0352, -0.0681}, 241.96, 321.06, 240.83, {-0.02214, 0.08909, -0.05475, 0.00211, 0.00406, -0.00069}, {0.00048, 0.00111}},
        {{{-0.2078, 0.9632, 0.1705}, {0.7368, 0.2687, -0.6205}, {-0.6434, -0.0033, -0.7655}}, {0.0474, -0.0352, -0.0684}, 242.90, 319.40, 239.18, {-0.01922, 0.08625, -0.05071, -0.00035, 0.00445, -0.00063}, {0.00010, -0.00072}},
        {{{-0.6321, 0.1157, 0.7662}, {0.7058, 0.4940, 0.5077}, {-0.3198, 0.8617, -0.3939}}, {0.0716, 0.0308, -0.0631}, 242.66, 319.27, 238.03, {-0.02063, 0.08213, -0.04275, -0.00782, 0.00794, -0.00125}, {-0.00085, -0.00191}},
    };
    return cams[std::clamp(id, 0, 3)];
}

namespace {

const double kMaxAngle = kLensMaxAngle, kFadeAngle = 10 * 3.14159265358979 / 180;

// where a point (device frame, meters) lands in a camera's 640x480 image, and how much to trust
// it there: fades out near the image edges and at steep angles, so cameras blend softly
bool Project(const CameraCal& c, const double P[3], double* u, double* v, double* trust) {
    double d[3] = {P[0] - c.pos[0], P[1] - c.pos[1], P[2] - c.pos[2]};
    double x = 0, y = 0, z = 0;
    for (int r = 0; r < 3; r++) {
        x += c.rot[r][0] * d[r];
        y += c.rot[r][1] * d[r];
        z += c.rot[r][2] * d[r];
    }
    double th;
    if (!Lens(c, x, y, z, u, v, &th)) return false;
    double edge = std::min(std::min(*u, QuestCamera::kRawW - 1 - *u), std::min(*v, QuestCamera::kRawH - 1 - *v));
    if (edge <= 0) return false;
    auto smooth = [](double t) {
        t = std::clamp(t, 0.0, 1.0);
        return t * t * (3 - 2 * t);
    };
    *trust = smooth(edge / 40.0) * smooth((kMaxAngle - th) / kFadeAngle);
    return *trust > 0;
}

}  // namespace

int64_t QuestCamera::Now() const {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

double QuestCamera::Focal() const { return kEyeW / (kEyeFovDeg * 3.14159265358979 / 180.0); }
double QuestCamera::FlatFocal() const { return (kEyeW / 2.0) / std::tan(kEyeFovDeg * 3.14159265358979 / 360.0); }

void QuestCamera::Configure(const CameraCal cams[kCams], double distance_m, bool yuyv) {
    yuyv_ = yuyv;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    freq_ = f.QuadPart;
    for (int c = 0; c < kCams; c++) cal_[c] = cams[c];
    distance_ = std::clamp(distance_m, 0.3, 10.0);
    for (int c = 0; c < kCams; c++)
        for (int v = 0; v < 256; v++) tone_[c][v] = (uint8_t)v;
}

void QuestCamera::Recalibrate(const CameraCal cams[kCams]) {
    std::unique_lock<std::shared_mutex> nr_lk(nr_m_);
    std::lock_guard<std::mutex> lk(push_m_);
    for (int c = 0; c < kCams; c++) cal_[c] = cams[c];
    lut_zoom_ = 0;
}

static void NrLog(const char* msg) { Log("%s", msg); }

// (re)loads passthrough_nr.dll when it's new or has changed. it's run from a copy, so the file
// itself stays free to be replaced
void QuestCamera::LoadNr() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&NrLog, &self);
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(self, buf, MAX_PATH);
    std::wstring path = buf;
    path = path.substr(0, path.find_last_of(L'\\')) + L"\\passthrough_nr.dll";
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return;
    uint64_t when = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    if (when == nr_time_) return;

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring copy = std::wstring(tmp) + L"quest_nr_" + std::to_wstring(fa.ftLastWriteTime.dwLowDateTime) + L".dll";
    if (!CopyFileW(path.c_str(), copy.c_str(), FALSE)) return;  // still being written; try again later
    nr_time_ = when;
    HMODULE mod = LoadLibraryW(copy.c_str());
    if (!mod) return;
    auto api = (NrApiFn)GetProcAddress(mod, "nr_api");
    auto create = (NrCreateFn)GetProcAddress(mod, "nr_create");
    auto process = (NrProcessFn)GetProcAddress(mod, "nr_process");
    auto render = (NrRenderFn)GetProcAddress(mod, "nr_render");
    auto destroy = (NrDestroyFn)GetProcAddress(mod, "nr_destroy");
    if (!api || api() != kNrApi || !create || !process || !render || !destroy) {
        Log("passthrough_nr.dll doesn't match this version of the add-on");
        FreeLibrary(mod);
        DeleteFileW(copy.c_str());
        return;
    }
    std::unique_lock<std::shared_mutex> lk(nr_m_);
    if (nr_) nr_destroy_(nr_);
    if (nr_mod_) FreeLibrary((HMODULE)nr_mod_);
    if (!nr_copy_.empty()) DeleteFileW(nr_copy_.c_str());
    nr_mod_ = mod;
    nr_copy_ = copy;
    nr_process_ = process;
    nr_render_ = render;
    nr_destroy_ = destroy;
    nr_ = create(NrLog);
}

void QuestCamera::Denoise(const uint8_t* const cams[kCams], const int factor[kCams], double taken,
                          bool (*head_at)(double when, double head[3][4]), int nr) {
    if (nr_check_++ % 25 == 0) LoadNr();  // about once a second
    std::shared_lock<std::shared_mutex> lk(nr_m_);
    NrFrame fr{};
    fr.count = kCams;
    fr.taken = taken;
    fr.head_at = head_at;
    fr.strength = nr;
    fr.head_gap = head_gap;
    for (int c = 0; c < kCams; c++) {
        const size_t n = (size_t)(kRawW / factor[c]) * (kRawH / factor[c]);
        clean_[c].resize(n);
        fr.cams[c] = {cams[c], clean_[c].data(), factor[c], cal_[c]};
        if (!nr_) memcpy(clean_[c].data(), cams[c], n);
    }
    if (nr_) nr_process_(nr_, &fr);
}

bool QuestCamera::Setup(PropertyContainerHandle_t h) {
    if (queue_) return true;
    CVRPropertyHelpers* props = VRProperties();
    // room view refuses to start below these versions (it was made for the index's camera)
    auto at_least = [&](ETrackedDeviceProperty p, uint64_t v) {
        ETrackedPropertyError e;
        if (props->GetUint64Property(h, p, &e) < v || e != TrackedProp_Success) props->SetUint64Property(h, p, v);
    };
    at_least(Prop_FirmwareVersion_Uint64, 0x56456ba0);
    at_least(Prop_FPGAVersion_Uint64, 0x104);
    props->SetUint64Property(h, Prop_CameraFirmwareVersion_Uint64, 0x200040049);
    props->SetStringProperty(h, Prop_CameraFirmwareDescription_String, "Quest tracking cameras, seen from each eye");

    props->SetBoolProperty(h, Prop_HasCamera_Bool, true);
    props->SetInt32Property(h, Prop_NumCameras_Int32, 2);  // one per eye
    props->SetInt32Property(h, Prop_CameraFrameLayout_Int32,
                            EVRTrackedCameraFrameLayout_Stereo | EVRTrackedCameraFrameLayout_HorizontalLayout);
    props->SetInt32Property(h, Prop_CameraStreamFormat_Int32, Format());
    props->SetBoolProperty(h, Prop_AllowCameraToggle_Bool, true);
    props->SetBoolProperty(h, Prop_SupportsRoomViewDepthProjection_Bool, false);
    props->SetBoolProperty(h, Prop_AllowLightSourceFrequency_Bool, false);
    props->SetBoolProperty(h, Prop_Hmd_SupportsRoomViewDirect_Bool, false);
    props->SetBoolProperty(h, Prop_CameraSupportsCompatibilityModes_Bool, false);
    props->SetInt32Property(h, Prop_CameraCompatibilityMode_Int32, 0);

    ETrackedPropertyError pe = TrackedProp_Success;
    float ipd = props->GetFloatProperty(h, Prop_UserIpdMeters_Float, &pe);
    if (pe == TrackedProp_Success && ipd > 0.045f && ipd < 0.085f) ipd_ = ipd;

    // a perfectly even fisheye, so nothing to correct on top of that
    std::vector<int32_t> funcs = {VRDistortionFunctionType_FTheta, VRDistortionFunctionType_FTheta};
    props->SetPropertyVector(h, Prop_CameraDistortionFunction_Int32_Array, k_unInt32PropertyTag, &funcs);
    std::vector<double> coeffs(16, 0.0);
    props->SetPropertyVector(h, Prop_CameraDistortionCoefficients_Float_Array, k_unFloatPropertyTag, &coeffs);
    std::vector<float> wb = {1, 1, 1, 0, 1, 1, 1, 0};
    props->SetPropertyVector(h, Prop_CameraWhiteBalance_Vector4_Array, k_unHmdVector4PropertyTag, &wb);

    // each picture is taken from an eye, looking straight ahead
    std::vector<HmdMatrix34_t> xf(2);
    for (int e = 0; e < 2; e++) {
        HmdMatrix34_t& m = xf[e];
        memset(&m, 0, sizeof m);
        m.m[0][0] = m.m[1][1] = m.m[2][2] = 1;
        m.m[0][3] = (float)((e ? 0.5 : -0.5) * ipd_);
    }
    props->SetProperty(h, Prop_CameraToHeadTransform_Matrix34, &xf[0], sizeof(HmdMatrix34_t), k_unHmdMatrix34PropertyTag);
    props->SetPropertyVector(h, Prop_CameraToHeadTransforms_Matrix34_Array, k_unHmdMatrix34PropertyTag, &xf);

    // the frame queue room view reads from
    IVRBlockQueue* q = VRBlockQueue();
    IVRPaths* paths = VRPaths();
    if (!q || !paths) {
        Log("this steamvr version doesn't have the camera frame queue");
        return false;
    }
    PropertyContainerHandle_t queue = 0;
    EBlockQueueError qe = q->Create(&queue, "/lighthouse/camera/raw_frames", FrameBytes(), 512, 4, 0);
    if (qe != BlockQueueError_None) {
        Log("couldn't make the camera frame queue (error %d)", (int)qe);
        return false;
    }
    auto handle = [&](const char* p) {
        PathHandle_t hp = 0;
        paths->StringToHandle(&hp, p);
        return hp;
    };
    // frame format and size go on the queue itself, one at a time
    auto write_int = [&](const char* p, int32_t v) {
        PathWrite_t w{};
        w.ulPath = handle(p);
        w.writeType = PropertyWrite_Set;
        w.unTag = k_unInt32PropertyTag;
        w.unBufferSize = sizeof v;
        w.pvBuffer = &v;
        return paths->WritePathBatch(queue, &w, 1);
    };
    write_int("/format", Format());
    write_int("/width", kEyeW * 2);
    write_int("/height", kEyeH);
    write_int("/frame_format", Format());
    write_int("/frame_width", kEyeW * 2);
    write_int("/frame_height", kEyeH);

    h_size_ = handle("/frame_size");
    h_seq_ = handle("/frame_sequence");
    h_mono_ = handle("/frame_time_monotonic");
    h_ticks_ = handle("/server_time_ticks");
    h_rate_ = handle("/delivery_rate");
    h_elapsed_ = handle("/elapsed_time");
    queue_ = queue;
    start_ticks_ = Now();
    Log("added the headset's cameras to steamvr");
    return true;
}

void QuestCamera::BuildLut(const int factor[kCams], double zoom) {
    // steamvr isn't told about the zoom; zoom only changes what's drawn, so it can be tuned live
    const double fs = Focal() * zoom;
    lut_zoom_ = zoom;
    const int n = kEyeW * kEyeH;
    overlaps_.clear();
    for (int c = 0; c < kCams; c++) {
        lut_factor_[c] = factor[c];
    }
    for (int e = 0; e < 2; e++) {
        const double side = e ? 1 : -1;
        // nearest view first: the camera on this eye's side, lower before upper, then the far side.
        // the others only fill in where it can't see, so the eye mostly gets one camera's picture
        int order[kCams] = {0, 1, 2, 3};
        auto rank = [&](int c) { return (cal_[c].pos[0] * side > 0 ? 0 : 2) + (cal_[c].pos[1] < 0 ? 0 : 1); };
        std::sort(order, order + kCams, [&](int a, int b) { return rank(a) < rank(b); });
        // brightness matching pairs: this eye's main camera against the rest of its side, and the
        // other lower camera (once, from the left eye)
        Overlap ov_far{order[0], order[2], {}}, ov_up{order[0], order[1], {}};

        lut_[e].assign((size_t)n * 2, Tap{0, 0, 0, 0, 0});
        for (int j = 0; j < kEyeH; j++)
            for (int i = 0; i < kEyeW; i++) {
                const double x = i + 0.5 - kEyeW / 2.0, y = j + 0.5 - kEyeH / 2.0, r = std::hypot(x, y);
                double d[3] = {x * std::sin(r / fs) / r, -y * std::sin(r / fs) / r, -std::cos(r / fs)};
                double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                double P[3] = {side * ipd_ / 2 + d[0] / len * distance_, d[1] / len * distance_, d[2] / len * distance_};

                double covered = 0, best_a[2] = {0, 0}, best_u[2], best_v[2], trust_of[kCams] = {};
                double us[kCams], vs[kCams];
                int best_c[2] = {-1, -1};
                for (int k = 0; k < kCams; k++) {
                    int c = order[k];
                    double u, v, t;
                    if (!Project(cal_[c], P, &u, &v, &t)) continue;
                    trust_of[c] = t;
                    us[c] = u;
                    vs[c] = v;
                    double a = t * (1 - covered);
                    covered += a;
                    if (a > best_a[0]) {
                        best_a[1] = best_a[0], best_c[1] = best_c[0], best_u[1] = best_u[0], best_v[1] = best_v[0];
                        best_a[0] = a, best_c[0] = c, best_u[0] = u, best_v[0] = v;
                    } else if (a > best_a[1]) {
                        best_a[1] = a, best_c[1] = c, best_u[1] = u, best_v[1] = v;
                    }
                }
                double kept = best_a[0] + best_a[1];
                for (int t = 0; t < 2; t++) {
                    if (best_c[t] < 0 || best_a[t] <= 0) continue;
                    int c = best_c[t];
                    double fu = std::clamp(best_u[t] / factor[c], 0.0, raw_w_[c] - 1.001);
                    double fv = std::clamp(best_v[t] / factor[c], 0.0, kRawH / factor[c] - 1.001);
                    int u0 = (int)fu, v0 = (int)fv;
                    Tap& tap = lut_[e][((size_t)j * kEyeW + i) * 2 + t];
                    tap.cam = (uint8_t)c;
                    tap.off = (uint32_t)(v0 * raw_w_[c] + u0);
                    tap.fu = (uint8_t)std::min(255.0, (fu - u0) * 256);
                    tap.fv = (uint8_t)std::min(255.0, (fv - v0) * 256);
                    tap.weight = (uint8_t)std::lround(255 * covered * best_a[t] / kept);
                }

                if (((j * kEyeW + i) % 7) == 0)
                    for (Overlap* o : {&ov_far, &ov_up}) {
                        if (trust_of[o->a] < 0.6 || trust_of[o->b] < 0.6 || o->at.size() >= 4000) continue;
                        auto at = [&](int c) {
                            int u = (int)(us[c] / factor[c]), v = (int)(vs[c] / factor[c]);
                            return (uint32_t)(v * raw_w_[c] + u);
                        };
                        o->at.push_back({at(o->a), at(o->b)});
                    }
            }
        // the order gains get worked out in: lower pair first, then each upper one
        if (e == 0) overlaps_.insert(overlaps_.begin(), ov_far);
        overlaps_.push_back(ov_up);
    }
}

// the cameras expose on their own, so scale each one to match its neighbour where they overlap
void QuestCamera::UpdateGains(const uint8_t* const cams[kCams]) {
    bool known[kCams] = {};
    double target[kCams] = {1, 1, 1, 1};
    if (!overlaps_.empty()) known[overlaps_[0].a] = true;
    for (const Overlap& o : overlaps_) {
        if (!known[o.a] || o.at.size() < 50) continue;
        double sa = 0, sb = 0;
        for (auto& p : o.at) {
            int a = cams[o.a][p.first], b = cams[o.b][p.second];
            if (a > 245 || b > 245) continue;  // blown out, says nothing about exposure
            sa += a;
            sb += b;
        }
        if (sb < 1000) continue;
        target[o.b] = std::clamp(target[o.a] * sa / sb, 0.5, 2.0);
        known[o.b] = true;
    }
    for (int c = 0; c < kCams; c++) {
        gain_[c] = 0.8 * gain_[c] + 0.2 * target[c];
        for (int v = 0; v < 256; v++) tone_[c][v] = (uint8_t)std::min(255.0, v * gain_[c] + 0.5);
    }
}

uint8_t* QuestCamera::Acquire(PropertyContainerHandle_t* block) {
    uint8_t* buf = nullptr;
    *block = 0;
    // with nothing reading, the queue never frees up and this would wait forever
    bool reader = false;
    if (closing_ || VRBlockQueue()->QueueHasReader(queue_, &reader) != BlockQueueError_None || !reader) return nullptr;
    if (VRBlockQueue()->AcquireWriteOnlyBlock(queue_, block, (void**)&buf) != BlockQueueError_None) return nullptr;
    return buf;
}

void QuestCamera::PushFrame(const uint8_t* const cams[kCams], const int factor[kCams], double zoom, int64_t stamp_ticks,
                            bool (*head_at)(double when, double head[3][4]), int nr) {
    if (!queue_ || !Wanted()) return;
    for (int c = 0; c < kCams; c++) raw_w_[c] = kRawW / factor[c];
    Denoise(cams, factor, (double)stamp_ticks / (double)freq_, head_at, nr);
    if (nr_) {
        view_ready_ = true;
        return;
    }
    // no distances to work with: draw it as if everything's equally far away
    view_ready_ = false;
    std::lock_guard<std::mutex> lk(push_m_);
    if (memcmp(factor, lut_factor_, sizeof lut_factor_) != 0 || zoom != lut_zoom_) BuildLut(factor, zoom);
    const uint8_t* clean[kCams] = {clean_[0].data(), clean_[1].data(), clean_[2].data(), clean_[3].data()};
    if (frames_++ % 5 == 0) UpdateGains(clean);

    PropertyContainerHandle_t block;
    uint8_t* out = Acquire(&block);
    if (!out) return;
    Render(clean, out);
    Submit(block, stamp_ticks - freq_ * 33 / 1000);  // about when they were taken
}

void QuestCamera::PushView(const double head[3][4], double zoom, int64_t ticks) {
    if (!queue_ || !Wanted() || !view_ready_) return;
    std::shared_lock<std::shared_mutex> nr_lk(nr_m_);
    if (!nr_) return;
    std::lock_guard<std::mutex> lk(push_m_);
    NrView v{};
    memcpy(v.head, head, sizeof v.head);
    v.ipd = ipd_;
    v.focal = Focal() * zoom;
    v.eye_w = kEyeW;
    v.eye_h = kEyeH;
    v.yuyv = yuyv_;
    PropertyContainerHandle_t block;
    QB_START(acquire);
    v.out = Acquire(&block);
    QB_TRACE("acquire", acquire, v.out != nullptr);
    if (!v.out) return;
    // a swapped dll has nothing until its first pictures. the block has to go back either way
    if (!nr_render_(nr_, &v)) memset(v.out, yuyv_ ? 0x80 : 0x40, FrameBytes());
    Submit(block, ticks);
}

void QuestCamera::Render(const uint8_t* const cams[kCams], uint8_t* out) const {
    for (int e = 0; e < 2; e++) {
        const Tap* t = lut_[e].data();
        for (int j = 0; j < kEyeH; j++) {
            uint8_t* o = out + ((size_t)j * kEyeW * 2 + e * kEyeW) * Bpp();
            for (int i = 0; i < kEyeW; i++, t += 2) {
                int sum = 0;
                for (int k = 0; k < 2; k++) {
                    const Tap& tp = t[k];
                    if (!tp.weight) continue;
                    const uint8_t* p = cams[tp.cam] + tp.off;
                    const int rw = raw_w_[tp.cam];
                    int top = p[0] * (256 - tp.fu) + p[1] * tp.fu;
                    int bot = p[rw] * (256 - tp.fu) + p[rw + 1] * tp.fu;
                    int val = (top * (256 - tp.fv) + bot * tp.fv) >> 16;
                    sum += tone_[tp.cam][val] * tp.weight;
                }
                uint32_t g = (uint32_t)((sum + 127) / 255);
                if (yuyv_)
                    ((uint16_t*)o)[i] = (uint16_t)(g | 0x8000);  // brightness, with no color
                else
                    ((uint32_t*)o)[i] = g | (g << 8) | (g << 16) | 0xff000000u;
            }
        }
    }
}

void QuestCamera::PushPlaceholder(int64_t ticks) {
    if (!queue_ || !Wanted()) return;
    std::lock_guard<std::mutex> lk(push_m_);
    PropertyContainerHandle_t block;
    uint8_t* out = Acquire(&block);
    if (!out) return;
    if (yuyv_)
        std::fill((uint16_t*)out, (uint16_t*)out + (size_t)kEyeW * 2 * kEyeH, (uint16_t)0x8040);
    else
        std::fill((uint32_t*)out, (uint32_t*)out + (size_t)kEyeW * 2 * kEyeH, 0xff404040u);
    QB_TRACE("placeholder");
    Submit(block, ticks);
}

void QuestCamera::Submit(PropertyContainerHandle_t block, int64_t capture_ticks) {
    int32_t size = FrameBytes();
    uint64_t seq = seq_++ % 16;
    double mono = (double)capture_ticks / (double)freq_;
    uint64_t ticks = (uint64_t)capture_ticks;
    double rate = last_capture_ ? (double)(capture_ticks - last_capture_) / (double)freq_ : 0.04;
    double elapsed = (double)(capture_ticks - start_ticks_) / (double)freq_;
    last_capture_ = capture_ticks;

    PathWrite_t w[6]{};
    auto set = [](PathWrite_t& e, uint64_t path, void* p, uint32_t n, PropertyTypeTag_t tag) {
        e.ulPath = path;
        e.writeType = PropertyWrite_Set;
        e.pvBuffer = p;
        e.unBufferSize = n;
        e.unTag = tag;
    };
    set(w[0], h_size_, &size, sizeof size, k_unInt32PropertyTag);
    set(w[1], h_seq_, &seq, sizeof seq, k_unUint64PropertyTag);
    set(w[2], h_mono_, &mono, sizeof mono, k_unDoublePropertyTag);
    set(w[3], h_ticks_, &ticks, sizeof ticks, k_unUint64PropertyTag);
    set(w[4], h_rate_, &rate, sizeof rate, k_unDoublePropertyTag);
    set(w[5], h_elapsed_, &elapsed, sizeof elapsed, k_unDoublePropertyTag);
    QB_START(submit);
    [[maybe_unused]] auto paths = VRPaths()->WritePathBatch(block, w, 6);
    [[maybe_unused]] auto release = VRBlockQueue()->ReleaseWriteOnlyBlock(queue_, block);
    QB_TRACE("submit", submit, mono, paths, release);
    if (auto cb = sink_.load()) cb->OnCameraVideoSinkCallback();
    QB_TRACE("returned", submit);
}

bool QuestCamera::GetCameraFrameDimensions(ECameraVideoStreamFormat, uint32_t* w, uint32_t* h) {
    *w = kEyeW * 2;
    *h = kEyeH;
    return true;
}

bool QuestCamera::GetCameraFrameBufferingRequirements(int* queue_size, uint32_t* data_size) {
    *queue_size = 4;
    *data_size = FrameBytes();
    return true;
}

// steamvr hands over buffers here, but reads frames from the block queue instead
bool QuestCamera::SetCameraFrameBuffering(int count, void**, uint32_t) { return count >= 1; }
bool QuestCamera::SetCameraVideoStreamFormat(ECameraVideoStreamFormat) { return true; }
ECameraVideoStreamFormat QuestCamera::GetCameraVideoStreamFormat() { return Format(); }

bool QuestCamera::StartVideoStream() {
    if (!active_) Log("steamvr started the camera");
    start_ticks_ = Now();
    active_ = true;
    paused_ = false;
    return true;
}

void QuestCamera::StopVideoStream() {
    Log("steamvr stopped the camera");
    active_ = false;
}

bool QuestCamera::IsVideoStreamActive(bool* paused, float* elapsed) {
    *paused = paused_;
    if (!active_) return false;
    *elapsed = (float)((double)(Now() - start_ticks_) / (double)freq_);
    return true;
}

// frames go through the block queue; returning one here makes steamvr ask again forever
const CameraVideoStreamFrame_t* QuestCamera::GetVideoStreamFrame() { return nullptr; }
void QuestCamera::ReleaseVideoStreamFrame(const CameraVideoStreamFrame_t*) {}
bool QuestCamera::SetAutoExposure(bool) { return true; }

bool QuestCamera::PauseVideoStream() {
    if (!paused_) Log("steamvr paused the camera");
    paused_ = true;
    return true;
}

bool QuestCamera::ResumeVideoStream() {
    if (paused_) Log("steamvr resumed the camera");
    paused_ = false;
    return true;
}

// from a spot in the straightened picture to where that is in ours, both 0 to 1 across one eye
bool QuestCamera::GetCameraDistortion(uint32_t, float u, float v, float* out_u, float* out_v) {
    const double x = (u - 0.5) * kEyeW / FlatFocal(), y = (v - 0.5) * kEyeH / FlatFocal(), r = std::hypot(x, y);
    const double s = Focal() * (r > 1e-9 ? std::atan(r) / r : 1);
    *out_u = (float)(0.5 + x * s / kEyeW);
    *out_v = (float)(0.5 + y * s / kEyeH);
    return true;
}

// the straightened picture: a plain pinhole looking straight ahead, in the units room view expects (x relative to the whole
// side-by-side frame)
bool QuestCamera::GetCameraProjection(uint32_t, EVRTrackedCameraFrameType, float zn, float zf, HmdMatrix44_t* p) {
    const double fs = FlatFocal();
    memset(p, 0, sizeof *p);
    p->m[0][0] = (float)(fs / kEyeW);
    p->m[1][1] = (float)(2 * fs / kEyeH);
    p->m[0][2] = 0.5f;
    p->m[1][2] = 0;
    p->m[2][2] = -zf / (zf - zn);
    p->m[2][3] = -zf * zn / (zf - zn);
    p->m[3][2] = -1;
    return true;
}

bool QuestCamera::SetFrameRate(int, int) { return true; }

bool QuestCamera::SetCameraVideoSinkCallback(ICameraVideoSinkCallback* cb) {
    sink_ = cb;
    return true;  // room view won't start unless this says yes
}

bool QuestCamera::GetCameraCompatibilityMode(ECameraCompatibilityMode* mode) {
    *mode = CAMERA_COMPAT_MODE_BULK_DEFAULT;
    return true;
}
bool QuestCamera::SetCameraCompatibilityMode(ECameraCompatibilityMode) { return true; }

bool QuestCamera::GetCameraFrameBounds(EVRTrackedCameraFrameType, uint32_t* left, uint32_t* top, uint32_t* w, uint32_t* h) {
    *left = 0;
    *top = 0;
    *w = kEyeW * 2;
    *h = kEyeH;
    return true;
}

bool QuestCamera::GetCameraIntrinsics(uint32_t, EVRTrackedCameraFrameType type, HmdVector2_t* focal, HmdVector2_t* center,
                                      EVRDistortionFunctionType* dist_type, double coeffs[k_unMaxDistortionFunctionParameters]) {
    const bool ours = type == VRTrackedCameraFrameType_Distorted;
    focal->v[0] = focal->v[1] = (float)(ours ? Focal() : FlatFocal());
    center->v[0] = kEyeW / 2.0f;
    center->v[1] = kEyeH / 2.0f;
    *dist_type = ours ? VRDistortionFunctionType_FTheta : VRDistortionFunctionType_None;
    for (uint32_t i = 0; i < k_unMaxDistortionFunctionParameters; i++) coeffs[i] = 0.0;
    return true;
}
