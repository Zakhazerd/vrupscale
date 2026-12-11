// Shared-memory control channel between the DLL (inside vrcompositor.exe) and the control app
// (vrupscale.exe). Plain C layout, shared verbatim by both sides; bump kVuLayout on any change.
//
// The DLL creates the mapping and publishes its status about four times a second; the app writes
// settings and commands. Each direction is a seqlock: the writer makes the sequence odd, writes,
// then makes it even again; a reader retries until it sees the same even value before and after.
#pragma once

#include <stdint.h>

#define VU_CONTROL_NAME L"Local\\vrupscale.control.v1"
// Appended to the channel's name: an auto-reset event the DLL sets for every new capture (VuCapture).
#define VU_CAPTURE_EVENT_SUFFIX L".capture"

enum : uint32_t { kVuMagic = 0x31505556u /* "VUP1" */, kVuLayout = 7, kVuMaxTex = 16, kVuMaxStreams = 6,
                  kVuMaxExclude = 16, kVuEvents = 8 };

enum : int32_t { kVuModeTemporal = 0, kVuModeFsr = 1, kVuModeBilinear = 2 };
// kVuCmdResolutionChanging (since 0.5.0; an older DLL ignores it): the app is changing the game's
// render resolution (SteamVR's resolution) right now, so the DLL looks for the new picture size
// quickly for a few seconds. Sent as the change starts and again when SteamVR took it.
enum : uint32_t { kVuCmdNone = 0, kVuCmdResetHistory = 1, kVuCmdReloadIni = 2, kVuCmdCalibrateGaze = 3,
                  kVuCmdResolutionChanging = 4 };
// Gaze calibration (VuGazeInfo.calState)
enum : int32_t { kVuCalIdle = 0, kVuCalRunning = 1, kVuCalDone = 2, kVuCalFailed = 3 };

// Scaling presets, after DLSS's: the output size per axis relative to the size the game renders.
// Native (1x) processes the eye textures at their own size (temporal anti-aliasing, or FSR 1's
// sharpening). The factor itself is what both sides store, so a factor between presets (from a
// hand edit) works too. (Ultra Performance, 3x, was dropped in 0.4.7: SteamVR's per-game slider
// does not go as low as the 11% it needs.)
enum : int32_t { kVuScaleCount = 5, kVuScaleDefault = 1 };
static const float kVuScaleFactor[kVuScaleCount] = { 1.00f, 1.30f, 1.50f, 1.72f, 2.00f };
static const char *const kVuScaleName[kVuScaleCount] = { "Native", "Ultra Quality", "Quality", "Balanced", "Performance" };

// The preset a factor is (factors are kept to 0.01), or -1.
static inline int VuScalePreset(float f)
{
    for (int i = 0; i < kVuScaleCount; ++i) {
        const float d = f - kVuScaleFactor[i];
        if (d > -0.005f && d < 0.005f) return i;
    }
    return -1;
}

// The preset after this factor, wrapping from the last to the first; a factor between presets
// goes to the next larger one.
static inline int VuScaleNext(float f)
{
    const int i = VuScalePreset(f);
    if (i >= 0) return (i + 1) % kVuScaleCount;
    for (int k = 0; k < kVuScaleCount; ++k)
        if (kVuScaleFactor[k] > f) return k;
    return 0;
}

// The preset before this factor (no wrap; -1 below the first); a factor between presets goes to
// the next smaller one.
static inline int VuScalePrev(float f)
{
    const int i = VuScalePreset(f);
    if (i >= 0) return i - 1;
    for (int k = kVuScaleCount - 1; k >= 0; --k)
        if (kVuScaleFactor[k] < f) return k;
    return -1;
}

// The calibration's vertical part as versions up to 0.6.7 stored it ([eyes] offsetY), made to fit
// today's reading of the projection. Those versions took SteamVR's raw "top" (the negative tangent)
// for the picture's top edge, which put every gaze point, the calibration cross among them, where
// the gaze lower by top + bottom (in tangents, per eye) belongs; a calibration taken against that
// cross holds the error. One offset serves both eyes, so the error's mean over the two comes off
// (for a Bigscreen Beyond 2e about -0.39: an offset of -0.4755 becomes -0.084). An eye reported
// with top > bottom was read right then, and an unknown projection (all 0) had no error.
// proj: l, r, t, b of the left eye, then the right (VuSettings.eyeProj).
static inline float VuOffsetYFromOld(float oldOffsetY, const float *proj)
{
    float err = 0.0f;
    for (int e = 0; e < 2; ++e) {
        const float t = proj[e * 4 + 2], b = proj[e * 4 + 3];
        if (t < b) err += 0.5f * (t + b);
    }
    return oldOffsetY - err;
}

#pragma pack(push, 4)

typedef struct VuSettings {
    int32_t enabled;
    int32_t mode;                 // kVuMode*
    float upscaleFactor;          // per axis
    int32_t unused0;              // was the fixed output height (removed in 0.4.4)
    float sharpness;              // 0..1 (0 = RCAS off)
    int32_t tint;
    int32_t hotkeys;
    float maxWeight;              // [temporal]
    float localTrust;
    float residualTol;
    float clipGamma;
    int32_t maxStreams;
    int32_t requireShared;        // [match]
    int32_t minWidth, minHeight;
    float minAspect, maxAspect;
    int32_t excludeCount;
    uint32_t exclude[kVuMaxExclude];   // (width << 16) | height
    float temporalArea;           // [temporal] centre part with history, fraction of width and height
    int32_t fastHistory;          // 1 = Catmull-Rom history resampling (cheaper); 0 = Lanczos-3 (since 0.4.4; zero
                                  // from an older app means the default)
    int32_t bilinearEdges;        // outside temporalArea: 1 = bilinear, 0 = Catmull-Rom (since 0.4.6)
    int32_t gazeFollow;           // [eyes] 1 = the temporal area follows the gaze (eye tracking, since 0.4.8)
    int32_t gazeShow;             // 1 = draw a ring where vrupscale thinks you look
    float gazeOffset[2];          // calibration: subtracted from the gaze direction's tangents (x right, y up); since
                                  // layout 6 for the projection read the right way up (VuOffsetYFromOld)
    float eyeProj[8];             // each eye's projection as SteamVR reports it (tangents left, right, top, bottom;
                                  // left eye, then right); all 0 = not known yet
    float gazeArea;               // the area while Follow gaze is on (since 0.6.1; 0 from an older app = the default)
    float sharpArea;              // [upscale] the part RCAS sharpens, at least the area (since 0.6.4; 0 = the default) ...
    float gazeSharpArea;          // ... and while Follow gaze is on
    int32_t fxaa;                 // [upscale] FXAA: 0 off, 1 before the upscale, 2 after it (since 0.6.7; 0 from an
                                  // older app = off). The app's switch sends 0 or 2 since 0.7.0.
    int32_t translate;            // [translate] 1 = the DLL hands the app pictures of where the user looks (VuCapture),
                                  // which the app reads text from and translates (layout 5)
    int32_t fsrFlow;              // [temporal] opticalFlow: 1 = FSR 3's optical flow (an experiment, since 0.7.0; 0 from
                                  // an older app = the default flow)
    int32_t depthWarp;            // [temporal] depthWarp: 1 = a frame shown again is moved by the eye's movement since it
                                  // was rendered, by its depth in alpha (an experiment, since 0.7.0; 0 from an older app = off)
    float eyeYaw[2];              // [eyes] cant: each eye's picture turned in the head (SteamVR's eye-to-head transform;
                                  // radians, + to the right), for screens angled in the headset (since 0.7.0; 0 from an
                                  // older app = straight ahead)
    int32_t reserved[7];
} VuSettings;

typedef struct VuTexInfo {
    uint32_t w, h, slices, format;    // DXGI_FORMAT
    uint32_t outW, outH;              // when upscaled
    int32_t upscaled;                 // 1 = upscaled, 0 = left alone
    uint32_t lastSeenTick;            // GetTickCount() of the last bind the DLL saw
    char reason[72];                  // why it was left alone
    int32_t eye;                      // one of the textures an eye's frames rotate through (the game's swapchain)
    uint32_t contentW, contentH;      // the part the game renders into, when less than the texture (else 0)
    uint32_t contentOutW, contentOutH;   // ... and its upscaled size
} VuTexInfo;

typedef struct VuStreamInfo {
    uint32_t id, w, h, outW, outH, textures;
    float runsPerSec;                 // temporal updates per second (one per new app frame)
} VuStreamInfo;

typedef struct VuGazeInfo {
    int32_t source;                   // 0 none, 1 Bigscreen's block (its eye tracking client's VRCFT output, or Faballonia),
                                      // 2 the gaze the app relays from VRCFaceTracking, 3 SteamVR's own eye tracking, which
                                      // the app passes on (both through VuGazeShare; since 0.7.0)
    int32_t live;                     // valid samples arriving now
    float rate;                       // samples per second
    float x, y;                       // latest gaze direction, tangents (x right, y up), before calibration
    int32_t following;                // the temporal area is following it right now
    int32_t calState;                 // kVuCal*
    float calProgress;                // 0..1 while running
    char calMessage[96];
} VuGazeInfo;

typedef struct VuStatus {
    uint32_t pid;
    uint32_t tick;                    // GetTickCount() when published
    char version[16];
    int32_t hooksInstalled;
    int32_t commandLists;             // the compositor records into deferred contexts
    uint32_t upscalesTotal;
    float upscalesPerSec;
    float gpuMs;                      // average GPU time per batch of upscale work; < 0 = not measured
    float gpuMsPerSec;                // GPU time spent upscaling per second of wall time; < 0 = not measured
    int32_t eyePools;                 // eyes seen (textures drawn into a per-eye viewport)
    int32_t mixedEyes;                // of those, eyes upscaled spatially because their textures are on different histories
    uint32_t appliedSeq;              // last settings sequence applied
    uint32_t texCount;
    VuTexInfo tex[kVuMaxTex];
    uint32_t streamCount;
    VuStreamInfo streams[kVuMaxStreams];
    VuSettings current;               // what the DLL is running with right now
    uint32_t eventCount;              // total events ever (the last kVuEvents are in the ring)
    char events[kVuEvents][160];      // ring: index = n % kVuEvents
    wchar_t iniPath[260];
    wchar_t logPath[260];
    VuGazeInfo gaze;
} VuStatus;

// What the user sees, for the app's translation (Translate on): a few times a second the DLL copies a
// part of each eye's picture, as the compositor is about to show it (after the upscale), into a
// texture of its own that the app opens by its shared handle (ID3D11Device::OpenSharedResource on the
// same adapter) and reads. A GPU copy only: the DLL never reads pixels back. The part is centred on
// the gaze while eye tracking is live, else on straight ahead. The copy is queued when the capture is
// published and runs with the compositor's frame, so a reader waits a frame or two (kVuCaptureSettleMs)
// before it copies the texture, and checks afterwards that `round` is still the same.
//
// Which game frame a picture shows, for the pose its texts are placed with (app/trcore.h, FramePoses): the
// DLL counts each eye's game frames (`shown`, `shownUs`), by which the app finds SteamVR's record of the
// frame; and where the DLL can read SteamVR's own record of the frame at the draw the picture is taken at
// (src/compositor.cpp), the picture carries the eye's pose itself (`pose`; layout 7).
enum : uint32_t { kVuCaptureSettleMs = 30 };
typedef struct VuCaptureEye {
    uint64_t handle;                  // the shared texture; 0 = none
    uint32_t w, h;                    // its size: the part copied
    uint32_t format;                  // its DXGI_FORMAT (the bytes are as the compositor reads them: 8- and
                                      // 10-bit formats display-encoded, float formats linear)
    uint32_t cropX, cropY;            // where that part is in the texture the compositor shows
    uint32_t picX, picY, picW, picH;  // the eye's whole picture in that texture
    int32_t side;                     // 0 left eye, 1 right, -1 not known
    uint32_t shown;                   // counts the game frames the compositor has shown for this eye (the texture
                                      // drawn for it changing); 0: not counted
    uint32_t poseFrame;               // with poseValid: SteamVR's id of the game frame the picture shows
    float pose[12];                   // ... and the eye's pose the game rendered that frame with: the compositor's
                                      // tracking space from the eye (rows of 4, as HmdMatrix34_t)
    uint32_t poseValid;               // 1: the DLL read them from the compositor at this picture's draw
    uint32_t reserved;
} VuCaptureEye;

typedef struct VuCapture {
    uint32_t round;                   // counts captures (0: none yet)
    uint32_t eyes;                    // bit i: eye[i] was taken in this round (both, from the same frame, or one)
    int64_t qpc;                      // QueryPerformanceCounter when it was taken
    int32_t gazeLive;                 // centred on the gaze (else straight ahead)
    int32_t shownUs;                  // how long the frame it shows had been on show when it was taken, microseconds
                                      // + 1 (of the eye it started with); 0: not known
    VuCaptureEye eye[2];              // [0] the left eye (or the only one known), [1] the right
} VuCapture;

// SteamVR's head poses for [temporal] headModel=pose: the pose of the head each game frame was rendered with,
// as IVRCompositor::GetFrameTiming reports it, which the DLL turns into each eye's turn between the last two game
// frames. A mapping of its own beside the channel (the channel's name + VU_POSES_SUFFIX), which the DLL creates and
// the app writes (a seqlock, like the channel's): neither side's channel layout changes, and an app or a DLL from
// before it leaves it alone (since 0.7.0).
#define VU_POSES_SUFFIX L".poses"
enum : uint32_t { kVuPosesMagic = 0x53505556u /* "VUPS" */, kVuPoseRing = 8 };
typedef struct VuPose {
    uint32_t frame;                   // SteamVR's frame index when the game frame with this pose was first shown
    uint32_t reserved;
    int64_t qpc;                      // QueryPerformanceCounter when the app saw it
    float head[12];                   // the head's pose the game rendered that frame with (HmdMatrix34_t, standing space)
} VuPose;
typedef struct VuPoseShare {
    uint32_t magic, size;             // set by the DLL
    volatile uint32_t wanted;         // set by the DLL: 1 while it uses the poses (headModel=pose), so the app sends them
    volatile int32_t seq;             // the app's seqlock over what follows
    uint32_t count;                   // poses written so far (one per game frame); the last kVuPoseRing are in the ring
                                      // (index = n % kVuPoseRing)
    volatile uint32_t paused;         // set by the DLL (since 2026-12-03; 0 before, and from a DLL of before): 1 while the
                                      // compositor's own poses serve every run ([temporal] poseSource), so that the app
                                      // need not ask SteamVR for its records; it keeps its connection, and asks again as
                                      // soon as this is 0. An app of before asks all the same. Not under the seqlock.
    float eyeToHead[2][12];           // each eye's pose in the head (IVRSystem::GetEyeToHeadTransform; left, right)
    VuPose ring[kVuPoseRing];
} VuPoseShare;

// The gaze the app hands the DLL, for headsets other than the Beyond, from two places: the VRCFaceTracking relay
// ([eyes] relay, app/relay.cpp: VRCFaceTracking sends its OSC to the app, which passes every packet on to VRChat
// unchanged and takes the eyes from it), and SteamVR's own eye tracking ([eyes] steamvr, app/vrgaze.cpp: each eye's
// foveation centre, for headsets whose drivers feed it), the relay's first. A mapping of its own beside the channel (the
// channel's name + VU_GAZE_SUFFIX), which the DLL creates and the app writes (a seqlock), holding the newest sample in
// the layout of Bigscreen's SharedGazeData (gaze.cpp's BeyondGaze), so that one reader serves all. The DLL takes it
// while Bigscreen's own block has no valid sample (since 0.7.0). Not Bigscreen's block itself: VRCFaceTracking's
// Bigscreen module reads that one, and would hand the relayed gaze back to VRCFaceTracking.
#define VU_GAZE_SUFFIX L".gaze"
enum : uint32_t { kVuGazeMagic = 0x5A475556u /* "VUGZ" */ };
enum : uint32_t { kVuGazeFromRelay = 0, kVuGazeFromSteamVR = 1 };   // VuGazeSample::origin
typedef struct VuGazeSample {         // SharedGazeData's layout
    float lx, ly, lz, rx, ry, rz, cx, cy, cz;   // gaze directions: left, right, combined (x right, y up, z forward);
                                      // 0 0 0 where not known
    float confidence;
    int64_t timestamp;                // GetTickCount64() when written (ms): the DLL takes no sample older than half a second
    int32_t valid;
    float leftClosed, rightClosed;    // 0 open .. 1 closed
    uint32_t origin;                  // kVuGazeFrom*: who in the app wrote it (in SharedGazeData's tail padding: 64 bytes,
                                      // as this header packs to 4)
} VuGazeSample;
typedef struct VuGazeShare {
    uint32_t magic, size;             // set by the DLL
    volatile int32_t seq;             // the app's seqlock over the sample
    volatile uint32_t wanted;         // set by the DLL, not under the seqlock: GetTickCount() (| 1) when it last looked for
                                      // the app's gaze, which it does while Bigscreen's block has no live sample; 0 while
                                      // that block has one. The app asks SteamVR only while this is under a second old.
    VuGazeSample sample;
} VuGazeShare;

typedef struct VuShared {
    uint32_t magic, layout, size, reserved0;
    volatile int32_t statusSeq;
    VuStatus status;
    volatile int32_t settingsSeq;
    VuSettings settings;
    volatile int32_t commandSeq;
    uint32_t command;
    volatile int32_t captureSeq;
    VuCapture capture;
    volatile uint32_t captureAck;     // written by the app: the last round it took. While the app takes none,
                                      // the DLL captures only now and then.
} VuShared;

#pragma pack(pop)
