// SteamVR's head poses for the DLL (poses.h).
#include "poses.h"
#include "core.h"
#include "vrlink.h"
#include "../src/control_shared.h"

#include <windows.h>
#include <math.h>
#include <stddef.h>
#include <string.h>
#include <algorithm>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace app {

namespace {

// OpenVR's C interface, by slot (openvr_capi.h): IVRCompositor_029 10 GetFrameTiming, IVRSystem_026 5 GetEyeToHeadTransform
struct RawM34 { float m[3][4]; };
struct RawPose {   // TrackedDevicePose_t
    RawM34 m;
    float velocity[3], angular[3];
    int32_t result;
    bool valid, connected;
};
static_assert(sizeof(RawPose) == 80, "TrackedDevicePose_t");
struct FrameTiming {   // Compositor_FrameTiming
    uint32_t size, frameIndex, numFramePresents, numMisPresented, numDroppedFrames, reprojectionFlags;
    double systemTimeInSeconds;
    float preSubmitGpuMs, postSubmitGpuMs, totalRenderGpuMs, compositorRenderGpuMs, compositorRenderCpuMs, compositorIdleCpuMs;
    float clientFrameIntervalMs, presentCallCpuMs, waitForPresentCpuMs, submitFrameMs;
    float waitGetPosesCalledMs, newPosesReadyMs, newFrameReadyMs, compositorUpdateStartMs, compositorUpdateEndMs, compositorRenderStartMs;
    RawPose hmdPose;   // the pose the game rendered this frame with
    uint32_t numVSyncsReadyForUse, numVSyncsToFirstView;
    float transferLatencyMs;
};
static_assert(offsetof(FrameTiming, hmdPose) == 96 && sizeof(FrameTiming) == 192, "Compositor_FrameTiming");
enum { kCompFrameTiming = 10, kSysEyeToHead = 5 };
typedef bool(__stdcall *PFN_FrameTiming)(FrameTiming *t, uint32_t framesAgo);
typedef RawM34(__stdcall *PFN_EyeToHead)(int eye);

volatile LONG g_stop = 0, g_wants = 0;
HANDLE g_thread = nullptr;

void Begin(VuPoseShare *ps)
{
    InterlockedIncrement((volatile LONG *)&ps->seq);
    MemoryBarrier();
}
void End(VuPoseShare *ps)
{
    MemoryBarrier();
    InterlockedIncrement((volatile LONG *)&ps->seq);
}

DWORD WINAPI PoseThread(LPVOID)
{
    HANDLE map = nullptr, timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);   // (before Windows 10 1803: about 15 ms steps)
    VuPoseShare *ps = nullptr;
    DWORD lastOpen = 0;
    unsigned gen = 0;
    void **comp = nullptr;
    RawM34 last = {};
    bool haveLast = false;
    auto Wait = [&](int ms) {
        if (!timer) { Sleep(ms); return; }
        LARGE_INTEGER due;
        due.QuadPart = -10000LL * ms;
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, ms + 50);
    };
    while (!g_stop) {
        if (!ps) {   // the DLL's mapping (it makes it when SteamVR starts the compositor)
            g_wants = 0;
            if (GetTickCount() - lastOpen > 1000) {
                lastOpen = GetTickCount();
                map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (g_channelName + VU_POSES_SUFFIX).c_str());
                ps = map ? (VuPoseShare *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VuPoseShare)) : nullptr;
                if (ps && (ps->magic != kVuPosesMagic || ps->size < sizeof(VuPoseShare))) {
                    UnmapViewOfFile(ps);
                    ps = nullptr;
                }
                if (!ps && map) {
                    CloseHandle(map);
                    map = nullptr;
                }
            }
            if (!ps) {
                Wait(250);
                continue;
            }
        }
        if (!ps->wanted) {   // not [temporal] headModel=pose
            g_wants = 0;
            haveLast = false;
            Wait(250);
            continue;
        }
        g_wants = 1;
        int pause = 2;
        {
            VrLinkUse link;
            if (link.busy()) {
                pause = 1;
            } else if (!link.ok()) {   // (the link thread opens it, now that the DLL asks for poses)
                gen = 0;
                pause = 100;
            } else {
                if (link.generation() != gen) {   // a new connection: its interfaces, and the eyes' poses in the head
                    gen = link.generation();
                    comp = (void **)link.Interface("FnTable:IVRCompositor_029");
                    void **sys = (void **)link.Interface("FnTable:IVRSystem_026");
                    if (sys) {
                        RawM34 e[2] = { ((PFN_EyeToHead)sys[kSysEyeToHead])(0), ((PFN_EyeToHead)sys[kSysEyeToHead])(1) };
                        Begin(ps);
                        memcpy(ps->eyeToHead, e, sizeof(e));
                        End(ps);
                    }
                    haveLast = false;
                }
                FrameTiming t;
                memset(&t, 0, sizeof(t));
                t.size = sizeof(t);
                if (ps->paused) {
                    // The DLL reads the compositor's own poses right (VuPoseShare::paused): SteamVR isn't asked meanwhile. The
                    // connection stays, and asking starts again within this wait once the DLL needs the poses again.
                    haveLast = false;
                    pause = 20;
                } else if (comp && ((PFN_FrameTiming)comp[kCompFrameTiming])(&t, 0) && t.hmdPose.valid &&
                           (!haveLast || memcmp(&t.hmdPose.m, &last, sizeof(last)) != 0)) {   // a new game frame
                    last = t.hmdPose.m;
                    haveLast = true;
                    VuPose v;
                    memset(&v, 0, sizeof(v));
                    v.frame = t.frameIndex;
                    LARGE_INTEGER q;
                    QueryPerformanceCounter(&q);
                    v.qpc = q.QuadPart;
                    memcpy(v.head, &t.hmdPose.m, sizeof(v.head));
                    Begin(ps);
                    ps->ring[ps->count % kVuPoseRing] = v;
                    ps->count = ps->count + 1;
                    End(ps);
                }
                if (!comp) pause = 500;
            }
        }
        Wait(pause);
    }
    if (ps) UnmapViewOfFile(ps);
    if (map) CloseHandle(map);
    if (timer) CloseHandle(timer);
    g_wants = 0;
    return 0;
}

} // namespace

void PoseFeedStart()
{
    if (g_thread) return;
    g_stop = 0;
    g_thread = CreateThread(nullptr, 0, PoseThread, nullptr, 0, nullptr);
    if (g_thread) SetThreadPriority(g_thread, THREAD_PRIORITY_ABOVE_NORMAL);   // (small, and late is worth less)
}

void PoseFeedStop()
{
    if (!g_thread) return;
    g_stop = 1;
    WaitForSingleObject(g_thread, 3000);
    CloseHandle(g_thread);
    g_thread = nullptr;
}

bool PoseFeedWantsLink() { return g_wants != 0; }

// Against OpenVR's stand-in (VRUPSCALE_TEST_OPENVR: test/stub/openvr_stub.c, whose head turns STUB_TURN degrees a
// second with a game frame every STUB_FRAME_MS, 30 and 45 by default): the mapping made here as the DLL would, under
// a name of this process's own, the thread run for a while, and what it wrote checked.
int PoseFeedSelfTest(std::wstring &report)
{
    int failed = 0;
    auto Check = [&](bool ok, const std::wstring &what) {
        report += Fmt(L"  %ls: %ls\r\n", ok ? L"ok  " : L"FAIL", what.c_str());
        failed += ok ? 0 : 1;
    };
    wchar_t stub[8];
    if (!GetEnvironmentVariableW(L"VRUPSCALE_TEST_OPENVR", stub, 8)) {
        report += L"  (head poses: skipped, VRUPSCALE_TEST_OPENVR names no stand-in for SteamVR)\r\n";
        return 0;
    }
    const std::wstring saved = g_channelName;
    g_channelName = Fmt(L"%ls.posetest.%lu", VU_CONTROL_NAME, GetCurrentProcessId());
    const DWORD psize = (DWORD)((sizeof(VuPoseShare) + 4095) & ~4095u);
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, psize, (g_channelName + VU_POSES_SUFFIX).c_str());
    VuPoseShare *ps = map ? (VuPoseShare *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, psize) : nullptr;
    Check(ps != nullptr, L"the mapping for the head poses, as the DLL makes it");
    if (!ps) {
        if (map) CloseHandle(map);
        g_channelName = saved;
        return failed;
    }
    memset((void *)ps, 0, sizeof(VuPoseShare));
    ps->size = sizeof(VuPoseShare);
    ps->magic = kVuPosesMagic;
    ps->wanted = 1;
    std::wstring err;
    const bool linked = VrLinkOpen(err);
    Check(linked, L"the lasting connection to SteamVR's stand-in" + (err.empty() ? std::wstring() : L" (" + err + L")"));
    PoseFeedStart();
    Sleep(1500);
    VuPoseShare a;
    memcpy(&a, (const void *)ps, sizeof(a));
    // the DLL reads the compositor's own poses right (paused): nothing is asked of SteamVR meanwhile, the connection stays;
    // then it needs them again: the next game frame's pose comes as soon as SteamVR has it
    ps->paused = 1;
    Sleep(100);   // (a pose already being written finishes)
    const uint32_t pausedAt = ps->count;
    const bool linkKept = PoseFeedWantsLink();
    Sleep(600);
    const uint32_t pausedEnd = ps->count;
    LARGE_INTEGER pf, p0, p1;
    QueryPerformanceFrequency(&pf);
    QueryPerformanceCounter(&p0);
    ps->paused = 0;
    p1 = p0;
    while (ps->count == pausedEnd) {
        QueryPerformanceCounter(&p1);
        if ((p1.QuadPart - p0.QuadPart) * 1000 > pf.QuadPart * 1000) break;
        Sleep(1);
    }
    const double resumeMs = (double)(p1.QuadPart - p0.QuadPart) * 1000.0 / (double)pf.QuadPart;
    const bool resumed = ps->count != pausedEnd;
    Sleep(200);
    ps->wanted = 0;   // the DLL no longer asks: the thread stops writing
    Sleep(700);
    const uint32_t after = ps->count;
    PoseFeedStop();
    if (linked) VrLinkClose();
    const int frameMs = 45;
    Check(a.count >= 20 && a.count <= 40, Fmt(L"a pose per game frame: %u in 1.5 s at one per %d ms", a.count, frameMs));
    Check(a.eyeToHead[0][3] < -0.031f && a.eyeToHead[0][3] > -0.033f && a.eyeToHead[1][3] > 0.031f && a.eyeToHead[1][3] < 0.033f,
          Fmt(L"the eyes' poses in the head (x %.4f and %.4f)", a.eyeToHead[0][3], a.eyeToHead[1][3]));
    bool steps = a.count >= 3, times = steps, frames = steps;
    double worst = 0, gapLo = 1e9, gapHi = 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    for (uint32_t n = a.count >= kVuPoseRing ? a.count - kVuPoseRing + 1 : 1; n < a.count && a.count >= 3; ++n) {
        const VuPose &p = a.ring[(n - 1) % kVuPoseRing], &c = a.ring[n % kVuPoseRing];
        const double yp = atan2(p.head[2], p.head[0]) * 57.29577951, yc = atan2(c.head[2], c.head[0]) * 57.29577951;
        const double d = fmod(yc - yp + 540.0, 360.0) - 180.0;
        worst = std::max(worst, fabs(d - 30.0 * frameMs / 1000.0));   // (STUB_TURN 30 degrees a second)
        const double gap = (double)(c.qpc - p.qpc) * 1000.0 / (double)f.QuadPart;
        gapLo = std::min(gapLo, gap);
        gapHi = std::max(gapHi, gap);
        frames = frames && c.frame > p.frame;
    }
    steps = steps && worst < 0.01;
    times = times && gapLo > 25.0 && gapHi < 90.0;
    Check(steps, Fmt(L"each pose the head's turn of one game frame on (1.35 degrees; off by %.4f at most)", worst));
    Check(times, Fmt(L"written as the frames came (%.0f to %.0f ms apart)", gapLo, gapHi));
    Check(frames, L"SteamVR's frame index with each");
    Check(pausedEnd == pausedAt && linkKept, Fmt(L"nothing asked while the DLL says the compositor's poses serve (%u, then %u), "
                                                 L"the connection kept", pausedAt, pausedEnd));
    Check(resumed && resumeMs < 100.0, Fmt(L"asked again at once when the DLL needs them: a pose %.0f ms later (a game frame every %d ms)",
                                           resumeMs, frameMs));
    Check(after == ps->count && after <= pausedEnd + 10, Fmt(L"nothing more once the DLL stops asking (%u, then %u)", pausedEnd, after));
    UnmapViewOfFile(ps);
    CloseHandle(map);
    g_channelName = saved;
    return failed;
}

} // namespace app
