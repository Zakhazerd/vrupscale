// Live control channel to the vrupscale app (see control_shared.h): applies settings the app
// sends, runs its commands, and publishes what the upscaler is doing.
#include "internal.h"
#include "control_shared.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

namespace vu {

namespace {

HANDLE g_map = nullptr;
HANDLE g_captureEvent = nullptr;   // set for every capture published (the app waits on it)
VuShared *g_sh = nullptr;
HANDLE g_poseMap = nullptr;        // SteamVR's head poses, which the app writes ([temporal] headModel=pose)
VuPoseShare *g_poses = nullptr;
HANDLE g_gazeMap = nullptr;        // the gaze the app relays from VRCFaceTracking ([eyes] relay)
VuGazeShare *g_gaze = nullptr;
static_assert(sizeof(VuGazeSample) == 64 && offsetof(VuGazeShare, sample) == 16, "the relayed gaze's layout (SharedGazeData's)");
int32_t g_lastSettingsSeq = 0;
int32_t g_lastCmdSeq = 0;
DWORD g_lastPublish = 0;

SRWLOCK g_ctlLock = SRWLOCK_INIT;   // texture table and event ring
VuTexInfo g_texTab[kVuMaxTex];
uint32_t g_texGen[kVuMaxTex];
uint32_t g_texN = 0;
char g_events[kVuEvents][160];
uint32_t g_eventN = 0;

struct RateRec { uint32_t id; uint64_t runs; };
RateRec g_rates[kVuMaxStreams];
int g_rateN = 0;
DWORD g_rateTick = 0;
LONG g_upsAtRate = 0;
float g_upsPerSec = 0;
LONG g_batchesAtRate = 0;
float g_batchesPerSec = 0;

void SeqWrite(volatile int32_t *seq, void *dst, const void *src, size_t n)
{
    InterlockedIncrement((volatile LONG *)seq);
    MemoryBarrier();
    memcpy(dst, src, n);
    MemoryBarrier();
    InterlockedIncrement((volatile LONG *)seq);
}

bool SeqRead(volatile int32_t *seq, void *dst, const void *src, size_t n, int32_t *seen)
{
    for (int tries = 0; tries < 256; ++tries) {
        int32_t a = *seq;
        if (a & 1) {
            YieldProcessor();
            continue;
        }
        MemoryBarrier();
        memcpy(dst, src, n);
        MemoryBarrier();
        if (*seq == a) {
            if (seen) *seen = a;
            return true;
        }
    }
    return false;
}

void CopyW(wchar_t *dst, size_t n, const std::wstring &s)
{
    size_t k = s.size() < n - 1 ? s.size() : n - 1;
    memcpy(dst, s.data(), k * sizeof(wchar_t));
    dst[k] = 0;
}

int32_t ModeToVu(Mode m) { return m == Mode::Fsr ? kVuModeFsr : (m == Mode::Bilinear ? kVuModeBilinear : kVuModeTemporal); }
Mode ModeFromVu(int32_t m) { return m == kVuModeFsr ? Mode::Fsr : (m == kVuModeBilinear ? Mode::Bilinear : Mode::Temporal); }

void ConfigToSettings(const Config &c, VuSettings &s)
{
    memset(&s, 0, sizeof(s));
    s.enabled = c.enabled;
    s.mode = ModeToVu(c.mode);
    s.upscaleFactor = c.upscaleFactor;
    s.fastHistory = c.sharpHistory ? 0 : 1;
    s.bilinearEdges = c.bilinearEdges;
    s.gazeFollow = c.gazeFollow;
    s.gazeShow = c.gazeShow;
    s.gazeOffset[0] = c.gazeOffset[0];
    s.gazeOffset[1] = c.gazeOffset[1];
    memcpy(s.eyeProj, c.eyeProj, sizeof(s.eyeProj));
    memcpy(s.eyeYaw, c.eyeYaw, sizeof(s.eyeYaw));
    s.sharpness = c.sharpness;
    s.tint = c.tint;
    s.hotkeys = c.hotkeys;
    s.maxWeight = c.maxWeight;
    s.localTrust = c.localTrust;
    s.residualTol = c.residualTol;
    s.clipGamma = c.clipGamma;
    s.maxStreams = c.maxStreams;
    s.temporalArea = c.temporalArea;
    s.gazeArea = c.gazeArea;
    s.sharpArea = c.sharpArea;
    s.gazeSharpArea = c.gazeSharpArea;
    s.fxaa = c.fxaa;
    s.translate = c.translate;
    s.fsrFlow = c.fsrFlow;
    s.depthWarp = c.depthWarp;
    s.requireShared = c.requireShared;
    s.minWidth = c.minWidth;
    s.minHeight = c.minHeight;
    s.minAspect = c.minAspect;
    s.maxAspect = c.maxAspect;
    for (auto &e : c.excludeSizes) {
        if (s.excludeCount >= (int32_t)kVuMaxExclude) break;
        s.exclude[s.excludeCount++] = ((uint32_t)e.w << 16) | ((uint32_t)e.h & 0xffff);
    }
}

void SettingsToConfig(const VuSettings &s, Config &c)
{
    c.enabled = s.enabled != 0;
    c.mode = ModeFromVu(s.mode);
    c.upscaleFactor = s.upscaleFactor;
    c.sharpHistory = s.fastHistory == 0;
    c.bilinearEdges = s.bilinearEdges != 0;
    c.gazeFollow = s.gazeFollow != 0;
    c.gazeShow = s.gazeShow != 0;
    c.gazeOffset[0] = s.gazeOffset[0];
    c.gazeOffset[1] = s.gazeOffset[1];
    memcpy(c.eyeProj, s.eyeProj, sizeof(c.eyeProj));
    memcpy(c.eyeYaw, s.eyeYaw, sizeof(c.eyeYaw));
    c.sharpness = s.sharpness;
    c.tint = s.tint != 0;
    c.hotkeys = s.hotkeys != 0;
    c.maxWeight = s.maxWeight;
    c.localTrust = s.localTrust;
    c.residualTol = s.residualTol;
    c.clipGamma = s.clipGamma;
    c.maxStreams = s.maxStreams;
    c.temporalArea = s.temporalArea;
    if (s.gazeArea > 0.0f) c.gazeArea = s.gazeArea;   // (0: an app from before 0.6.1)
    if (s.sharpArea > 0.0f) c.sharpArea = s.sharpArea;   // (0: an app from before 0.6.4)
    if (s.gazeSharpArea > 0.0f) c.gazeSharpArea = s.gazeSharpArea;
    c.fxaa = (s.fxaa == kFxaaBefore || s.fxaa == kFxaaAfter) ? s.fxaa : kFxaaOff;
    c.translate = s.translate != 0;
    c.fsrFlow = s.fsrFlow != 0;
    c.depthWarp = s.depthWarp != 0;
    c.requireShared = s.requireShared != 0;
    c.minWidth = s.minWidth;
    c.minHeight = s.minHeight;
    c.minAspect = s.minAspect;
    c.maxAspect = s.maxAspect;
    c.excludeSizes.clear();
    int n = s.excludeCount < 0 ? 0 : (s.excludeCount > (int32_t)kVuMaxExclude ? (int32_t)kVuMaxExclude : s.excludeCount);
    for (int i = 0; i < n; ++i) c.excludeSizes.push_back({ (int)(s.exclude[i] >> 16), (int)(s.exclude[i] & 0xffff) });
}

void Publish()
{
    static VuStatus st;   // only ever touched under g_workLock (render tick or worker fallback)
    memset(&st, 0, sizeof(st));
    const DWORD now = GetTickCount();
    st.pid = GetCurrentProcessId();
    st.tick = now;
    snprintf(st.version, sizeof(st.version), "%s", VU_VERSION_STR);
    st.hooksInstalled = g_stats.hooksInstalled;
    st.commandLists = ControlCommandLists();
    st.upscalesTotal = (uint32_t)g_stats.upscales;
    if (g_rateTick == 0 || now - g_rateTick >= 1000) {
        const float secs = g_rateTick ? (now - g_rateTick) / 1000.0f : 0.0f;
        LONG ups = g_stats.upscales;
        g_upsPerSec = secs > 0 ? (ups - g_upsAtRate) / secs : 0.0f;
        g_upsAtRate = ups;
        LONG batches = g_jobBatches;
        g_batchesPerSec = secs > 0 ? (batches - g_batchesAtRate) / secs : 0.0f;
        g_batchesAtRate = batches;
        // per-stream update rates
        StreamDesc sd[kVuMaxStreams];
        int n = TemporalDescribe(sd, kVuMaxStreams);
        RateRec next[kVuMaxStreams];
        int nn = 0;
        for (int i = 0; i < n; ++i) {
            float rate = 0;
            for (int k = 0; k < g_rateN; ++k)
                if (g_rates[k].id == sd[i].id && secs > 0) rate = (float)(sd[i].runs - g_rates[k].runs) / secs;
            next[nn++] = { sd[i].id, sd[i].runs };
            st.streams[i] = { sd[i].id, sd[i].w, sd[i].h, sd[i].outW, sd[i].outH, sd[i].textures, rate };
        }
        st.streamCount = (uint32_t)n;
        memcpy(g_rates, next, sizeof(RateRec) * nn);
        g_rateN = nn;
        g_rateTick = now;
    } else if (g_sh) {
        st.streamCount = g_sh->status.streamCount;   // keep the last rates between refreshes
        memcpy(st.streams, (const void *)g_sh->status.streams, sizeof(st.streams));
    }
    st.upscalesPerSec = g_upsPerSec;
    st.gpuMs = GpuMsRecent();
    st.gpuMsPerSec = st.gpuMs >= 0 ? st.gpuMs * g_batchesPerSec : -1.0f;
    PoolStatus(&st.eyePools, &st.mixedEyes);
    st.appliedSeq = (uint32_t)g_lastSettingsSeq;
    AcquireSRWLockShared(&g_cfgLock);
    ConfigToSettings(g_cfg, st.current);
    ReleaseSRWLockShared(&g_cfgLock);
    AcquireSRWLockShared(&g_ctlLock);
    st.texCount = g_texN;
    memcpy(st.tex, g_texTab, sizeof(st.tex));
    st.eventCount = g_eventN;
    memcpy(st.events, g_events, sizeof(st.events));
    ReleaseSRWLockShared(&g_ctlLock);
    CopyW(st.iniPath, 260, IniPath());
    CopyW(st.logPath, 260, g_logPath);
    GazeFillStatus(st.gaze);
    SeqWrite(&g_sh->statusSeq, &g_sh->status, &st, sizeof(st));
}

volatile LONG g_commandListsSeen = 0;

} // namespace

std::wstring ControlChannelName(bool realCompositor)
{
    wchar_t buf[256];
    DWORD n = GetEnvironmentVariableW(L"VRUPSCALE_CONTROL", buf, 256);
    if (n > 0 && n < 256) return std::wstring(buf, n);
    if (realCompositor) return VU_CONTROL_NAME;
    // a forced (test) process must not take over the channel of a running SteamVR
    return std::wstring(VU_CONTROL_NAME) + L".test." + std::to_wstring(GetCurrentProcessId());
}

void ControlInit(bool realCompositor)
{
    std::wstring name = ControlChannelName(realCompositor);
    const DWORD size = (DWORD)((sizeof(VuShared) + 4095) & ~4095u);
    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, size, name.c_str());
    const bool existed = g_map && GetLastError() == ERROR_ALREADY_EXISTS;
    if (!g_map) {
        LOGE("control: could not create the channel for the vrUPscale app (%lu)", GetLastError());
        return;
    }
    g_sh = (VuShared *)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (!g_sh) {
        LOGE("control: could not map the channel (%lu)", GetLastError());
        CloseHandle(g_map);
        g_map = nullptr;
        return;
    }
    if (!existed || g_sh->magic != kVuMagic || g_sh->layout != kVuLayout) {
        if (existed) LOGI("control: replacing a channel with an older layout (update the app)");
        memset((void *)g_sh, 0, sizeof(VuShared));
    }
    // Settings and commands already sitting in the channel are from an earlier session: the
    // settings file holds the current ones.
    g_lastSettingsSeq = g_sh->settingsSeq;
    g_lastCmdSeq = g_sh->commandSeq;
    {   // (a capture left by an earlier session names a texture that is gone)
        const VuCapture none = {};
        SeqWrite(&g_sh->captureSeq, (void *)&g_sh->capture, &none, sizeof(none));
    }
    g_captureEvent = CreateEventW(nullptr, FALSE, FALSE, (name + VU_CAPTURE_EVENT_SUFFIX).c_str());
    {   // the head poses: a mapping of its own, so the channel's layout stays as it is (control_shared.h)
        const DWORD psize = (DWORD)((sizeof(VuPoseShare) + 4095) & ~4095u);
        g_poseMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, psize, (name + VU_POSES_SUFFIX).c_str());
        const bool had = g_poseMap && GetLastError() == ERROR_ALREADY_EXISTS;
        g_poses = g_poseMap ? (VuPoseShare *)MapViewOfFile(g_poseMap, FILE_MAP_ALL_ACCESS, 0, 0, psize) : nullptr;
        if (g_poses) {
            if (!had || g_poses->magic != kVuPosesMagic) memset((void *)g_poses, 0, sizeof(VuPoseShare));
            g_poses->size = sizeof(VuPoseShare);
            MemoryBarrier();
            g_poses->magic = kVuPosesMagic;
        }
    }
    {   // the gaze the app hands on (VRCFaceTracking's, SteamVR's): a mapping of its own as well (control_shared.h)
        const DWORD gsize = (DWORD)((sizeof(VuGazeShare) + 4095) & ~4095u);
        g_gazeMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, gsize, (name + VU_GAZE_SUFFIX).c_str());
        const bool had = g_gazeMap && GetLastError() == ERROR_ALREADY_EXISTS;
        g_gaze = g_gazeMap ? (VuGazeShare *)MapViewOfFile(g_gazeMap, FILE_MAP_ALL_ACCESS, 0, 0, gsize) : nullptr;
        if (g_gaze) {
            if (!had || g_gaze->magic != kVuGazeMagic) memset((void *)g_gaze, 0, sizeof(VuGazeShare));
            g_gaze->size = sizeof(VuGazeShare);
            MemoryBarrier();
            g_gaze->magic = kVuGazeMagic;
        }
    }
    g_sh->size = sizeof(VuShared);
    g_sh->layout = kVuLayout;
    MemoryBarrier();
    g_sh->magic = kVuMagic;
    LOGI("control: channel for the vrUPscale app ready%s", existed ? " (the app is already running)" : "");
}

// The newest gaze sample the app handed on (relayed from VRCFaceTracking, or SteamVR's: its origin), and its seqlock
// count (a new sample has a new one; 0: none written yet). False without the mapping.
bool ControlRelayedGaze(VuGazeSample *s, int32_t *seq)
{
    if (!g_gaze || g_gaze->magic != kVuGazeMagic) return false;
    return SeqRead(&g_gaze->seq, s, (const void *)&g_gaze->sample, sizeof(*s), seq);
}

// Whether the DLL looks for the app's gaze now (VuGazeShare::wanted): while it does, the app asks SteamVR for the gaze.
void ControlWantAppGaze(bool want)
{
    if (!g_gaze) return;
    const uint32_t cur = g_gaze->wanted, v = want ? (GetTickCount() | 1u) : 0u;
    if (want ? (cur == 0 || v - cur >= 100) : cur != 0) g_gaze->wanted = v;   // (renewed every 100 ms; the app allows a second)
}

// Each eye's turn between the last two game frames, from SteamVR's head poses the app sends: the rotation
// taking a view direction of the newer frame to the same point's direction in the older one, in the eye's
// own axes (rows; E^T Hold^T Hnew E for the rotation parts of the head's poses H and the eye's pose in the
// head E). False while no app sends poses, or when the newest is old (no game frames are coming, or the app
// stopped) or the two are far apart in time (frames were missed).
bool ControlPoseTurn(int eye, float r[9])
{
    if (!g_poses || eye < 0 || eye > 1 || g_poses->magic != kVuPosesMagic) return false;
    VuPoseShare p;
    if (!SeqRead(&g_poses->seq, &p, (const void *)g_poses, sizeof(p), nullptr) || p.count < 2) return false;
    const VuPose &c = p.ring[(p.count - 1) % kVuPoseRing], &o = p.ring[(p.count - 2) % kVuPoseRing];
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    if (now.QuadPart - c.qpc > f.QuadPart / 2 || c.qpc - o.qpc > f.QuadPart / 2 || c.qpc < o.qpc) return false;
    auto R = [](const float *m, int i, int j) { return (double)m[i * 4 + j]; };   // HmdMatrix34_t: rows of 4
    const float *E = p.eyeToHead[eye];
    double t[9], u[9];
    for (int i = 0; i < 3; ++i)   // t = Hold^T Hnew
        for (int j = 0; j < 3; ++j) t[i * 3 + j] = R(o.head, 0, i) * R(c.head, 0, j) + R(o.head, 1, i) * R(c.head, 1, j) + R(o.head, 2, i) * R(c.head, 2, j);
    for (int i = 0; i < 3; ++i)   // u = t E
        for (int j = 0; j < 3; ++j) u[i * 3 + j] = t[i * 3] * R(E, 0, j) + t[i * 3 + 1] * R(E, 1, j) + t[i * 3 + 2] * R(E, 2, j);
    double m[9];
    for (int i = 0; i < 3; ++i)   // m = E^T u
        for (int j = 0; j < 3; ++j) m[i * 3 + j] = R(E, 0, i) * u[j] + R(E, 1, i) * u[3 + j] + R(E, 2, i) * u[6 + j];
    const double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (!(fabs(det - 1.0) < 0.01)) return false;   // not a rotation (an eye's pose not sent, or garbage)
    for (int k = 0; k < 9; ++k) r[k] = (float)m[k];
    return true;
}

// [temporal] frames: the same two frames with the head's movement as well. rel: rows of 4, the turn as above
// and in the fourth place where the newer frame's eye is in the older frame's eye space (m): a point p of the
// newer eye space is R p + t in the older. pose: the newer frame's eye in the tracking space (rows of 4: world
// from eye, the eye's position in the fourth place). False as ControlPoseTurn.
bool ControlPoseFrame(int eye, float rel[12], float pose[12])
{
    float r[9];
    if (!ControlPoseTurn(eye, r)) return false;
    VuPoseShare p;
    if (!SeqRead(&g_poses->seq, &p, (const void *)g_poses, sizeof(p), nullptr) || p.count < 2) return false;
    const VuPose &c = p.ring[(p.count - 1) % kVuPoseRing], &o = p.ring[(p.count - 2) % kVuPoseRing];
    const float *E = p.eyeToHead[eye];
    // world from eye = H E for each frame: W = [Rh Re | Rh te + th]
    double wc[12], wo[12];
    for (int f = 0; f < 2; ++f) {
        const float *H = f ? o.head : c.head;
        double *w = f ? wo : wc;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j)
                w[i * 4 + j] = (double)H[i * 4] * E[j] + (double)H[i * 4 + 1] * E[4 + j] + (double)H[i * 4 + 2] * E[8 + j];
            w[i * 4 + 3] = (double)H[i * 4] * E[3] + (double)H[i * 4 + 1] * E[7] + (double)H[i * 4 + 2] * E[11] + H[i * 4 + 3];
        }
    }
    // older eye from newer eye = Wo^-1 Wc: the turn (as r, from the same matrices) and Ro^T (pc - po)
    const double d[3] = { wc[3] - wo[3], wc[7] - wo[7], wc[11] - wo[11] };
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) rel[i * 4 + j] = (float)(wo[i] * wc[j] + wo[4 + i] * wc[4 + j] + wo[8 + i] * wc[8 + j]);
        rel[i * 4 + 3] = (float)(wo[i] * d[0] + wo[4 + i] * d[1] + wo[8 + i] * d[2]);
    }
    for (int k = 0; k < 12; ++k) pose[k] = (float)wc[k];
    return true;
}

// A capture for the app (capture.cpp); caller holds g_workLock.
void ControlPublishCapture(const VuCapture &c)
{
    if (!g_sh) return;
    SeqWrite(&g_sh->captureSeq, (void *)&g_sh->capture, &c, sizeof(c));
    if (g_captureEvent) SetEvent(g_captureEvent);
}

// The last capture the app took (0: none, or no app).
uint32_t ControlCaptureAck() { return g_sh ? g_sh->captureAck : 0; }

void ControlNoteCommandLists() { InterlockedExchange(&g_commandListsSeen, 1); }
int ControlCommandLists() { return (int)g_commandListsSeen; }

int ControlNoteTexture(const D3D11_TEXTURE2D_DESC &td, bool upscaled, UINT outW, UINT outH, const char *reason)
{
    const DWORD now = GetTickCount();
    AcquireSRWLockExclusive(&g_ctlLock);
    uint32_t i = 0;
    for (; i < g_texN; ++i) {
        VuTexInfo &t = g_texTab[i];
        if (t.w == td.Width && t.h == td.Height && t.slices == td.ArraySize && t.format == (uint32_t)td.Format) break;
    }
    if (i == g_texN) {
        if (g_texN < kVuMaxTex) {
            i = g_texN++;
        } else {   // replace the one seen least recently
            i = 0;
            for (uint32_t k = 1; k < g_texN; ++k)
                if ((int32_t)(g_texTab[k].lastSeenTick - g_texTab[i].lastSeenTick) < 0) i = k;
        }
        g_texGen[i]++;
    }
    VuTexInfo &t = g_texTab[i];
    t.w = td.Width;
    t.h = td.Height;
    t.slices = td.ArraySize;
    t.format = (uint32_t)td.Format;
    t.upscaled = upscaled ? 1 : 0;
    t.outW = upscaled ? outW : 0;
    t.outH = upscaled ? outH : 0;
    t.lastSeenTick = now;
    snprintf(t.reason, sizeof(t.reason), "%s", reason ? reason : "");
    if (!upscaled) {
        t.eye = 0;
        t.contentW = t.contentH = t.contentOutW = t.contentOutH = 0;
    }
    int token = (int)((g_texGen[i] << 8) | i);
    ReleaseSRWLockExclusive(&g_ctlLock);
    return token;
}

void ControlTouchTexture(int token)
{
    if (token < 0) return;
    uint32_t i = (uint32_t)token & 0xff;
    if (i >= kVuMaxTex || g_texGen[i] != ((uint32_t)token >> 8)) return;
    g_texTab[i].lastSeenTick = GetTickCount();   // single aligned store; races are harmless
}

// What the render thread learned about an upscaled texture while drawing it (single aligned stores:
// a reader may briefly see a mix of old and new values, which is harmless for a status display).
void ControlNoteTextureUse(int token, bool eye, UINT contentW, UINT contentH, UINT contentOutW, UINT contentOutH)
{
    if (token < 0) return;
    uint32_t i = (uint32_t)token & 0xff;
    if (i >= kVuMaxTex || g_texGen[i] != ((uint32_t)token >> 8)) return;
    VuTexInfo &t = g_texTab[i];
    t.eye = eye ? 1 : 0;
    t.contentW = contentW;
    t.contentH = contentH;
    t.contentOutW = contentOutW;
    t.contentOutH = contentOutH;
}

void ControlNoteEvent(int level, const char *line)
{
    if (level > 1 || !line) return;
    // the periodic stats lines would push everything else out of the ring
    const char *msg = strstr(line, "] ");
    msg = msg ? strstr(msg + 2, "] ") : nullptr;
    msg = msg ? msg + 2 : line;
    if (strncmp(msg, "stats", 5) == 0 || strncmp(msg, "diag:", 5) == 0 || strncmp(msg, "config: ", 8) == 0) return;
    AcquireSRWLockExclusive(&g_ctlLock);
    snprintf(g_events[g_eventN % kVuEvents], sizeof(g_events[0]), "%s", line);
    g_eventN++;
    ReleaseSRWLockExclusive(&g_ctlLock);
}

// ---- the settings file, re-read while the app writes it ----------------------------------------
// The app saves the settings file with what the upscaler runs with: its own changes (sent through the
// channel first) and the ones made here (shortcuts, calibration), which it mirrors and saves a moment
// later. So the file can hold a state the upscaler has already moved on from: a shortcut pressed twice
// in quick succession, the app saving the first press after the second. Taking the whole file would
// undo the second press. A changed file is therefore taken field by field (the fields the app shows):
// one the file did not change keeps its current value; one it changed to a value the upscaler has had
// since the file was last read is that older state coming back, and the current value stays; any other
// change is an edit, and is taken. (Settings only the file holds come from the file, as before.)

namespace {

struct FileField {
    size_t offset, words;   // in VuSettings (32-bit words)
    float tol;              // floats: how far apart the file (rounded) and the value held still match; 0 = integers
    const char *name;
};
#define VU_FIELD(m, tol, name) { offsetof(VuSettings, m), sizeof(((VuSettings *)nullptr)->m) / 4, tol, name }
const FileField kFileFields[] = {
    VU_FIELD(enabled, 0.0f, "enabled"), VU_FIELD(mode, 0.0f, "mode"), VU_FIELD(upscaleFactor, 0.006f, "upscaleFactor"),
    VU_FIELD(sharpness, 0.006f, "sharpness"), VU_FIELD(tint, 0.0f, "debugTint"), VU_FIELD(hotkeys, 0.0f, "hotkeys"),
    VU_FIELD(maxWeight, 0.006f, "maxWeight"), VU_FIELD(localTrust, 0.006f, "localTrust"),
    VU_FIELD(residualTol, 0.006f, "residualTol"), VU_FIELD(clipGamma, 0.006f, "clipGamma"),
    VU_FIELD(maxStreams, 0.0f, "maxStreams"), VU_FIELD(requireShared, 0.0f, "requireShared"),
    VU_FIELD(minWidth, 0.0f, "minWidth"), VU_FIELD(minHeight, 0.0f, "minHeight"), VU_FIELD(minAspect, 0.006f, "minAspect"),
    VU_FIELD(maxAspect, 0.006f, "maxAspect"),
    { offsetof(VuSettings, excludeCount), 1 + kVuMaxExclude, 0.0f, "excludeSizes" },   // (count and list together)
    VU_FIELD(temporalArea, 0.006f, "temporalArea"), VU_FIELD(fastHistory, 0.0f, "sharpHistory"),
    VU_FIELD(bilinearEdges, 0.0f, "bilinearEdges"), VU_FIELD(gazeFollow, 0.0f, "followGaze"),
    VU_FIELD(gazeShow, 0.0f, "showGaze"), VU_FIELD(gazeOffset, 0.0002f, "offset"), VU_FIELD(eyeProj, 0.0002f, "projection"),
    VU_FIELD(gazeArea, 0.006f, "gazeArea"), VU_FIELD(sharpArea, 0.006f, "sharpnessArea"),
    VU_FIELD(gazeSharpArea, 0.006f, "gazeSharpnessArea"), VU_FIELD(fxaa, 0.0f, "fxaa"),
    VU_FIELD(translate, 0.0f, "translate"), VU_FIELD(fsrFlow, 0.0f, "opticalFlow"), VU_FIELD(depthWarp, 0.0f, "depthWarp"),
    VU_FIELD(eyeYaw, 0.0002f, "cant"),
};
#undef VU_FIELD
static_assert(offsetof(VuSettings, exclude) == offsetof(VuSettings, excludeCount) + 4, "excludeCount, then exclude");

SRWLOCK g_fileLock = SRWLOCK_INIT;
VuSettings g_fileSettings;        // the file's, as last read
bool g_haveFile = false;
constexpr int kHeld = 32;
VuSettings g_held[kHeld];          // every state applied since, oldest first
int g_heldN = 0;

bool SameField(const VuSettings &a, const VuSettings &b, const FileField &f, bool exact)
{
    const uint32_t *x = (const uint32_t *)((const char *)&a + f.offset), *y = (const uint32_t *)((const char *)&b + f.offset);
    for (size_t i = 0; i < f.words; ++i) {
        if (x[i] == y[i]) continue;
        if (exact || f.tol <= 0.0f) return false;
        float u, v;
        memcpy(&u, &x[i], 4);
        memcpy(&v, &y[i], 4);
        if (!(fabsf(u - v) <= f.tol)) return false;
    }
    return true;
}

} // namespace

void ControlFileRead(const Config &file)
{
    AcquireSRWLockExclusive(&g_fileLock);
    ConfigToSettings(file, g_fileSettings);
    g_haveFile = true;
    g_heldN = 0;
    ReleaseSRWLockExclusive(&g_fileLock);
}

void ControlNoteState(const Config &c)
{
    AcquireSRWLockExclusive(&g_fileLock);
    if (g_heldN == kHeld) {
        memmove(&g_held[0], &g_held[1], sizeof(g_held[0]) * (kHeld - 1));
        --g_heldN;
    }
    ConfigToSettings(c, g_held[g_heldN++]);
    ReleaseSRWLockExclusive(&g_fileLock);
}

int ControlMergeFile(Config &file, const Config &cur, char *kept, size_t keptSize)
{
    if (kept && keptSize) kept[0] = 0;
    VuSettings f, c;
    ConfigToSettings(file, f);
    ConfigToSettings(cur, c);
    VuSettings m = f;
    int n = 0;
    size_t len = 0;
    AcquireSRWLockShared(&g_fileLock);
    const bool have = g_haveFile;
    for (const FileField &ff : kFileFields) {
        if (!have) break;
        bool keep = SameField(f, g_fileSettings, ff, true);   // not changed in the file: ours stays
        if (!keep) {
            for (int i = 0; i < g_heldN && !keep; ++i) keep = SameField(f, g_held[i], ff, false);
            if (keep && !SameField(f, c, ff, false)) {   // an older state of ours: the current one stays
                ++n;
                if (kept && len + 32 < keptSize) len += snprintf(kept + len, keptSize - len, "%s%s", len ? ", " : "", ff.name);
            }
        }
        if (keep) memcpy((char *)&m + ff.offset, (const char *)&c + ff.offset, ff.words * 4);
    }
    ReleaseSRWLockShared(&g_fileLock);
    if (have) SettingsToConfig(m, file);
    return n;
}

// Called with g_workLock held: from the render-thread tick, or from the worker thread while the
// compositor is not passing through the hooks.
void ControlTick()
{
    if (g_poses) {   // the app sends SteamVR's head poses only while they are of use
        const uint32_t want = g_cfg.headModel == 2 && g_cfg.enabled && g_cfg.mode == Mode::Temporal ? 1u : 0u;
        if (g_poses->wanted != want) g_poses->wanted = want;
        // ... and need not ask SteamVR for them while the compositor's own serve every run (an app of before 2026-12-03
        // asks all the same); it asks again as soon as a run falls back to them (CompositorPosesServe)
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const uint32_t paused = want && CompositorPosesServe(now.QuadPart) ? 1u : 0u;
        if (g_poses->paused != paused) {
            g_poses->paused = paused;
            static LONG said = 0;
            if (said < 20 && ++said)
                LOGI("control: %s", paused ? "the compositor's own poses serve every run: the app need not ask SteamVR for its records"
                                           : "a run falls back to the app's poses (or goes without): the app asks SteamVR for them again");
        }
    }
    if (!g_sh) return;
    int32_t seq = g_sh->settingsSeq;
    if (!(seq & 1) && seq != g_lastSettingsSeq) {
        VuSettings s;
        int32_t seen = 0;
        if (SeqRead(&g_sh->settingsSeq, &s, &g_sh->settings, sizeof(s), &seen)) {
            g_lastSettingsSeq = seen;
            Config nc;
            AcquireSRWLockShared(&g_cfgLock);
            nc = g_cfg;
            ReleaseSRWLockShared(&g_cfgLock);
            SettingsToConfig(s, nc);
            SanitizeConfig(nc);
            ApplyConfig(nc, "the vrUPscale app");
        }
    }
    int32_t cs = g_sh->commandSeq;
    if (cs != g_lastCmdSeq) {
        g_lastCmdSeq = cs;
        uint32_t cmd = g_sh->command;
        if (cmd == kVuCmdResetHistory) TemporalResetAll("requested by the vrUPscale app");
        else if (cmd == kVuCmdReloadIni) InterlockedExchange(&g_reloadRequested, 1);
        else if (cmd == kVuCmdCalibrateGaze) GazeStartCalibration("the vrUPscale app");
        else if (cmd == kVuCmdResolutionChanging) ContentHint("the vrUPscale app");
    }
    const DWORD now = GetTickCount();
    if (g_lastPublish == 0 || now - g_lastPublish >= 250) {
        g_lastPublish = now;
        Publish();
    }
}

} // namespace vu
