// The VRCFaceTracking relay ([eyes] relay): for headsets whose eye tracking reaches vrUPscale only through
// VRCFaceTracking. VRCFaceTracking sends its OSC to the app (its OSC out port set to [eyes] relayPort) instead of
// VRChat; the app passes every packet on to VRChat (127.0.0.1:[eyes] relayTo) as it came, and takes the eyes from them
// into the DLL's mapping (control_shared.h, VuGazeShare). Loopback only; nothing else is sent anywhere, and nothing
// in VRCFaceTracking or VRChat is changed. VRChat gets VRCFaceTracking's face tracking only while this runs.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>

struct VuGazeSample;

namespace app {

constexpr int kRelayPort = 9010;     // where VRCFaceTracking sends ([eyes] relayPort)
constexpr int kRelayToPort = 9000;   // VRChat's OSC input ([eyes] relayTo)

struct RelayStatus {
    bool on = false;                 // the switch
    bool listening = false;          // the port is the app's
    int port = kRelayPort, to = kRelayToPort;
    float packetsPerSec = 0;         // passed on to VRChat
    float eyesPerSec = 0;            // gaze samples taken from them
    bool shared = false;             // the DLL's mapping is open (SteamVR runs with the upscaler)
    std::wstring error;              // why it isn't listening
};

void RelayStart();                                // the thread (at startup); it listens while the switch is on
void RelayConfigure(bool on, int port, int to);   // the settings ([eyes] relay, relayPort, relayTo)
void RelayStop();
RelayStatus RelayGetStatus();
int RelaySelfTest(std::wstring &report);          // failures

// The plain part: VRCFaceTracking's OSC into a gaze sample. VRCFaceTracking sends a value only when it changes, and
// the eyes in one of two ways, by the avatar: VRChat's own eye tracking addresses (/tracking/eye/LeftRightPitchYaw
// and EyesClosedAmount) for an avatar without eye parameters, else the avatar's own (v2/EyeLeftX and the like,
// matched by the end of the address, as VRCFaceTracking matches them). Its gaze is in tangents (x right, y up).
struct OscEyes {
    enum { kLx, kLy, kRx, kRy, kCx, kCy, kClosedL, kClosedR, kClosedC, kFields };
    float v[2][kFields] = {};        // [0] VRChat's eye tracking addresses, [1] avatar parameters; closed: 0 open .. 1
    double at[2][kFields];           // when each came (seconds; < 0: never)
    double dirAt[2] = { -1, -1 };    // each kind's newest direction
    OscEyes();
};
bool OscEyesFeed(OscEyes &e, const uint8_t *p, size_t n, double now);   // a packet (message or bundle); true if it held eyes
bool OscEyesSample(const OscEyes &e, double now, VuGazeSample &out);    // the sample now (no timestamp); false: no direction

} // namespace app
