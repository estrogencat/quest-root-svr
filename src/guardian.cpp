#include "guardian.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace guardian {
namespace {

constexpr double kWallHeight = 2.43;  // like steamvr's own

// numbers in s from `from`, up to `max` of them, stopping at the first '}' or once max are read
std::vector<double> Numbers(const std::string& s, size_t from, size_t max) {
    std::vector<double> out;
    const char* p = s.c_str() + from;
    const char* end = s.c_str() + s.size();
    while (p < end && out.size() < max && *p != '}') {
        if (*p == '-' || *p == '.' || (*p >= '0' && *p <= '9')) {
            char* next = nullptr;
            double d = strtod(p, &next);
            if (next == p) {
                p++;
                continue;
            }
            out.push_back(d);
            p = next;
        } else {
            p++;
        }
    }
    return out;
}

// "Rotation": [x, y, z, w] and "Translation": [x, y, z] inside the block starting at key
bool BlockPose(const std::string& s, const char* key, Pose* out, size_t* block_at = nullptr) {
    size_t at = s.find(key);
    if (at == std::string::npos) return false;
    size_t r = s.find("\"Rotation\"", at), t = s.find("\"Translation\"", at);
    if (r == std::string::npos || t == std::string::npos) return false;
    auto q = Numbers(s, r + 10, 4), p = Numbers(s, t + 13, 3);
    if (q.size() < 4 || p.size() < 3) return false;
    out->q = {q[0], q[1], q[2], q[3]};
    out->p = {p[0], p[1], p[2]};
    if (block_at) *block_at = at;
    return true;
}

Vec3 Rotate(const Quat& q, const Vec3& v) {
    double tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z), tz = 2 * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

Vec3 Apply(const Pose& pose, const Vec3& v) {
    Vec3 r = Rotate(pose.q, v);
    return {r.x + pose.p.x, r.y + pose.p.y, r.z + pose.p.z};
}

Vec3 Apply(const Link& l, const Vec3& v) {
    double c = std::cos(l.yaw), s = std::sin(l.yaw);
    return {c * v.x + s * v.z + l.t.x, v.y + l.t.y, -s * v.x + c * v.z + l.t.z};
}

struct P2 {
    double x, z;
};

bool Inside(const std::vector<P2>& poly, double x, double z) {
    bool in = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const P2 &a = poly[i], &b = poly[j];
        if ((a.z > z) != (b.z > z) && x < (b.x - a.x) * (z - a.z) / (b.z - a.z) + a.x) in = !in;
    }
    return in;
}

// the biggest rectangle centred on the origin and lined up with the axes that stays inside
// (steamvr's play area is always one of those, around the standing origin)
bool FitsRect(const std::vector<P2>& poly, double hw, double hd) {
    const double step = 0.1;
    for (double x = -hw; x <= hw + 1e-9; x += std::max(step, hw / 50))
        if (!Inside(poly, x, -hd) || !Inside(poly, x, hd)) return false;
    for (double z = -hd; z <= hd + 1e-9; z += std::max(step, hd / 50))
        if (!Inside(poly, -hw, z) || !Inside(poly, hw, z)) return false;
    // nothing of the outline poking in
    for (const P2& p : poly)
        if (std::fabs(p.x) < hw && std::fabs(p.z) < hd) return false;
    return true;
}

void PlayArea(const std::vector<P2>& poly, double* w, double* d) {
    *w = *d = 0;
    if (poly.size() < 3 || !Inside(poly, 0, 0)) return;
    double best = 0;
    for (double aspect = 0.25; aspect <= 4.0; aspect *= 1.1) {
        double lo = 0, hi = 20;
        for (int i = 0; i < 24; i++) {
            double mid = (lo + hi) / 2;
            (FitsRect(poly, mid * aspect / 2, mid / 2) ? lo : hi) = mid;
        }
        double area = lo * aspect * lo;
        if (area > best) best = area, *w = lo * aspect, *d = lo;
    }
}

}  // namespace

State ParseDump(const std::string& s) {
    State st;
    if (!BlockPose(s, "\"HeadPose\"", &st.head)) return st;
    if (!BlockPose(s, "\"runtime_stage_space\"", &st.stage)) return st;
    size_t req = s.find("\"requested_stage_space\"");
    size_t size = req == std::string::npos ? std::string::npos : s.find("\"Size\"", req);
    if (size != std::string::npos) {
        auto v = Numbers(s, size + 6, 2);
        if (v.size() == 2) st.size_x = v[0], st.size_z = v[1];
    }

    // the boundary in use, and where it's anchored
    size_t u = s.find("\"active_safety_bound_uuid\"");
    if (u == std::string::npos) return st;
    size_t q1 = s.find('"', s.find(':', u) + 1), q2 = s.find('"', q1 + 1);
    if (q1 == std::string::npos || q2 == std::string::npos) return st;
    st.uuid = s.substr(q1 + 1, q2 - q1 - 1);
    size_t g = s.find("uuid = " + st.uuid);
    if (g == std::string::npos) return st;
    size_t ts = s.find("timestamp = ", g);
    if (ts != std::string::npos) st.timestamp = strtoull(s.c_str() + ts + 12, nullptr, 10);
    size_t a = s.find("worldFromGravityAlignedAnchor = ", g);
    if (a == std::string::npos) return st;
    auto v = Numbers(s, a + 32, 7);
    if (v.size() < 7) return st;
    st.anchor.p = {v[0], v[1], v[2]};
    st.anchor.q = {v[3], v[4], v[5], v[6]};
    st.ok = st.size_x > 0 && st.size_z > 0;
    return st;
}

std::vector<Vec3> ParseOutline(const std::string& json, const std::string& uuid) {
    std::vector<Vec3> out;
    size_t at = json.find("\"" + uuid + "\"");
    if (at == std::string::npos) return out;
    // the entry's start: the '{' before its uuid
    size_t start = json.rfind('{', at);
    size_t mesh = json.find("\"meshData\"", start);
    if (mesh == std::string::npos) return out;
    size_t open = json.find('[', mesh), close = json.find(']', open);
    if (open == std::string::npos || close == std::string::npos) return out;
    auto v = Numbers(json.substr(open + 1, close - open - 1), 0, 300000);
    for (size_t i = 0; i + 2 < v.size(); i += 3) out.push_back({v[i], v[i + 1], v[i + 2]});
    return out;
}

bool LinkFromHead(const Pose& world_head, const double raw[3][4], Link* out) {
    // rotation from world to raw: raw_rot * world_rot^-1. columns of world_rot from the quaternion
    Vec3 wx = Rotate(world_head.q, {1, 0, 0}), wy = Rotate(world_head.q, {0, 1, 0}), wz = Rotate(world_head.q, {0, 0, 1});
    double W[3][3] = {{wx.x, wy.x, wz.x}, {wx.y, wy.y, wz.y}, {wx.z, wy.z, wz.z}};
    double M[3][3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            M[r][c] = 0;
            for (int k = 0; k < 3; k++) M[r][c] += raw[r][k] * W[c][k];  // raw * W^T
        }
    // both spaces have up as +y, so this should be a pure turn about it
    if (M[1][1] < 0.995) return false;
    out->yaw = std::atan2(M[0][2], M[0][0]);
    Vec3 turned = Apply(Link{out->yaw, {}}, world_head.p);
    out->t = {raw[0][3] - turned.x, raw[1][3] - turned.y, raw[2][3] - turned.z};
    return true;
}

Link Blend(const Link& a, const Link& b, double wb) {
    double dy = std::remainder(b.yaw - a.yaw, 2 * 3.14159265358979);
    return {a.yaw + dy * wb,
            {a.t.x + (b.t.x - a.t.x) * wb, a.t.y + (b.t.y - a.t.y) * wb, a.t.z + (b.t.z - a.t.z) * wb}};
}

std::string ChaperoneJson(const State& s, const std::vector<Vec3>& outline_anchor, const Link& link, uint64_t universe) {
    // the boundary in steamvr's space, on the floor
    std::vector<Vec3> pts;
    if (!outline_anchor.empty()) {
        Vec3 last{1e9, 0, 1e9};
        for (const Vec3& a : outline_anchor) {
            Vec3 p = Apply(link, Apply(s.anchor, a));
            if (std::hypot(p.x - last.x, p.z - last.z) < 0.15) continue;  // no need for every 4 cm
            pts.push_back(p);
            last = p;
        }
    } else {
        // no outline: the play area rectangle itself
        double hx = s.size_x / 2, hz = s.size_z / 2;
        for (Vec3 c : {Vec3{-hx, 0, -hz}, Vec3{hx, 0, -hz}, Vec3{hx, 0, hz}, Vec3{-hx, 0, hz}})
            pts.push_back(Apply(link, Apply(s.stage, c)));
    }
    if (pts.size() < 3) return "";
    double floor = 0;
    for (const Vec3& p : pts) floor += p.y;
    floor /= pts.size();

    std::vector<P2> poly;
    for (const Vec3& p : pts) poly.push_back({p.x, p.z});
    double w, d;
    PlayArea(poly, &w, &d);
    if (w < 0.5 || d < 0.5) w = d = 1;  // standing outside it, or a tiny space

    std::string j = "{\"jsonid\":\"chaperone_info\",\"universes\":[{\"collision_bounds\":[";
    char b[256];
    for (size_t i = 0; i < pts.size(); i++) {
        const Vec3 &a = pts[i], &c = pts[(i + 1) % pts.size()];
        snprintf(b, sizeof b, "%s[[%.4f,%.4f,%.4f],[%.4f,%.4f,%.4f],[%.4f,%.4f,%.4f],[%.4f,%.4f,%.4f]]", i ? "," : "", a.x,
                 floor, a.z, a.x, floor + kWallHeight, a.z, c.x, floor + kWallHeight, c.z, c.x, floor, c.z);
        j += b;
    }
    snprintf(b, sizeof b,
             "],\"play_area\":[%.3f,%.3f],\"standing\":{\"translation\":[0,0,0],\"yaw\":0},\"universeID\":%llu}],"
             "\"version\":5}",
             w, d, (unsigned long long)universe);
    j += b;
    return j;
}

}  // namespace guardian
