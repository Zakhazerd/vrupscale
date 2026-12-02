// SteamVR's head poses for the DLL ([temporal] headModel=pose; control_shared.h, VuPoseShare). While the DLL asks
// for them, a thread of the app reads, every 2 ms or so, the pose of the head that the game rendered its newest frame
// with (IVRCompositor::GetFrameTiming, through the lasting connection to SteamVR) and writes each new one, with the
// eyes' poses in the head, into the DLL's mapping. The DLL turns the last two into each eye's turn between frames.
// Nothing is sent anywhere else, and nothing is loaded into the game.
#pragma once

#include <string>

namespace app {

void PoseFeedStart();       // the thread (at startup)
void PoseFeedStop();
bool PoseFeedWantsLink();   // the DLL asks for poses: the link thread keeps the lasting connection open
int PoseFeedSelfTest(std::wstring &report);   // against OpenVR's stand-in (VRUPSCALE_TEST_OPENVR); failures

} // namespace app
