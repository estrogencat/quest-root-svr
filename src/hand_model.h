#pragma once

#include <string>

// turns meta's hand mesh (saved from the headset by Adb::GrabHandMesh) into steamvr models for
// virtual desktop's hand devices, lined up with where vd puts those devices, with fingers that
// follow the hand's real pose
namespace handmodel {

constexpr char kLeft[] = "quest_hand_left";
constexpr char kRight[] = "quest_hand_right";

// the model's moving parts: three bones per finger, thumb first, then index, middle, ring, little.
// each has a two-axis input, /input/hand_<name> (x and y, -1..1).
constexpr int kParts = 15;
const char* PartName(int part);

// reads handmesh_1.bin and handmesh_2.bin from mesh_dir and writes both models into
// rendermodels_dir. *why says what went wrong.
bool Build(const std::wstring& mesh_dir, const std::wstring& rendermodels_dir, std::string* why);

// both models are there, and from this version
bool Exist(const std::wstring& rendermodels_dir);

// one hand's joints and moving parts, as the model was built
struct Rig {
    double joint[26][3];      // openxr hand joints, on vd's hand device
    double back[3];           // the back of the hand's direction
    double curl[5][3];        // each finger's curl axis (signed so curling goes toward the palm)
    double lift[3];           // the thumb's swing-toward-the-palm axis
    double center[kParts][3]; // each part turns about this point...
    double frame[kParts][3][3];  // ...by x about this frame's z, then y about its x (columns are axes)
};
// reads both hands' rigs (left, right) from the saved hand shape
bool LoadRigs(const std::wstring& mesh_dir, Rig out[2]);

// turns a hand pose into the model's inputs. bones are steamvr's hand skeleton positions in any one
// frame (bones 0-25, which line up with openxr's joints). each bone of the model is pointed the way
// the pose's bone points, then each part's two angles are picked to land it there.
void PoseInputs(const Rig& rig, const float bones[26][3], float x[kParts], float y[kParts]);

// for testing: the skeleton positions of the rig's hand with its joints turned from rest by these
// angles in degrees. thumb: sideways, toward the palm, then its two joints. fingers: sideways, then
// the knuckle, middle and end joints
void PoseFromAngles(const Rig& rig, const double delta_deg[5][4], float bones[26][3]);

}  // namespace handmodel
