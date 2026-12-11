// The DLL's mapping for the gaze the app hands it (control_shared.h, VuGazeShare: the channel's name + .gaze), which the
// DLL makes when SteamVR starts the compositor. Two writers share it: the VRCFaceTracking relay (relay.cpp) and SteamVR's
// own eye tracking (vrgaze.cpp). Each sample is written whole under the mapping's seqlock, one writer at a time.
#pragma once

#include <stdint.h>

struct VuGazeSample;

namespace app {

// Writes one sample, with its timestamp and origin (kVuGazeFrom*) set here; false if the DLL's mapping isn't there.
bool GazeShareWrite(const VuGazeSample &s, uint32_t origin);
// The DLL looks for the app's gaze now (VuGazeShare::wanted, under a second old): Bigscreen's block has no live sample.
bool GazeShareWanted();
bool GazeShareOpen();                                      // the mapping is open (looked for once a second at most)
unsigned long long GazeShareLastWrite(uint32_t origin);   // GetTickCount64() of that origin's last sample; 0: none yet
void GazeShareClose();                                     // (looked for again at the next use: the self-tests' channels)

} // namespace app
