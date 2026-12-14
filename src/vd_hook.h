#pragma once

// virtual desktop's headset doesn't offer a camera, so this wraps its GetComponent to hand steamvr
// ours instead. it patches one entry in virtual desktop's class table, in memory only.
#include "hand_model.h"

#include <string>

namespace vdhook {

// finds virtual desktop's headset class and wraps it. safe to call again; true once it's in place.
bool Install();

// steamvr asks a headset for its camera once, as it's added. this catches the headset being added
// (by the oculus driver, wrapped by virtual desktop) so the wrap is in place before that happens.
void WatchDeviceAdded();

// what to give steamvr when it asks the headset for a camera (null for nothing)
void SetCamera(void* camera_component);

// models to give virtual desktop's hand devices (HANDL, HANDR) as they start, empty for vd's own.
// steamvr only links a model's moving parts to input when a device starts, so setting it later
// shows the model but not its moving fingers.
void SetHandModels(const std::string& left, const std::string& right);

// apply changes to hands that are already active
void RefreshHandModels();

// reads the finger pose virtual desktop sends for its hand devices and gives each of those devices
// a two-axis input per hand model part (/input/hand_thumb1 ... /input/hand_little3), worked out
// so the model's parts follow the hand (see handmodel::PoseInputs)
void WatchHandInput(const handmodel::Rig rigs[2]);

// puts the tables back, before this driver is unloaded
void Uninstall();

}  // namespace vdhook
