#include "hand_model.h"

#include "util.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace handmodel {
namespace {

struct V3 {
    double x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// a rotation and a shift
struct Mat {
    double m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    V3 t;
    V3 Rot(V3 v) const {
        return {m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z, m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z,
                m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z};
    }
    V3 operator()(V3 v) const { return Rot(v) + t; }
    V3 Col(int c) const { return {m[0][c], m[1][c], m[2][c]}; }
};

Mat FromPose(const double q[4], V3 t) {
    double x = q[0], y = q[1], z = q[2], w = q[3];
    Mat r;
    double v[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                      {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                      {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    memcpy(r.m, v, sizeof v);
    r.t = t;
    return r;
}

Mat Inverse(const Mat& a) {
    Mat r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r.m[i][j] = a.m[j][i];
    r.t = r.Rot(a.t) * -1;
    return r;
}

Mat Mul(const Mat& a, const Mat& b) {
    Mat r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    r.t = a(b.t);
    return r;
}

// turning by angle (radians) about an axis through point p
Mat RotAbout(V3 p, V3 u, double a) {
    double c = std::cos(a), s = std::sin(a), k = 1 - c;
    Mat r;
    double v[3][3] = {{c + u.x * u.x * k, u.x * u.y * k - u.z * s, u.x * u.z * k + u.y * s},
                      {u.y * u.x * k + u.z * s, c + u.y * u.y * k, u.y * u.z * k - u.x * s},
                      {u.z * u.x * k - u.y * s, u.z * u.y * k + u.x * s, c + u.z * u.z * k}};
    memcpy(r.m, v, sizeof v);
    r.t = p - r.Rot(p);
    return r;
}

// solves a 3x3 system (cramer's rule); false if it has no single answer
bool Solve3(const double a[3][3], const double b[3], double out[3]) {
    auto det = [](const double m[3][3]) {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
               m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    };
    double d = det(a);
    if (std::fabs(d) < 1e-15) return false;
    for (int c = 0; c < 3; c++) {
        double m[3][3];
        memcpy(m, a, sizeof m);
        for (int r = 0; r < 3; r++) m[r][c] = b[r];
        out[c] = det(m) / d;
    }
    return true;
}

constexpr double kPi = 3.14159265358979323846;

// where vd's hand device sits relative to the openxr wrist, measured on a quest 2 (both hands
// agreed to a few millimetres and mirror each other)
const double kLeftOffset[3] = {-0.0432, 0.0097, 0.1314};
const double kLeftRot[4] = {-0.2380, 0.2399, 0.6654, 0.6656};
const double kRightOffset[3] = {0.0432, 0.0097, 0.1314};
const double kRightRot[4] = {-0.2380, -0.2399, -0.6654, 0.6656};


V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 Unit(V3 a) {
    double l = std::sqrt(Dot(a, a));
    return l > 1e-12 ? a * (1 / l) : a;
}

double SignedAngle(V3 a, V3 b, V3 n) {
    a = a - n * Dot(a, n);
    b = b - n * Dot(b, n);
    return std::atan2(Dot(n, Cross(a, b)), Dot(a, b));
}


FILE* Open(const std::wstring& path, const wchar_t* mode) {
    FILE* f = nullptr;
    return _wfopen_s(&f, path.c_str(), mode) == 0 ? f : nullptr;
}

bool ReadFile(const std::wstring& path, std::vector<uint8_t>* out) {
    FILE* f = Open(path, L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out->resize(n > 0 ? n : 0);
    bool ok = n > 0 && fread(out->data(), 1, n, f) == (size_t)n;
    fclose(f);
    return ok;
}

uint32_t Crc(const uint8_t* p, size_t n, uint32_t c = 0xffffffff) {
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320 & (0 - (c & 1)));
    }
    return c;
}

void Be32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back((uint8_t)(x >> s));
}

void Chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    Be32(png, (uint32_t)data.size());
    std::vector<uint8_t> body(type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    png.insert(png.end(), body.begin(), body.end());
    Be32(png, Crc(body.data(), body.size()) ^ 0xffffffff);
}

// a small plain-colour texture, stored without compression so no zlib is needed
bool WritePng(const std::wstring& path, uint8_t r, uint8_t g, uint8_t b) {
    const int w = 16, h = 16;
    std::vector<uint8_t> raw;
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        for (int x = 0; x < w; x++) raw.insert(raw.end(), {r, g, b});
    }
    std::vector<uint8_t> z = {0x78, 0x01, 0x01, (uint8_t)raw.size(), (uint8_t)(raw.size() >> 8),
                              (uint8_t)~raw.size(), (uint8_t)(~raw.size() >> 8)};
    z.insert(z.end(), raw.begin(), raw.end());
    uint32_t a = 1, bsum = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        bsum = (bsum + a) % 65521;
    }
    Be32(z, (bsum << 16) | a);
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<uint8_t> ihdr;
    Be32(ihdr, w);
    Be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    Chunk(png, "IHDR", ihdr);
    Chunk(png, "IDAT", z);
    Chunk(png, "IEND", {});
    FILE* f = Open(path, L"wb");
    if (!f) return false;
    bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
    fclose(f);
    return ok;
}

struct Mesh {
    std::vector<V3> pos, nrm;
    std::vector<double> uv;
    std::vector<int> tris;  // 3 per triangle
};

bool WriteObj(const std::wstring& path, const char* model, const Mesh& m, const std::vector<int>& tris) {
    FILE* f = Open(path, L"w");
    if (!f) return false;
    std::map<int, int> remap;
    std::vector<int> used;
    for (int v : tris)
        if (remap.emplace(v, (int)used.size() + 1).second) used.push_back(v);
    fprintf(f, "mtllib %s.mtl\nusemtl hand\n", model);
    for (int v : used) fprintf(f, "v %.5f %.5f %.5f\n", m.pos[v].x, m.pos[v].y, m.pos[v].z);
    for (int v : used) fprintf(f, "vn %.5f %.5f %.5f\n", m.nrm[v].x, m.nrm[v].y, m.nrm[v].z);
    for (int v : used) fprintf(f, "vt %.5f %.5f\n", m.uv[v * 2], 1.0 - m.uv[v * 2 + 1]);
    for (size_t i = 0; i + 2 < tris.size(); i += 3) {
        int a = remap[tris[i]], b = remap[tris[i + 1]], c = remap[tris[i + 2]];
        fprintf(f, "f %d/%d/%d %d/%d/%d %d/%d/%d\n", a, a, a, b, b, b, c, c, c);
    }
    bool ok = !ferror(f);
    fclose(f);
    return ok;
}

// --- the rig: joints, axes and how each part moves ---

const char* kPartNames[kParts] = {"thumb1", "thumb2", "thumb3", "index1", "index2", "index3", "middle1", "middle2",
                                  "middle3", "ring1", "ring2", "ring3", "little1", "little2", "little3"};
// each finger's three moving joints (openxr numbering, knuckle outwards); the tip is last + 1
const int kFingerJoints[5][3] = {{2, 3, 4}, {7, 8, 9}, {12, 13, 14}, {17, 18, 19}, {22, 23, 24}};
// how far a part's input reaches each way, in degrees (x = 1 or y = 1)
constexpr double kRange = 300;

V3 Row(const double v[3]) { return {v[0], v[1], v[2]}; }
void Put(V3 v, double out[3]) {
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}
double AngleOf(V3 a, V3 b) { return std::acos(std::fmax(-1.0, std::fmin(1.0, Dot(Unit(a), Unit(b))))); }

// the axis a finger curls about: across it and the back of the hand, signed so a positive turn
// moves it toward the palm
V3 CurlAxis(V3 d0, V3 n) { return Unit(Cross(n, d0)); }

// the back of the hand's direction, signed by the thumb tip always being on the palm side
V3 BackNormal(const V3* p) {
    V3 n = Unit(Cross(p[7] - p[1], p[22] - p[1]));
    V3 knuckles = (p[7] + p[12] + p[17] + p[22]) * 0.25;
    return Dot(n, p[5] - knuckles) > 0 ? n * -1 : n;
}

// a hand's palm as a frame: from the wrist toward the middle knuckle, and across from the ring
// knuckle to the index one. those bones barely move, so two hands' palms can be lined up with it
Mat PalmFrame(const V3* p) {
    V3 y = Unit(p[12] - p[1]);
    V3 x = p[7] - p[17];
    x = Unit(x - y * Dot(x, y));
    V3 z = Cross(x, y);
    Mat m;
    V3 cols[3] = {x, y, z};
    for (int c = 0; c < 3; c++) {
        m.m[0][c] = cols[c].x;
        m.m[1][c] = cols[c].y;
        m.m[2][c] = cols[c].z;
    }
    return m;
}

// the smallest turn about point p that points direction a along b. if they're opposite, it turns
// about the fallback axis
Mat MinTurn(V3 p, V3 a, V3 b, V3 fallback) {
    a = Unit(a);
    b = Unit(b);
    V3 c = Cross(a, b);
    double s = std::sqrt(Dot(c, c)), co = Dot(a, b);
    if (s < 1e-9) return co > 0 ? Mat{} : RotAbout(p, fallback, kPi);
    return RotAbout(p, c * (1 / s), std::atan2(s, co));
}

// where each part of the rig really goes for a set of joint angles (as changes from rest)
void Chain(const Rig& rig, const double delta[5][4], Mat out[kParts]) {
    V3 n = Row(rig.back);
    for (int f = 0; f < 5; f++) {
        const int* j = kFingerJoints[f];
        V3 u = Row(rig.curl[f]);
        Mat base;
        if (f == 0) {
            V3 j2 = Row(rig.joint[j[0]]);
            base = Mul(RotAbout(j2, n, delta[0][0]), RotAbout(j2, Row(rig.lift), delta[0][1]));
            out[0] = base;
            out[1] = Mul(base, RotAbout(Row(rig.joint[j[1]]), u, delta[0][2]));
            out[2] = Mul(out[1], RotAbout(Row(rig.joint[j[2]]), u, delta[0][3]));
        } else {
            V3 j1 = Row(rig.joint[j[0]]);
            // a positive sideways angle leans toward the curl axis, which is a positive turn about n
            out[f * 3] = Mul(RotAbout(j1, n, delta[f][0]), RotAbout(j1, u, delta[f][1]));
            out[f * 3 + 1] = Mul(out[f * 3], RotAbout(Row(rig.joint[j[1]]), u, delta[f][2]));
            out[f * 3 + 2] = Mul(out[f * 3 + 1], RotAbout(Row(rig.joint[j[2]]), u, delta[f][3]));
        }
    }
}

// how far a part has curled in all, from its joint angles: roughly its main turn
double CurlSoFar(const double delta[5][4], int part) {
    int f = part / 3, k = part % 3;
    if (f == 0) return k == 0 ? delta[0][1] : delta[0][2] + (k == 2 ? delta[0][3] : 0);
    double c = 0;
    for (int i = 0; i <= k; i++) c += delta[f][1 + i];
    return c;
}

// where each part of the rig goes to match a pose: every bone of the model points the way the same
// bone does in the pose, keeping the model's own bone lengths and knuckles. the pose's palm is
// lined up with the model's first, so it can come in any frame. bent gets each part's curl so far
void Follow(const Rig& rig, const V3* pose, Mat chain[kParts], double bent[kParts]) {
    V3 joint[26];
    for (int j = 0; j < 26; j++) joint[j] = Row(rig.joint[j]);
    Mat line_up = Mul(PalmFrame(joint), Inverse(PalmFrame(pose)));
    for (int f = 0; f < 5; f++) {
        const int* j = kFingerJoints[f];
        int ends[4] = {j[0], j[1], j[2], j[2] + 1};
        Mat moved;
        double curl = 0;
        for (int k = 0; k < 3; k++) {
            V3 from = moved.Rot(joint[ends[k + 1]] - joint[ends[k]]);
            V3 to = line_up.Rot(pose[ends[k + 1]] - pose[ends[k]]);
            V3 axis = moved.Rot(f == 0 && k == 0 ? Row(rig.lift) : Row(rig.curl[f]));
            double step = SignedAngle(from, to, axis);
            moved = Mul(MinTurn(moved(joint[ends[k]]), from, to, axis), moved);
            chain[f * 3 + k] = moved;
            if (f == 0 && k == 0) {
                bent[0] = step;
            } else {
                curl += step;
                bent[f * 3 + k] = curl;
            }
        }
    }
}

// the points that say where a part is: its two ends, and one off to the side so it can't twist
void PartPoints(const Rig& rig, int part, V3 out[3]) {
    int f = part / 3, k = part % 3;
    V3 a = Row(rig.joint[kFingerJoints[f][k]]);
    V3 b = Row(rig.joint[k == 2 ? kFingerJoints[f][2] + 1 : kFingerJoints[f][k + 1]]);
    out[0] = a;
    out[1] = b;
    out[2] = (a + b) * 0.5 + Row(rig.back) * 0.01;
}

Mat FrameOf(const Rig& rig, int part) {
    Mat m;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) m.m[r][c] = rig.frame[part][r][c];
    return m;
}

// a part's turn for inputs (a about the frame's z, then b about its x), as steamvr does it
Mat PartMotion(const Rig& rig, int part, double a, double b) {
    Mat f = FrameOf(rig, part);
    Mat r = Mul(Mul(f, Mul(RotAbout({}, {0, 0, 1}, a), RotAbout({}, {1, 0, 0}, b))), Inverse(f));
    V3 c = Row(rig.center[part]);
    r.t = c - r.Rot(c);
    return r;
}

// the inputs whose turn is closest to a wanted rotation (ignoring where it is). b_near picks which
// full turn b lands in, since a finger can curl past 180 degrees
void ClosestTurn(const Rig& rig, int part, const Mat& want, double* a, double* b, double b_near) {
    Mat f = FrameOf(rig, part);
    Mat q = Mul(Mul(Inverse(f), want), f);
    *a = std::atan2(q.m[1][0], q.m[0][0]);
    *b = std::atan2(q.m[2][1], q.m[2][2]);
    while (*b - b_near > kPi) *b -= 2 * kPi;
    while (*b - b_near < -kPi) *b += 2 * kPi;
}

// solves n unknowns from the normal equations (gaussian elimination); false if it can't
bool SolveN(double* m, double* v, int n) {
    for (int c = 0; c < n; c++) {
        int best = c;
        for (int r = c + 1; r < n; r++)
            if (std::fabs(m[r * n + c]) > std::fabs(m[best * n + c])) best = r;
        if (std::fabs(m[best * n + c]) < 1e-14) return false;
        for (int k = 0; k < n; k++) std::swap(m[c * n + k], m[best * n + k]);
        std::swap(v[c], v[best]);
        for (int r = 0; r < n; r++) {
            if (r == c) continue;
            double f = m[r * n + c] / m[c * n + c];
            for (int k = 0; k < n; k++) m[r * n + k] -= f * m[c * n + k];
            v[r] -= f * v[c];
        }
    }
    for (int c = 0; c < n; c++) v[c] /= m[c * n + c];
    return true;
}

// picks a finger's six inputs (two per part). a part can only turn about its fixed point, so it
// can't always sit exactly where the real bone is; the finger looks broken if its parts come apart,
// so the joints where they meet count most, then where each part really is
void SolveFinger(const Rig& rig, int f, const Mat* chain, const double bent[3], double a[3], double b[3]) {
    V3 pts[3][3], goal[3][3];
    for (int k = 0; k < 3; k++) {
        int part = f * 3 + k;
        PartPoints(rig, part, pts[k]);
        for (int i = 0; i < 3; i++) goal[k][i] = chain[part](pts[k][i]);
        ClosestTurn(rig, part, chain[part], &a[k], &b[k], bent[k]);
    }
    const double kJoin = 3, kTrue = 0.5;
    const int kRes = 3 * 3 * 3 + 2 * 3;
    auto residuals = [&](const double v[6], double r[kRes]) {
        Mat m[3];
        for (int k = 0; k < 3; k++) m[k] = PartMotion(rig, f * 3 + k, v[k * 2], v[k * 2 + 1]);
        int n = 0;
        for (int k = 0; k < 3; k++)
            for (int i = 0; i < 3; i++) {
                V3 d = (m[k](pts[k][i]) - goal[k][i]) * kTrue;
                r[n++] = d.x;
                r[n++] = d.y;
                r[n++] = d.z;
            }
        for (int k = 0; k < 2; k++) {
            V3 joint = pts[k][1];  // this part's far end is the next part's bent end
            V3 d = (m[k](joint) - m[k + 1](joint)) * kJoin;
            r[n++] = d.x;
            r[n++] = d.y;
            r[n++] = d.z;
        }
    };
    double v[6] = {a[0], b[0], a[1], b[1], a[2], b[2]};
    for (int it = 0; it < 8; it++) {
        double r[kRes], rj[kRes], jac[6][kRes], h = 1e-4;
        residuals(v, r);
        for (int j = 0; j < 6; j++) {
            double w[6];
            memcpy(w, v, sizeof w);
            w[j] += h;
            residuals(w, rj);
            for (int i = 0; i < kRes; i++) jac[j][i] = (rj[i] - r[i]) / h;
        }
        double jtj[36] = {}, jtr[6] = {};
        for (int x = 0; x < 6; x++) {
            for (int y = 0; y < 6; y++)
                for (int i = 0; i < kRes; i++) jtj[x * 6 + y] += jac[x][i] * jac[y][i];
            for (int i = 0; i < kRes; i++) jtr[x] += jac[x][i] * r[i];
            jtj[x * 7] += 1e-7;  // a touch of damping keeps it steady
        }
        if (!SolveN(jtj, jtr, 6)) break;
        double step = 0;
        for (int j = 0; j < 6; j++) {
            v[j] -= jtr[j];
            step += std::fabs(jtr[j]);
        }
        if (step < 1e-6) break;
    }
    for (int k = 0; k < 3; k++) {
        a[k] = v[k * 2];
        b[k] = v[k * 2 + 1];
    }
}

// a part's fixed point: fitted so its turns follow the real bone over many hand poses
V3 FitCenter(Rig& rig, int part) {
    double ata[3][3] = {}, atb[3] = {};
    auto add_row = [&](const double row[3], double rhs, double w) {
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) ata[i][j] += w * row[i] * row[j];
            atb[i] += w * row[i] * rhs;
        }
    };
    // the range of joint angles hands move through, in degrees from rest
    const double lo[5][4] = {{-30, -20, 0, 0}, {-20, 0, 0, 0}, {-20, 0, 0, 0}, {-20, 0, 0, 0}, {-20, 0, 0, 0}};
    const double hi[5][4] = {{30, 50, 50, 80}, {20, 90, 100, 70}, {20, 90, 100, 70}, {20, 90, 100, 70}, {20, 90, 100, 70}};
    uint32_t seed = 12345 + part;
    auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) / double(1 << 24);
    };
    V3 pts[3];
    PartPoints(rig, part, pts);
    for (int s = 0; s < 400; s++) {
        double delta[5][4];
        for (int f = 0; f < 5; f++)
            for (int k = 0; k < 4; k++) delta[f][k] = (lo[f][k] + (hi[f][k] - lo[f][k]) * rnd()) * kPi / 180;
        // real fingers bend their end joint along with the middle one (about two thirds as much)
        for (int f = 1; f < 5; f++) delta[f][3] = delta[f][2] * (0.55 + 0.25 * rnd());
        Mat chain[kParts];
        Chain(rig, delta, chain);
        double a, b;
        ClosestTurn(rig, part, chain[part], &a, &b, CurlSoFar(delta, part));
        Mat r = PartMotion(rig, part, a, b);
        for (V3 p : pts) {
            V3 rhs = chain[part](p) - r.Rot(p);  // (I - R) c = real(p) - R p
            double rr[3] = {rhs.x, rhs.y, rhs.z};
            for (int row = 0; row < 3; row++) {
                double coef[3] = {(row == 0) - r.m[row][0], (row == 1) - r.m[row][1], (row == 2) - r.m[row][2]};
                add_row(coef, rr[row], 1);
            }
        }
    }
    V3 j = pts[0];
    double ex[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, jj[3] = {j.x, j.y, j.z};
    for (int i = 0; i < 3; i++) add_row(ex[i], jj[i], 1e-6);
    double c[3];
    if (!Solve3(ata, atb, c)) return j;
    return {c[0], c[1], c[2]};
}

struct MeshFile {
    std::vector<uint8_t> b;
    uint32_t nv = 0, ni = 0, nj = 0;
    const float *pos, *nrm, *uv, *bind, *blend_w;
    const int16_t *idx, *blend_idx;
};

bool ReadMesh(const std::wstring& path, MeshFile* m, std::string* why) {
    if (!ReadFile(path, &m->b) || m->b.size() < 12) {
        *why = "the hand shape from the headset is missing";
        return false;
    }
    memcpy(&m->nv, &m->b[0], 4);
    memcpy(&m->ni, &m->b[4], 4);
    memcpy(&m->nj, &m->b[8], 4);
    size_t need = 12 + (size_t)m->nv * 32 + (size_t)m->ni * 2 + (size_t)m->nj * 32 + (size_t)m->nv * 24;
    if (!m->nv || !m->ni || m->nj < 26 || m->b.size() < need) {
        *why = "the hand shape from the headset looks wrong";
        return false;
    }
    m->pos = (const float*)&m->b[12];
    m->nrm = m->pos + m->nv * 3;
    m->uv = m->nrm + m->nv * 3;
    m->idx = (const int16_t*)(m->uv + m->nv * 2);
    m->bind = (const float*)((const uint8_t*)m->idx + (size_t)m->ni * 2);
    m->blend_idx = (const int16_t*)((const uint8_t*)(m->bind + m->nj * 7) + (size_t)m->nj * 4);
    m->blend_w = (const float*)(m->blend_idx + m->nv * 4);
    return true;
}

// mesh space -> wrist (joint 1's rest pose) -> vd's device
Mat MeshToDevice(const MeshFile& m, int hand) {
    const float* p = m.bind + 7;
    double q[4] = {p[0], p[1], p[2], p[3]};
    Mat wrist = FromPose(q, {p[4], p[5], p[6]});
    const double* off = hand ? kRightOffset : kLeftOffset;
    const double* rot = hand ? kRightRot : kLeftRot;
    return Mul(FromPose(rot, {off[0], off[1], off[2]}), Inverse(wrist));
}

void MakeRig(const MeshFile& m, int hand, Rig* rig) {
    Mat to = MeshToDevice(m, hand);
    V3 p[26];
    Mat jm[26];
    for (int j = 0; j < 26; j++) {
        const float* b = m.bind + j * 7;
        double q[4] = {b[0], b[1], b[2], b[3]};
        jm[j] = Mul(to, FromPose(q, {b[4], b[5], b[6]}));
        p[j] = jm[j].t;
        Put(p[j], rig->joint[j]);
    }
    V3 n = BackNormal(p);
    Put(n, rig->back);
    for (int f = 0; f < 5; f++) {
        // curl axis: fingers across their bone and the back of the hand; the thumb its knuckle's x
        // axis. signed so curling moves the tip toward the palm
        V3 u;
        if (f > 0) {
            int meta = kFingerJoints[f][0] - 1;
            u = CurlAxis(p[meta + 1] - p[meta], n);
        } else {
            u = jm[kFingerJoints[0][1]].Col(0);
            if (Dot(RotAbout(p[3], u, 0.35)(p[5]) - p[5], n) > 0) u = u * -1;
        }
        Put(u, rig->curl[f]);
    }
    Put(Unit(Cross(Unit(p[3] - p[2]), n * -1)), rig->lift);
    // each part's frame: x is its main turn, z the other one
    for (int part = 0; part < kParts; part++) {
        int f = part / 3;
        V3 x = f == 0 && part == 0 ? Row(rig->lift) : Row(rig->curl[f]);
        V3 z = f == 0 && part > 0 ? Row(rig->lift) : n;
        z = Unit(z - x * Dot(z, x));
        V3 y = Cross(z, x);
        V3 cols[3] = {x, y, z};
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) rig->frame[part][r][c] = c == 0 ? (&cols[0].x)[r] : c == 1 ? (&cols[1].x)[r] : (&cols[2].x)[r];
    }
    for (int part = 0; part < kParts; part++) Put(FitCenter(*rig, part), rig->center[part]);
}

bool BuildOne(const std::wstring& mesh_path, const std::wstring& dir, const char* name, int hand, std::string* why) {
    MeshFile mf;
    if (!ReadMesh(mesh_path, &mf, why)) return false;
    Rig rig;
    MakeRig(mf, hand, &rig);
    Mat to = MeshToDevice(mf, hand);
    Mesh mesh;
    for (uint32_t i = 0; i < mf.nv; i++) {
        mesh.pos.push_back(to({mf.pos[i * 3], mf.pos[i * 3 + 1], mf.pos[i * 3 + 2]}));
        mesh.nrm.push_back(to.Rot({mf.nrm[i * 3], mf.nrm[i * 3 + 1], mf.nrm[i * 3 + 2]}));
        mesh.uv.push_back(mf.uv[i * 2]);
        mesh.uv.push_back(mf.uv[i * 2 + 1]);
    }

    // each point goes with the joint it follows most (tips with the last bone); triangles across
    // a joint go into every part they touch, so neighbouring parts overlap there and don't tear
    std::map<int, int> part_of_joint;  // joint -> part + 1, 0 = palm
    for (int f = 0; f < 5; f++) {
        for (int k = 0; k < 3; k++) part_of_joint[kFingerJoints[f][k]] = f * 3 + k + 1;
        part_of_joint[kFingerJoints[f][2] + 1] = f * 3 + 3;
    }
    std::vector<int> vpart(mf.nv, 0);
    for (uint32_t i = 0; i < mf.nv; i++) {
        int best = 0;
        for (int k = 1; k < 4; k++)
            if (mf.blend_w[i * 4 + k] > mf.blend_w[i * 4 + best]) best = k;
        auto it = part_of_joint.find(mf.blend_idx[i * 4 + best]);
        vpart[i] = it == part_of_joint.end() ? 0 : it->second;
    }
    std::map<int, std::vector<int>> part_tris;
    for (uint32_t i = 0; i + 2 < mf.ni; i += 3) {
        int parts[3] = {vpart[mf.idx[i]], vpart[mf.idx[i + 1]], vpart[mf.idx[i + 2]]};
        for (int n = 0; n < 3; n++) {
            if ((n > 0 && parts[n] == parts[0]) || (n > 1 && parts[n] == parts[1])) continue;
            for (int k = 0; k < 3; k++) part_tris[parts[n]].push_back(mf.idx[i + k]);
        }
    }

    std::wstring folder = dir + L"\\" + Widen(name);
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    std::wstring base = folder + L"\\" + Widen(name);
    const char* kReadOnly = "couldn't write the hand models next to the add-on (is its folder read-only?)";
    std::vector<int> all(mf.idx, mf.idx + mf.ni);
    std::string palm = std::string(name) + "_palm.obj";
    if (!WriteObj(base + L".obj", name, mesh, all) || !WriteObj(folder + L"\\" + Widen(palm), name, mesh, part_tris[0])) {
        *why = kReadOnly;
        return false;
    }
    std::string json = "{\n \"components\": {\n  \"palm\": {\"filename\": \"" + palm + "\"}";
    for (int part = 0; part < kParts; part++) {
        char file[96], entry[700];
        snprintf(file, sizeof file, "%s_%s.obj", name, kPartNames[part]);
        if (!WriteObj(folder + L"\\" + Widen(file), name, mesh, part_tris[part + 1])) {
            *why = kReadOnly;
            return false;
        }
        // steamvr turns a joystick part's frame by x, then y, then z about fixed axes; then the
        // input's x turns it about the frame's z and its y about the frame's x (y first)
        const auto& fm = rig.frame[part];
        double rx = std::atan2(fm[2][1], fm[2][2]) * 180 / kPi;
        double ry = std::asin(std::fmax(-1.0, std::fmin(1.0, -fm[2][0]))) * 180 / kPi;
        double rz = std::atan2(fm[1][0], fm[0][0]) * 180 / kPi;
        const double* c = rig.center[part];
        snprintf(entry, sizeof entry,
                 ",\n  \"%s\": {\"filename\": \"%s\", \"motion\": {\"type\": \"joystick\", \"controller_axis\": 0, "
                 "\"component_path\": \"/input/hand_%s\", \"center\": [%.5f, %.5f, %.5f], "
                 "\"rotate_xyz\": [%.4f, %.4f, %.4f], \"joystick_rotation_x\": [%.1f, %.1f], "
                 "\"joystick_rotation_y\": [%.1f, %.1f]}}",
                 kPartNames[part], file, kPartNames[part], c[0], c[1], c[2], rx, ry, rz, -kRange, kRange, -kRange, kRange);
        json += entry;
    }
    json += "\n }\n}\n";
    FILE* jf = Open(base + L".json", L"w");
    FILE* mtl = Open(base + L".mtl", L"w");
    bool ok = jf && mtl;
    if (jf) {
        fputs(json.c_str(), jf);
        fclose(jf);
    }
    if (mtl) {
        fprintf(mtl, "newmtl hand\nKa 1 1 1\nKd 1 1 1\nmap_Kd %s.png\n", name);
        fclose(mtl);
    }
    ok = ok && WritePng(base + L".png", 205, 208, 215);
    if (!ok) *why = kReadOnly;
    return ok;
}

}  // namespace

const char* PartName(int part) { return part >= 0 && part < kParts ? kPartNames[part] : ""; }

bool Build(const std::wstring& mesh_dir, const std::wstring& rendermodels_dir, std::string* why) {
    return BuildOne(mesh_dir + L"\\handmesh_1.bin", rendermodels_dir, kLeft, 0, why) &&
           BuildOne(mesh_dir + L"\\handmesh_2.bin", rendermodels_dir, kRight, 1, why);
}

// models from an older version (other inputs) get made again
bool Exist(const std::wstring& rendermodels_dir) {
    for (const char* n : {kLeft, kRight}) {
        std::vector<uint8_t> json;
        if (!ReadFile(rendermodels_dir + L"\\" + Widen(n) + L"\\" + Widen(n) + L".json", &json)) return false;
        if (std::string(json.begin(), json.end()).find("/input/hand_thumb1") == std::string::npos) return false;
    }
    return true;
}

bool LoadRigs(const std::wstring& mesh_dir, Rig out[2]) {
    for (int h = 0; h < 2; h++) {
        MeshFile mf;
        std::string why;
        if (!ReadMesh(mesh_dir + (h ? L"\\handmesh_2.bin" : L"\\handmesh_1.bin"), &mf, &why)) return false;
        MakeRig(mf, h, &out[h]);
    }
    return true;
}

void PoseInputs(const Rig& rig, const float bones[26][3], float x[kParts], float y[kParts]) {
    V3 p[26];
    for (int b = 0; b < 26; b++) p[b] = {bones[b][0], bones[b][1], bones[b][2]};
    Mat chain[kParts];
    double bent[kParts];
    Follow(rig, p, chain, bent);
    double r = kRange * kPi / 180;
    for (int f = 0; f < 5; f++) {
        double a[3], b[3];
        SolveFinger(rig, f, chain, bent + f * 3, a, b);
        for (int k = 0; k < 3; k++) {
            x[f * 3 + k] = (float)std::fmax(-1.0, std::fmin(1.0, a[k] / r));
            y[f * 3 + k] = (float)std::fmax(-1.0, std::fmin(1.0, b[k] / r));
        }
    }
}

void PoseFromAngles(const Rig& rig, const double delta_deg[5][4], float bones[26][3]) {
    double delta[5][4];
    for (int f = 0; f < 5; f++)
        for (int k = 0; k < 4; k++) delta[f][k] = delta_deg[f][k] * kPi / 180;
    Mat chain[kParts];
    Chain(rig, delta, chain);
    V3 p[26];
    for (int b = 0; b < 26; b++) p[b] = Row(rig.joint[b]);
    for (int f = 0; f < 5; f++) {
        const int* j = kFingerJoints[f];
        // each joint moves with the bone before it; the first one stays
        p[j[1]] = chain[f * 3](p[j[1]]);
        p[j[2]] = chain[f * 3 + 1](Row(rig.joint[j[2]]));
        p[j[2] + 1] = chain[f * 3 + 2](Row(rig.joint[j[2] + 1]));
    }
    for (int b = 0; b < 26; b++) {
        bones[b][0] = (float)p[b].x;
        bones[b][1] = (float)p[b].y;
        bones[b][2] = (float)p[b].z;
    }
}

}  // namespace handmodel
