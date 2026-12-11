// SteamVR's own eye tracking for the DLL ([eyes] steamvr, on unless set to 0): for headsets whose drivers feed SteamVR's
// eye tracking (OpenVR SDK 2.15.6's IVRSystem::GetEyeTrackedFoveationCenter, IVRSystem_026's slot 35). While the DLL
// looks for the app's gaze (Bigscreen's block has no live sample: VuGazeShare::wanted), a thread asks SteamVR for each
// eye's foveation centre every 5 ms, over the lasting connection, and writes each new one into the DLL's mapping as a
// gaze sample (gazeshare.h), unless the VRCFaceTracking relay has written one in the last half second: the relay's
// comes first. Nothing is asked while the DLL doesn't look.
#pragma once

#include <string>

struct VuGazeSample;

namespace app {

struct VrGazeStatus {
    bool on = true;              // [eyes] steamvr
    bool asking = false;         // the DLL looks for the app's gaze, and SteamVR is asked
    bool offered = false;        // this SteamVR has the call (IVRSystem_026)
    float answersPerSec = 0;     // SteamVR said it had the gaze
    float samplesPerSec = 0;     // new ones written into the DLL's mapping
};

void VrGazeStart();              // the thread (idle until the DLL looks for the app's gaze)
void VrGazeConfigure(bool on);   // [eyes] steamvr
void VrGazeStop();
bool VrGazeWantsLink();          // it needs the lasting connection to SteamVR now
VrGazeStatus VrGazeGetStatus();
int VrGazeSelfTest(std::wstring &report);   // failures

// The plain part: each eye's foveation centre (SteamVR's NDC: x right, y up, -1..1 across the eye's projection) through
// its raw projection (l, r, t, b per eye, as GetProjectionRaw gives them) and its turn in the head (radians, + to the
// right, as [eyes] cant) into a gaze sample in the head's frame: each eye's direction and their mean (x right, y up,
// z forward). False if either isn't usable.
bool VrGazeToSample(const float ndc[2][2], const float proj[8], const float yaw[2], VuGazeSample &out);

} // namespace app
