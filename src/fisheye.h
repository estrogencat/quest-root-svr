#pragma once
// one camera from the headset's factory calibration, and its lens model. shared by the driver and
// the noise reduction module.

#include <cmath>

// meta's device frame: x right, y up, z back. camera frame: x right, y down, z forward (opencv).
struct CameraCal {
    double rot[3][3];  // device from camera
    double pos[3];     // meters
    double f, cx, cy;  // pixels, 640x480 image
    double k[6];       // fisheye62 radial terms
    double p[2];       // and its two tangential ones
};

constexpr double kLensMaxAngle = 80 * 3.14159265358979 / 180;

// where a direction in a camera's own frame lands in its 640x480 image (fisheye62)
inline bool Lens(const CameraCal& c, double x, double y, double z, double* u, double* v, double* angle = nullptr) {
    double r = std::sqrt(x * x + y * y);
    double th = std::atan2(r, z);
    if (angle) *angle = th;
    if (th >= kLensMaxAngle) return false;
    double th2 = th * th, poly = 1, pw = th2;
    for (int i = 0; i < 6; i++) {
        poly += c.k[i] * pw;
        pw *= th2;
    }
    double s = r > 1e-9 ? th * poly / r : 1;
    double xr = x * s, yr = y * s, rd2 = xr * xr + yr * yr;
    double xd = xr + (2 * xr * xr + rd2) * c.p[0] + 2 * xr * yr * c.p[1];
    double yd = yr + 2 * xr * yr * c.p[0] + (2 * yr * yr + rd2) * c.p[1];
    *u = c.f * xd + c.cx;
    *v = c.f * yd + c.cy;
    return true;
}
