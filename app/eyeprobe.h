// --probe-eyes <report> [minutes]: what SteamVR's own eye tracking gives a program beside the game, written next to
// Bigscreen's shared gaze. OpenVR SDK 2.15.6 added IVRSystem::GetEyeTrackedFoveationCenter (IVRSystem_026's slot 35):
// each eye's foveation centre in NDC, from whatever headset feeds SteamVR's eye tracking. If it gives the gaze, it
// could serve every such headset without VRCFaceTracking. A diagnostic: reading only, nothing is sent or changed.
#pragma once

#include <string>

namespace app {

// Waits for SteamVR (as a background app, which never starts it), then reads 20 times a second while it runs and
// appends a line a second to the report: SteamVR's answer, Bigscreen's gaze in the same NDC (VRCFTMemmapData, or
// VRUPSCALE_GAZE_MAP's block), their difference, and which eye tracking programs run. Stops after the minutes given
// (default 120) or once <report>.stop exists. Returns 0.
int EyeProbe(const std::wstring &report, int minutes);

} // namespace app
