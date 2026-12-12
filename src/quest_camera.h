#pragma once
// the quest's four tracking cameras as steamvr's headset camera, for room view. each eye's picture
// is built from all four, as seen from that eye, by assuming everything sits at one distance (like
// the quest's own passthrough without depth). steamvr then just shows those two pictures.
// steamvr reads frames from a shared block queue, and each frame's capture time through paths,
// rather than through IVRCameraComponent's own frame calls.

#include <openvr_driver.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// one camera from the headset's factory calibration (/persist/calibration/camera_calibration.json).
// meta's device frame: x right, y up, z back. camera frame: x right, y down, z forward (opencv).
struct CameraCal {
    double rot[3][3];  // device from camera
    double pos[3];     // meters
    double f, cx, cy;  // pixels, 640x480 image
    double k[6];       // fisheye62 radial terms
    double p[2];       // and its two tangential ones
};

// pulls one camera ("Id") out of the calibration file
bool ParseCalibration(const std::string& json, int id, CameraCal* out);
// this unit's values, used until the headset's own file has been read
CameraCal DefaultCalibration(int id);

class QuestCamera : public vr::IVRCameraComponent {
public:
    static constexpr int kCams = 4;
    static constexpr int kRawW = 640, kRawH = 480;  // what the sensors give
    static constexpr int kEyeW = 960, kEyeH = 960;  // each eye's picture, the same as the index's camera
    static constexpr double kEyeFovDeg = 110;       // across each eye's picture

    // the lens side, so steamvr can ask about the camera as soon as the headset is added.
    // yuyv sends frames the way the index's camera does (2 bytes a pixel), instead of rgbx.
    void Configure(const CameraCal cams[kCams], double distance_m, bool yuyv);
    // sets the headset's camera properties and makes the frame queue. call once, after Configure.
    bool Setup(vr::PropertyContainerHandle_t hmd);
    bool Ready() const { return queue_ != 0; }

    // new pictures from the headset (one per camera, raw orientation). camera i is
    // kRawW/factor[i] x kRawH/factor[i]. zoom scales the view (1 = as calibrated).
    // capture_ticks is when they were taken (QueryPerformanceCounter).
    void PushFrame(const uint8_t* const cams[kCams], const int factor[kCams], double zoom, int64_t capture_ticks);
    // plain gray, while the real pictures are on their way
    void PushPlaceholder(int64_t ticks);
    // steamvr is closing: stop handing over frames
    void Close() { closing_ = true; }

    // steamvr has the camera running (room view or an app is using it)
    bool Wanted() const { return active_ && !paused_; }

    // IVRCameraComponent
    bool GetCameraFrameDimensions(vr::ECameraVideoStreamFormat fmt, uint32_t* w, uint32_t* h) override;
    bool GetCameraFrameBufferingRequirements(int* queue_size, uint32_t* data_size) override;
    bool SetCameraFrameBuffering(int count, void** buffers, uint32_t data_size) override;
    bool SetCameraVideoStreamFormat(vr::ECameraVideoStreamFormat fmt) override;
    vr::ECameraVideoStreamFormat GetCameraVideoStreamFormat() override;
    bool StartVideoStream() override;
    void StopVideoStream() override;
    bool IsVideoStreamActive(bool* paused, float* elapsed) override;
    const vr::CameraVideoStreamFrame_t* GetVideoStreamFrame() override;
    void ReleaseVideoStreamFrame(const vr::CameraVideoStreamFrame_t* frame) override;
    bool SetAutoExposure(bool enable) override;
    bool PauseVideoStream() override;
    bool ResumeVideoStream() override;
    bool GetCameraDistortion(uint32_t cam, float u, float v, float* out_u, float* out_v) override;
    bool GetCameraProjection(uint32_t cam, vr::EVRTrackedCameraFrameType type, float znear, float zfar, vr::HmdMatrix44_t* proj) override;
    bool SetFrameRate(int isp_rate, int sensor_rate) override;
    bool SetCameraVideoSinkCallback(vr::ICameraVideoSinkCallback* cb) override;
    bool GetCameraCompatibilityMode(vr::ECameraCompatibilityMode* mode) override;
    bool SetCameraCompatibilityMode(vr::ECameraCompatibilityMode mode) override;
    bool GetCameraFrameBounds(vr::EVRTrackedCameraFrameType type, uint32_t* left, uint32_t* top, uint32_t* w, uint32_t* h) override;
    bool GetCameraIntrinsics(uint32_t cam, vr::EVRTrackedCameraFrameType type, vr::HmdVector2_t* focal, vr::HmdVector2_t* center,
                             vr::EVRDistortionFunctionType* dist_type, double coeffs[vr::k_unMaxDistortionFunctionParameters]) override;

private:
    // one camera sample for an eye pixel: bilinear from offset, with 8-bit fractions
    struct Tap {
        uint32_t off;
        uint8_t cam, weight, fu, fv;
    };
    // pixels two cameras both see well, to even out their brightness
    struct Overlap {
        int a, b;
        std::vector<std::pair<uint32_t, uint32_t>> at;
    };
    void BuildLut(const int factor[kCams], double zoom);
    void UpdateGains(const uint8_t* const cams[kCams]);
    void Render(const uint8_t* const cams[kCams], uint8_t* out) const;  // both eyes, side by side
    vr::ECameraVideoStreamFormat Format() const { return yuyv_ ? vr::CVS_FORMAT_YUYV16 : vr::CVS_FORMAT_RGBX32; }
    int Bpp() const { return yuyv_ ? 2 : 4; }
    int FrameBytes() const { return kEyeW * 2 * kEyeH * Bpp(); }
    uint8_t* Acquire(vr::PropertyContainerHandle_t* block);
    void Submit(vr::PropertyContainerHandle_t block, int64_t capture_ticks);
    int64_t Now() const;
    double Focal() const;

    CameraCal cal_[kCams]{};
    double distance_ = 1.5, ipd_ = 0.063;
    vr::PropertyContainerHandle_t queue_ = 0;
    uint64_t h_size_ = 0, h_seq_ = 0, h_mono_ = 0, h_ticks_ = 0, h_rate_ = 0, h_elapsed_ = 0;
    std::atomic<bool> active_{false}, paused_{false};
    std::atomic<vr::ICameraVideoSinkCallback*> sink_{nullptr};
    int64_t freq_ = 1, start_ticks_ = 0, last_capture_ = 0;
    uint64_t seq_ = 0;
    std::mutex push_m_;
    int lut_factor_[kCams]{};
    double lut_zoom_ = 0;
    int raw_w_[kCams]{};
    std::vector<Tap> lut_[2];  // 2 taps per eye pixel
    std::vector<Overlap> overlaps_;
    double gain_[kCams] = {1, 1, 1, 1};
    uint8_t tone_[kCams][256]{};
    int frames_ = 0;
    bool yuyv_ = true;
    std::atomic<bool> closing_{false};
};
