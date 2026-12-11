// SteamVR's own eye tracking for the DLL (vrgaze.h).
#include "vrgaze.h"
#include "core.h"
#include "gazeshare.h"
#include "vrlink.h"
#include "../src/control_shared.h"

#include <windows.h>
#include <math.h>
#include <string.h>
#include <algorithm>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace app {

// ---- the plain part ---------------------------------------------------------------------------------------------

bool VrGazeToSample(const float ndc[2][2], const float proj[8], const float yaw[2], VuGazeSample &out)
{
    memset(&out, 0, sizeof(out));
    float tx[2], ty[2];
    for (int e = 0; e < 2; ++e) {
        const float *p = proj + e * 4;
        float l = p[0], r = p[1];
        const float top = std::max(p[2], p[3]), bottom = std::min(p[2], p[3]);   // (SteamVR's raw top is the lower edge)
        if (l > r) std::swap(l, r);
        const float nx = ndc[e][0], ny = ndc[e][1];
        if (!(fabsf(nx) <= 4.0f) || !(fabsf(ny) <= 4.0f) || !(r - l > 1e-3f) || !(top - bottom > 1e-3f)) return false;
        const float x = 0.5f * (nx * (r - l) + (r + l)), y = 0.5f * (ny * (top - bottom) + (top + bottom));   // the eye's own
        // into the head's frame: the eye's picture is turned by yaw in the head (the DLL turns the head's gaze back into
        // each eye's frame, gaze.cpp's ToPicture)
        const float c = cosf(yaw[e]), s = sinf(yaw[e]), z = c - x * s;
        if (!(z > 0.05f)) return false;
        tx[e] = (x * c + s) / z;
        ty[e] = y / z;
    }
    auto Put = [](float *d, float x, float y) {
        const float n = 1.0f / sqrtf(1.0f + x * x + y * y);
        d[0] = x * n;
        d[1] = y * n;
        d[2] = n;
    };
    Put(&out.lx, tx[0], ty[0]);
    Put(&out.rx, tx[1], ty[1]);
    Put(&out.cx, 0.5f * (tx[0] + tx[1]), 0.5f * (ty[0] + ty[1]));
    out.confidence = 1.0f;
    out.valid = 1;
    return true;
}

// ---- the thread -------------------------------------------------------------------------------------------------

namespace {

// OpenVR's C interface, by slot (openvr_capi.h, IVRSystem_026): 2 GetProjectionRaw, 5 GetEyeToHeadTransform,
// 35 GetEyeTrackedFoveationCenter (SDK 2.15.6: every published IVRSystem_026 has it)
enum { kSysProjectionRaw = 2, kSysEyeToHead = 5, kSysFoveationCenter = 35 };
struct RawM34 { float m[3][4]; };
typedef void(__stdcall *PFN_ProjectionRaw)(int eye, float *l, float *r, float *t, float *b);
typedef RawM34(__stdcall *PFN_EyeToHead)(int eye);
typedef bool(__stdcall *PFN_FoveationCenter)(float *ndcLeft, float *ndcRight);   // (HmdVector2_t each)

constexpr DWORD kRelayFirstMs = 500;   // the relay's gaze comes first: none of SteamVR's for this long after one of its

SRWLOCK g_lock = SRWLOCK_INIT;
VrGazeStatus g_status;
volatile LONG g_stop = 0, g_on = 1, g_wantsLink = 0;
HANDLE g_thread = nullptr;

void Publish(const VrGazeStatus &s)
{
    AcquireSRWLockExclusive(&g_lock);
    g_status = s;
    ReleaseSRWLockExclusive(&g_lock);
}

// each eye's projection and turn in the head, as the app reads them for the DLL (gameres.cpp's GetEyeProjection)
bool ReadEyes(void **sys, float proj[8], float yaw[2])
{
    for (int e = 0; e < 2; ++e) {
        ((PFN_ProjectionRaw)sys[kSysProjectionRaw])(e, &proj[e * 4], &proj[e * 4 + 1], &proj[e * 4 + 2], &proj[e * 4 + 3]);
        const RawM34 m = ((PFN_EyeToHead)sys[kSysEyeToHead])(e);
        const float a = atan2f(-m.m[0][2], m.m[2][2]);   // the eye's forward (-z) in the head, + to the right
        yaw[e] = a == a && fabsf(a) < 0.8f ? a : 0.0f;
    }
    bool ok = true;
    for (int i = 0; i < 8; ++i) ok = ok && proj[i] == proj[i] && fabsf(proj[i]) < 100.0f;
    return ok && proj[1] > proj[0] && proj[5] > proj[4] && proj[2] != proj[3] && proj[6] != proj[7];
}

DWORD WINAPI GazeThread(LPVOID)
{
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);   // (before Windows 10 1803: about 15 ms steps)
    auto Wait = [&](int ms) {
        if (!timer) { Sleep(ms); return; }
        LARGE_INTEGER due;
        due.QuadPart = -10000LL * ms;
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, ms + 50);
    };
    unsigned gen = 0;
    void **sys = nullptr;
    float proj[8] = {}, yaw[2] = {}, last[2][2] = {};
    bool eyes = false, haveLast = false;
    DWORD eyesTick = 0, rateTick = GetTickCount(), publishTick = 0;
    LONG answers = 0, samples = 0;
    VrGazeStatus st;
    while (!g_stop) {
        st.on = g_on != 0;
        int pause = 5;
        if (!st.on || !GazeShareWanted()) {   // the DLL has Bigscreen's gaze, or isn't running: nothing asked
            g_wantsLink = 0;
            haveLast = false;
            st.asking = false;
            pause = 100;
        } else {
            g_wantsLink = 1;
            VrLinkUse link;
            if (link.busy()) {
                pause = 1;
            } else if (!link.ok()) {   // (the link thread opens it, now that this asks for it)
                gen = 0;
                st.asking = st.offered = false;
                pause = 100;
            } else {
                if (link.generation() != gen) {   // a new connection: its interface, the eyes
                    gen = link.generation();
                    sys = (void **)link.Interface("FnTable:IVRSystem_026");
                    if (sys && (!sys[kSysProjectionRaw] || !sys[kSysEyeToHead] || !sys[kSysFoveationCenter]))
                        sys = nullptr;   // (a runtime, or a stand-in, without them: not offered)
                    eyes = false;
                    haveLast = false;
                }
                st.offered = sys != nullptr;
                st.asking = st.offered;
                if (sys && (!eyes || GetTickCount() - eyesTick > 2000)) {   // (looked at again now and then: they can change)
                    eyes = ReadEyes(sys, proj, yaw);
                    eyesTick = GetTickCount();
                }
                float n[2][2];
                if (!sys || !eyes) {
                    pause = 500;
                } else if (((PFN_FoveationCenter)sys[kSysFoveationCenter])(n[0], n[1])) {
                    ++answers;
                    // a new one: SteamVR answers with the last it had until the driver gives it another, so a gaze that
                    // stays exactly the same (a driver with nothing to give but its default) is written once
                    if (!haveLast || memcmp(n, last, sizeof(n)) != 0) {
                        memcpy(last, n, sizeof(n));
                        haveLast = true;
                        const ULONGLONG relay = GazeShareLastWrite(kVuGazeFromRelay);
                        VuGazeSample s;
                        if (!(relay && GetTickCount64() - relay < kRelayFirstMs) && VrGazeToSample(n, proj, yaw, s) &&
                            GazeShareWrite(s, kVuGazeFromSteamVR))
                            ++samples;
                    }
                }
            }
        }
        const DWORD now = GetTickCount();
        if (now - rateTick >= 1000) {
            st.answersPerSec = (float)answers * 1000.0f / (float)(now - rateTick);
            st.samplesPerSec = (float)samples * 1000.0f / (float)(now - rateTick);
            answers = samples = 0;
            rateTick = now;
        }
        if (now - publishTick >= 100) {
            Publish(st);
            publishTick = now;
        }
        Wait(pause);
    }
    if (timer) CloseHandle(timer);
    g_wantsLink = 0;
    Publish(VrGazeStatus());
    return 0;
}

} // namespace

void VrGazeStart()
{
    if (g_thread) return;
    g_stop = 0;
    g_thread = CreateThread(nullptr, 0, GazeThread, nullptr, 0, nullptr);
    if (g_thread) SetThreadPriority(g_thread, THREAD_PRIORITY_ABOVE_NORMAL);   // (small, and late is worth less)
}

void VrGazeConfigure(bool on) { g_on = on ? 1 : 0; }

void VrGazeStop()
{
    if (!g_thread) return;
    g_stop = 1;
    WaitForSingleObject(g_thread, 3000);
    CloseHandle(g_thread);
    g_thread = nullptr;
}

bool VrGazeWantsLink() { return g_wantsLink != 0; }

VrGazeStatus VrGazeGetStatus()
{
    AcquireSRWLockShared(&g_lock);
    const VrGazeStatus s = g_status;
    ReleaseSRWLockShared(&g_lock);
    return s;
}

// ---- self-test --------------------------------------------------------------------------------------------------

namespace {

void NdcOf(const float *p, float tx, float ty, float *n)   // a tangent in one eye's picture as SteamVR's NDC
{
    const float l = std::min(p[0], p[1]), r = std::max(p[0], p[1]), top = std::max(p[2], p[3]), bottom = std::min(p[2], p[3]);
    n[0] = (2.0f * tx - (r + l)) / (r - l);
    n[1] = (2.0f * ty - (top + bottom)) / (top - bottom);
}

bool TanOf(const float *d, float *x, float *y)
{
    if (!(d[2] > 1e-4f)) return false;
    *x = d[0] / d[2];
    *y = d[1] / d[2];
    return true;
}

} // namespace

// The conversion, then the thread against OpenVR's stand-in (VRUPSCALE_TEST_OPENVR: test/stub/openvr_stub.c, whose
// foveation centre circles STUB_FOVEATION's point), with the DLL's mapping made here as the DLL makes it, under a
// name of this process's own.
int VrGazeSelfTest(std::wstring &report)
{
    int failed = 0;
    auto Check = [&](bool ok, const std::wstring &what) {
        report += Fmt(L"  %ls: %ls\r\n", ok ? L"ok  " : L"FAIL", what.c_str());
        failed += ok ? 0 : 1;
    };
    const float beyond[8] = { -1.4125f, 0.8959f, -1.3170f, 0.9577f, -0.9209f, 1.3899f, -1.3623f, 0.9391f };   // a Beyond 2e's
    const float straight[2] = { 0.0f, 0.0f };
    {   // what SteamVR gave for straight ahead on a Beyond 2e (2026-12-11: Bigscreen's SteamVR add-on, the headset not tracked)
        const float n[2][2] = { { 0.224f, 0.158f }, { -0.203f, 0.184f } };
        VuGazeSample s;
        float lx = 9, ly = 9, rx = 9, ry = 9, cx = 9, cy = 9;
        const bool ok = VrGazeToSample(n, beyond, straight, s) && TanOf(&s.lx, &lx, &ly) && TanOf(&s.rx, &rx, &ry) && TanOf(&s.cx, &cx, &cy);
        Check(ok && std::max({ fabsf(lx), fabsf(ly), fabsf(rx), fabsf(ry), fabsf(cx), fabsf(cy) }) < 0.002f && s.valid == 1,
              Fmt(L"SteamVR's answer for straight ahead on a Beyond 2e (left 0.224 0.158, right -0.203 0.184 in NDC) is straight ahead "
                  L"(left %.4f %.4f, right %.4f %.4f)", lx, ly, rx, ry));
    }
    {   // 20 degrees right and 10 down, through the Beyond's lopsided projection: back as it was, in each eye and combined
        const float gx = tanf(20.0f * 0.01745329f), gy = -tanf(10.0f * 0.01745329f);
        float n[2][2];
        NdcOf(beyond, gx, gy, n[0]);
        NdcOf(beyond + 4, gx, gy, n[1]);
        VuGazeSample s;
        float lx = 9, ly = 9, rx = 9, ry = 9, cx = 9, cy = 9;
        const bool ok = VrGazeToSample(n, beyond, straight, s) && TanOf(&s.lx, &lx, &ly) && TanOf(&s.rx, &rx, &ry) && TanOf(&s.cx, &cx, &cy);
        const float worst = std::max({ fabsf(lx - gx), fabsf(ly - gy), fabsf(rx - gx), fabsf(ry - gy), fabsf(cx - gx), fabsf(cy - gy) });
        Check(ok && worst < 1e-4f, Fmt(L"a gaze 20 degrees right and 10 down comes back as it was (off by %.6f at most)", worst));
    }
    {   // screens turned 10 degrees outward: SteamVR's centres are in each eye's own picture, the DLL turns the head's gaze into
        // that picture (gaze.cpp's ToPicture, as here), so the sample is the head's gaze
        const float yaw[2] = { -10.0f * 0.01745329f, 10.0f * 0.01745329f }, gx = 0.3f, gy = 0.1f;
        float n[2][2];
        for (int e = 0; e < 2; ++e) {
            const float c = cosf(yaw[e]), s = sinf(yaw[e]), z = gx * s + c;
            NdcOf(beyond + e * 4, (gx * c - s) / z, gy / z, n[e]);
        }
        VuGazeSample s;
        float lx = 9, ly = 9, rx = 9, ry = 9;
        const bool ok = VrGazeToSample(n, beyond, yaw, s) && TanOf(&s.lx, &lx, &ly) && TanOf(&s.rx, &rx, &ry);
        const float worst = std::max({ fabsf(lx - gx), fabsf(ly - gy), fabsf(rx - gx), fabsf(ry - gy) });
        Check(ok && worst < 1e-4f && fabsf(n[0][0] - n[1][0]) > 0.1f,
              Fmt(L"screens turned 10 degrees outward: each eye's centre is turned back into the head's gaze (off by %.6f at most)", worst));
    }
    {   // the eyes converging on something near: each eye its own direction, the combined one their mean
        float n[2][2];
        NdcOf(beyond, 0.05f, 0.0f, n[0]);
        NdcOf(beyond + 4, -0.05f, 0.0f, n[1]);
        VuGazeSample s;
        float lx = 9, ly = 9, rx = 9, ry = 9, cx = 9, cy = 9;
        const bool ok = VrGazeToSample(n, beyond, straight, s) && TanOf(&s.lx, &lx, &ly) && TanOf(&s.rx, &rx, &ry) && TanOf(&s.cx, &cx, &cy);
        Check(ok && fabsf(lx - 0.05f) < 1e-4f && fabsf(rx + 0.05f) < 1e-4f && fabsf(cx) < 1e-4f && fabsf(cy) < 1e-4f,
              Fmt(L"converging eyes: left %.3f, right %.3f, combined %.3f", lx, rx, cx));
    }
    {   // nothing usable
        VuGazeSample s;
        const float nan = sqrtf(-1.0f), bad[8] = { 1, 1, -1, 1, 1, 1, -1, 1 };
        const float n1[2][2] = { { nan, 0 }, { 0, 0 } }, n2[2][2] = { { 0, 0 }, { 0, 9 } }, n3[2][2] = { { 0, 0 }, { 0, 0 } };
        Check(!VrGazeToSample(n1, beyond, straight, s) && !VrGazeToSample(n2, beyond, straight, s) && !VrGazeToSample(n3, bad, straight, s),
              L"nothing from a NaN, a centre far outside the picture, or a projection with no width");
    }

    wchar_t stub[8];
    if (!GetEnvironmentVariableW(L"VRUPSCALE_TEST_OPENVR", stub, 8)) {
        report += L"  (SteamVR's eye tracking: the thread skipped, VRUPSCALE_TEST_OPENVR names no stand-in for SteamVR)\r\n";
        report += Fmt(L"steamvr gaze: %d failed\r\n", failed);
        return failed;
    }
    const std::wstring savedChannel = g_channelName;
    g_channelName = Fmt(L"%ls.vrgazetest.%lu", VU_CONTROL_NAME, GetCurrentProcessId());
    GazeShareClose();   // (looked for again under the test's name)
    const DWORD gsize = (DWORD)((sizeof(VuGazeShare) + 4095) & ~4095u);
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, gsize, (g_channelName + VU_GAZE_SUFFIX).c_str());
    VuGazeShare *gs = map ? (VuGazeShare *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, gsize) : nullptr;
    Check(gs != nullptr, L"the DLL's mapping for the app's gaze, made as the DLL makes it");
    if (!gs) {
        if (map) CloseHandle(map);
        g_channelName = savedChannel;
        GazeShareClose();
        report += Fmt(L"steamvr gaze: %d failed\r\n", failed);
        return failed;
    }
    memset((void *)gs, 0, sizeof(VuGazeShare));
    gs->size = sizeof(VuGazeShare);
    gs->magic = kVuGazeMagic;
    bool looking = true;   // the DLL looks for the app's gaze: it renews VuGazeShare::wanted, as here
    struct Seen { DWORD at; uint32_t origin; VuGazeSample s; };
    int32_t lastSeq = 0;
    auto Watch = [&](int ms) {   // every new sample in the mapping, for that long
        std::vector<Seen> out;
        const DWORD t0 = GetTickCount();
        while (GetTickCount() - t0 < (DWORD)ms) {
            gs->wanted = looking ? (GetTickCount() | 1u) : 0u;
            const int32_t a = gs->seq;
            if (a != lastSeq && !(a & 1)) {
                MemoryBarrier();
                VuGazeSample s;
                memcpy(&s, (const void *)&gs->sample, sizeof(s));
                MemoryBarrier();
                if (gs->seq == a) {
                    lastSeq = a;
                    out.push_back({ GetTickCount(), s.origin, s });
                }
            }
            Sleep(1);
        }
        return out;
    };
    SetEnvironmentVariableW(L"STUB_FOVEATION", L"0.1 -0.05");   // (the stand-in circles 0.05 round it once in 2 s)
    std::wstring err;
    const bool linked = VrLinkOpen(err);
    Check(linked, L"the lasting connection to SteamVR's stand-in" + (err.empty() ? std::wstring() : L" (" + err + L")"));
    VrGazeConfigure(true);
    VrGazeStart();
    Watch(300);   // (settling)
    std::vector<Seen> a = Watch(1000);
    const VrGazeStatus sa = VrGazeGetStatus();
    // each eye's direction back into the stand-in's NDC: on its circle
    const float stubProj[8] = { -1.3f, 1.1f, -1.25f, 1.2f, -1.1f, 1.3f, -1.25f, 1.2f };
    float worst = 0;
    bool fromSteamVR = !a.empty();
    for (const Seen &k : a) {
        fromSteamVR = fromSteamVR && k.origin == kVuGazeFromSteamVR && k.s.valid == 1;
        for (int e = 0; e < 2; ++e) {
            float tx, ty, n[2];
            if (!TanOf(e ? &k.s.rx : &k.s.lx, &tx, &ty)) { worst = 9; continue; }
            NdcOf(stubProj + e * 4, tx, ty, n);
            worst = std::max(worst, fabsf(hypotf(n[0] - 0.1f, n[1] + 0.05f) - 0.05f));
        }
    }
    Check(a.size() >= 20 && fromSteamVR && worst < 0.003f && sa.asking && sa.offered,
          Fmt(L"while the DLL looks: SteamVR's gaze in the DLL's mapping, %u samples in a second, each eye's on the stand-in's circle "
              L"(off by %.4f at most)", (unsigned)a.size(), worst));
    // the relay's gaze comes first: none of SteamVR's while it writes, SteamVR's again half a second after its last
    VuGazeSample relay = {};
    relay.cz = relay.lz = relay.rz = 1.0f;
    relay.valid = 1;
    DWORD lastRelay = 0;
    size_t steamDuring = 0;
    for (int i = 0; i < 30; ++i) {
        GazeShareWrite(relay, kVuGazeFromRelay);
        lastRelay = GetTickCount();
        for (const Seen &k : Watch(10))
            if (k.origin == kVuGazeFromSteamVR && i > 0) ++steamDuring;
    }
    std::vector<Seen> b = Watch(1000);
    DWORD back = 0;
    for (const Seen &k : b)
        if (k.origin == kVuGazeFromSteamVR) {
            back = k.at - lastRelay;
            break;
        }
    Check(steamDuring == 0 && back >= kRelayFirstMs - 50 && back < kRelayFirstMs + 300,
          Fmt(L"the relay's gaze comes first: %u of SteamVR's while it wrote, SteamVR's again %lu ms after its last", (unsigned)steamDuring, back));
    looking = false;   // the DLL has Bigscreen's gaze: SteamVR isn't asked
    Watch(200);
    const size_t notLooking = Watch(500).size();
    const VrGazeStatus sc = VrGazeGetStatus();
    Check(notLooking == 0 && !sc.asking, Fmt(L"while the DLL doesn't look: nothing asked or written (%u samples)", (unsigned)notLooking));
    looking = true;
    SetEnvironmentVariableW(L"STUB_FOVEATION", nullptr);   // no eye tracker: SteamVR says it has no gaze
    Watch(200);
    const size_t noTracker = Watch(500).size();
    SetEnvironmentVariableW(L"STUB_FOVEATION", L"0.1 -0.05");
    VrGazeConfigure(false);   // [eyes] steamvr=0
    Watch(200);
    const size_t off = Watch(500).size();
    Check(noTracker == 0 && off == 0, Fmt(L"nothing without an eye tracker in SteamVR (%u samples), nor with [eyes] steamvr=0 (%u)",
                                          (unsigned)noTracker, (unsigned)off));
    VrGazeStop();
    VrGazeConfigure(true);
    if (linked) VrLinkClose();
    SetEnvironmentVariableW(L"STUB_FOVEATION", nullptr);
    UnmapViewOfFile(gs);
    CloseHandle(map);
    g_channelName = savedChannel;
    GazeShareClose();
    report += Fmt(L"steamvr gaze: %d failed\r\n", failed);
    return failed;
}

} // namespace app
