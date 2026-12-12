#pragma once

#include <string>

// guesses the headset's ip from virtual desktop's streaming connection.
// empty if virtual desktop isn't running or nothing is connected.
std::string FindHeadsetIpFromVirtualDesktop();
