#pragma once
// the quest's guardian as steamvr's chaperone. the headset keeps its boundary relative to a saved
// anchor in its own tracking space ("world"); virtual desktop hands steamvr poses in another space.
// matching the headset's pose in both while it's held still gives the link between them.

#include <cstdint>
#include <string>
#include <vector>

namespace guardian {

struct Vec3 {
    double x = 0, y = 0, z = 0;
};
struct Quat {
    double x = 0, y = 0, z = 0, w = 1;
};
struct Pose {
    Vec3 p;
    Quat q;
};

// what the guardian service reports (dumpsys activity service com.oculus.guardian)
struct State {
    bool ok = false;
    Pose head;              // in the headset's world
    Pose stage;             // play area centre on the floor, facing along it
    double size_x = 0, size_z = 0;  // play area rectangle, meters
    std::string uuid;       // the boundary in use
    uint64_t timestamp = 0; // changes when it's redrawn
    Pose anchor;            // where the boundary's points are measured from (gravity aligned)
};
State ParseDump(const std::string& dump);

// the boundary's outline from guardian_info.json (needs root to read), in anchor space
std::vector<Vec3> ParseOutline(const std::string& json, const std::string& uuid);

// steamvr space from the headset's world: a turn about the vertical, then a shift
struct Link {
    double yaw = 0;  // radians
    Vec3 t;
};
// from the head's pose in both spaces. false if they don't differ by just a turn about the vertical
bool LinkFromHead(const Pose& world_head, const double raw[3][4], Link* out);
// averages two links, weighted (for smoothing several samples)
Link Blend(const Link& a, const Link& b, double weight_b);

// the chaperone json steamvr takes from a driver. the outline can be empty (no root), then the
// play area rectangle is used as the boundary.
std::string ChaperoneJson(const State& s, const std::vector<Vec3>& outline_anchor, const Link& link, uint64_t universe);

}  // namespace guardian
