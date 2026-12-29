#pragma once
// the passthrough picture work (noise reduction, distances, drawing each eye's view) lives in its
// own dll (passthrough_nr.dll, next to the driver), so it can be swapped while steamvr runs: the
// driver notices a newer file and loads it.

#include <cstdint>

#include "../fisheye.h"

constexpr int kNrApi = 5;

struct NrCamera {
    const uint8_t* in;  // this frame's picture
    uint8_t* out;       // the cleaned one goes here, same size
    int factor;         // picture is 640/factor x 480/factor
    CameraCal cal;
};

struct NrFrame {
    NrCamera cams[4];
    int count;
    double taken;             // seconds, by the pc's clock: when they showed up on the headset
    // where the headset was at a moment in the last second (world from head)
    bool (*head_at)(double when, double head[3][4]);
    int strength;             // 0 (off) to 100
    double head_gap;          // seconds between the headset's real positions lately, 0 if unknown
};

// one picture to draw: both eyes side by side, as seen from where the head is in `head`
struct NrView {
    double head[3][4];
    double ipd;
    double focal;  // pixels per radian from the middle, like a fisheye photo
    int eye_w, eye_h;
    bool yuyv;     // or rgbx
    uint8_t* out;
};

extern "C" {
typedef int (*NrApiFn)();
typedef void* (*NrCreateFn)(void (*log)(const char* msg));
typedef void (*NrProcessFn)(void* nr, const NrFrame* frame);
// draws from the newest processed frame; false if there's nothing to draw yet. fine to call from
// another thread while nr_process runs.
typedef bool (*NrRenderFn)(void* nr, const NrView* view);
typedef void (*NrDestroyFn)(void* nr);
}
