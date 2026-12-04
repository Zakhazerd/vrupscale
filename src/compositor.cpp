// The compositor's own record of each frame it shows ([temporal] poseSource). SteamVR's distortion vertex shader reads, at
// every draw of an eye, which entry of a small table describes the texture it samples: the game frame's id, the pose and
// projection the game rendered it with, and the pose the compositor warps it to (build\deep-2026-12-02\steamvr-shaders,
// distort_vs_reproject_*). That is each frame's exact render pose, with no app between and no question of timing.
//
// Read only (approved 2026-12-02): at an eye draw the vertex shader's constant buffers are asked for (VSGetConstantBuffers1
// or VSGetConstantBuffers: getters, no hook), and what SteamVR writes into those few buffers is copied as it is written
// (the Map / Unmap / UpdateSubresource / UpdateSubresource1 detours in hooks.cpp). Nothing of SteamVR's is written to.
//
// In the headset SteamVR copies the table of frames (cb2) at every refresh from a buffer that no hooked call writes
// (2026-12-03; a read back of it from the GPU showed every frame's pose there, changing only between SteamVR's command
// lists). Then the table is read on the GPU: before each run that needs it, that buffer is copied into one of ours and a
// pass of ours (POSE in temporal.hlsl) makes the run's parameters from it (CompPose::gpuTable, CompositorGpuTable); the
// CPU reads the rest (cb0, cb1, cb3) as before. SteamVR's pixel shader samples entry k's frame at t0..t2 (g_tScene[k]),
// which says which texture a table entry describes.
//
// Layout (the cbuffers of distort_vs_reproject_fv.asm, byte offsets):
//   cb0 DistortConstantBuffer_t: g_nEye 288, g_bSceneRotationOnlyReprojection 296
//   cb2 SceneTextureIndexConstantBuffer_t, 2800 B: g_nSceneTextureIndex 0; g_SceneTextureData[3] at 16 + 928 k: nFrameId +0,
//       nVsyncId +4, nPredictedVsyncId +8; eye[e] at +32 + 448 e: matProj +0, matInvProj +64, matRendered0 +128,
//       matRendered1 +192, matInvRendered0 +256, matInvRendered1 +320, matTexDetails +384
//   cb3 CompositorFrameInfoConstantBuffer_t: g_matCurrent0 0, g_nSceneTextureIndexFallback 384, g_nTargetVsyncId 388,
//       g_flReprojectNDCZ 392
//   cb1 FrameData_t: g_matInvFoveProj 0 (the display's inverse projection; read for [temporal] depthWarp: the depth of the
//       plane SteamVR's warp puts every point at), g_vScaleBias 64. In the session of 2026-12-04 one 192 B buffer for both
//       eyes that nothing the hooks see writes: then it is read back from the GPU (CompositorCb1Tick)
// The shader takes entry g_nSceneTextureIndex, or the fallback when that entry's nPredictedVsyncId isn't g_nTargetVsyncId.
// It maps the display's NDC (2u - 1, 1 - 2v, z, 1) at z = 0.99999 when rotation-only, else at g_flReprojectNDCZ, through
// g_matInvFoveProj (to the display's eye space, divided by w: for a projection the depth there goes by z alone, through
// its [10] [11] [14] [15]), g_matCurrent0 (to the tracking space), the entry's matInvRendered0 (to the rendered eye) and
// matProj. A matrix's four registers are
// its rows in v' = v M (x reg0 + y reg1 + z reg2 + w reg3): an eye-to-world matrix holds the eye's axes in reg0..2 and its
// position in reg3. Everything is checked before it is used (see Decode); what fails falls back to the app's poses.
#include "internal.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace vu {

volatile LONG g_cbWatchOn = 0;
ID3D11Resource *volatile g_cbWatch[kCbWatch] = {};

namespace {

// SteamVR may fill the buffers the draws bind by a GPU copy from another buffer (the headset, 2026-12-02: "filled by a GPU
// copy"). Such a buffer that feeds them ("a feeder") is watched too, from its first copy on: at its writes, the part of it
// its copies have taken is copied, and a copy carries that part over into the bound buffer's copy. Each copy keeps which of
// its 16-byte constants hold what was last written, so a draw reads only what is known.
constexpr UINT kCbBytes = 4096;          // the most of a buffer the draws bind kept (the three hold 304, 2800 and 400 bytes)
constexpr UINT kFeedBytes = 65536;       // the most of a feeder kept
constexpr UINT kFeedSpan = 16384;        // the most of a feeder read at one of its writes: the part its copies took
constexpr UINT kCb0Need = 300, kCb2Need = 2800, kCb3Need = 396;

struct Shadow {
    ID3D11Buffer *buf;                    // held (AddRef) while watched; g_cbWatch[i] is the same object
    D3D11_BUFFER_DESC desc;
    uint8_t *data;                        // its first `cap` bytes as last written (malloc'd)
    UINT cap;
    uint64_t known[kFeedBytes / 16 / 64]; // which of data's 16-byte constants hold what was last written
    uint32_t seq;                         // writes (and copies carried over) copied
    uint32_t methods;                     // bits: 1 Map(WRITE_DISCARD), 2 Map(other write), 4 UpdateSubresource, 8 Update-
                                          // Subresource1, 16 a GPU copy into it, 32 one whose bytes came from a feeder's copy
    uint32_t ctxKinds;                    // its writes: 1 on the immediate context, 2 on a deferred one
    uint32_t copyKinds;                   // copies into it: 1 CopyResource, 2 CopySubresourceRegion(1); 4 on the immediate
                                          // context, 8 on a deferred one
    uint32_t lateWrites;                  // writes on the immediate context after a draw reading it was recorded on a
                                          // deferred context (and before the next such draw): late latching
    uint32_t wrImm;                       // its last 32 writes, the newest in bit 0: 1 = on the immediate context
    bool lastCopy;                        // what filled it last was a GPU copy (CbNoteCopy), not a write of its own
    bool feeder;                          // watched because it is copied into a watched buffer, not bound at the draws
    bool lastDrawDeferred;                // the last draw that read it was recorded on a deferred context
    bool logged;
    int fedBy;                            // the slot of the buffer the last copy into it came from; -1 none, or not a buffer
    UINT fromLo, fromHi, toLo;            // that copy: bytes [fromLo, fromHi) of fedBy's buffer, put at toLo of this one
    UINT hotLo, hotHi;                    // a feeder: the bytes its copies have taken, from the first to the last of them
    bool hot;                             // ... once there was one
    uint32_t spread;                      // a feeder: writes not read, its copies' bytes spreading over more than kFeedSpan
    LONGLONG lastUse;
    uint32_t uses;                        // draws (and copies) it was found at since it is watched
};
Shadow g_sh[kCbWatch];
SRWLOCK g_shLock = SRWLOCK_INIT;

struct PendingMap {
    ID3D11DeviceContext *ctx;
    ID3D11Resource *r;
    void *ptr;
    UINT type;
};
PendingMap g_pend[16];                    // under g_shLock

volatile LONG g_wanted = 0;               // CompositorTick: the settings want the reader
volatile LONG g_watch = 0;                // ... or Translation is on: its captures read the frame's pose (capture.cpp)

// what the log has said once (each reason, once per session)
volatile LONG g_saidReason[16] = {};
volatile LONG g_saidCase = 0, g_saidLate[kCbWatch] = {};

// counts for the stats line
volatile LONG g_draws = 0, g_good = 0, g_newFrames = 0, g_fail = 0, g_runsComp = 0, g_runsApp = 0, g_runsNone = 0, g_switches = 0,
              g_waits = 0, g_copyCarried = 0, g_copyLost = 0;
// since the reader was last switched on: draws read right, and draws that failed before any was (the failure is said once
// it lasts: the first draws after a buffer is found have nothing of it yet)
volatile LONG g_goodEver = 0, g_failEver = 0;
// Late latching (CompositorLatch): runs whose cb3 was written again on the immediate context after their draw was recorded,
// and taken as written then; runs where it was written again, but on deferred contexts too lately (whose write it was
// can't be told: kept as recorded); runs where what was written then didn't read right (kept as recorded). g_latchSeen: it
// happens (until 2000 runs in a row saw none of it); g_latchQuiet counts those.
volatile LONG g_latched = 0, g_latchKept = 0, g_latchBad = 0, g_latchSeen = 0, g_latchQuiet = 0, g_saidLatch = 0;

// The table of frames on the GPU (the headset, 2026-12-03: cb2 copied at every refresh from a buffer nothing is seen
// writing; a read back of it showed every frame's pose there): the buffer it is copied from (held) and where in it the table
// starts, for POSE (temporal.hlsl) to read before each run that needs it. Under g_shLock.
ID3D11Buffer *g_tableSrc = nullptr;
UINT g_tableOff = 0;
volatile LONG g_gpuDraws = 0, g_gpuEver = 0, g_saidGpu = 0;
// POSE's counts (CompositorNoteGpu, on the render thread): what changed since the last stats line, summed over the devices
// (each device's last read is its own: DevState::poseStatsPrev). g_gpuEpoch moves on whenever the reader lets go of
// everything, which voids a device's verdict on the table from before (temporal.cpp's PoseTableOk).
constexpr int kGpuWords = 44;
uint32_t g_gpuAcc[kGpuWords] = {};
// [temporal] shownOnly's verdict: a stream held a new frame until the wait ran out, since the start (CompositorNoteHoldRanOut)
volatile LONG g_holdRanOut = 0;
bool g_gpuSaidRead = false, g_gpuSaidWhy[8] = {};
volatile LONG g_gpuEpoch = 1;

int FindSlot(ID3D11Resource *r)
{
    for (int i = 0; i < kCbWatch; ++i)
        if (g_sh[i].buf && (ID3D11Resource *)g_sh[i].buf == r) return i;
    return -1;
}

// Slot i given up (caller holds g_shLock exclusively)
void Drop(int i)
{
    g_cbWatch[i] = nullptr;
    if (g_sh[i].buf) DeferRelease(g_sh[i].buf);
    free(g_sh[i].data);
    memset(&g_sh[i], 0, sizeof(g_sh[i]));
    g_sh[i].fedBy = -1;
    for (int k = 0; k < kCbWatch; ++k)
        if (g_sh[k].fedBy == i) g_sh[k].fedBy = -1;
}

void RbStop();   // (the GPU readback, below)
void C1Stop();   // (cb1 read back from the GPU, below)

void ReleaseAll()
{
    AcquireSRWLockExclusive(&g_shLock);
    InterlockedExchange(&g_cbWatchOn, 0);
    for (int i = 0; i < kCbWatch; ++i) Drop(i);
    memset(g_pend, 0, sizeof(g_pend));
    if (g_tableSrc) DeferRelease(g_tableSrc);
    g_tableSrc = nullptr;
    ReleaseSRWLockExclusive(&g_shLock);
    C1Stop();
    InterlockedExchange(&g_goodEver, 0);
    InterlockedExchange(&g_failEver, 0);
    InterlockedExchange(&g_gpuEver, 0);
    InterlockedIncrement(&g_gpuEpoch);   // (no warp planned on the table until POSE's counts say it reads right again)
    InterlockedExchange(&g_latchSeen, 0);
    InterlockedExchange(&g_latchQuiet, 0);
    RbStop();
}

// Which constants of a copy hold what was last written: [at, at + n) now does (k: the constants it covers whole, and the
// last one if it reaches the end) or may not (!k: every constant it touches)
void SetKnown(Shadow &s, UINT at, UINT n, bool k)
{
    const UINT lim = (s.cap + 15) / 16;
    UINT a = k ? (at + 15) / 16 : at / 16;
    UINT b = k ? (at + n >= s.cap ? lim : (at + n) / 16) : (at + n + 15) / 16;
    if (b > lim) b = lim;
    for (UINT c = a; c < b; ++c) {
        if (k) s.known[c >> 6] |= 1ull << (c & 63);
        else s.known[c >> 6] &= ~(1ull << (c & 63));
    }
}

bool Known(const Shadow &s, UINT at, UINT n)
{
    if (!s.data || at + n > s.cap) return false;
    for (UINT c = at / 16; c < (at + n + 15) / 16; ++c)
        if (!((s.known[c >> 6] >> (c & 63)) & 1)) return false;
    return true;
}

// A feeder's bytes its copies have taken: [lo, hi), within what is kept of it. All of them since it was found, so that a
// buffer SteamVR writes in turns (a ring) is read wherever its next copy takes from.
void HotRange(const Shadow &s, UINT &lo, UINT &hi)
{
    lo = s.hot ? s.hotLo : 0;
    hi = s.hot ? s.hotHi : 0;
    if (hi > s.cap) hi = s.cap;
    if (lo > hi) lo = hi;
}

const char *UsageName(D3D11_USAGE u)
{
    return u == D3D11_USAGE_DYNAMIC ? "dynamic" : (u == D3D11_USAGE_DEFAULT ? "default" : (u == D3D11_USAGE_IMMUTABLE ? "immutable" : "staging"));
}

void SayOnce(int reason, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void SayOnce(int reason, const char *fmt, ...)
{
    if (reason < 0 || reason >= 16 || InterlockedExchange(&g_saidReason[reason], 1)) return;
    char msg[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    LOGI("compositor poses: %s", msg);
}

// A buffer watched from now on (held), its shadow's index; -1 if there is none: one the draw binds, or (feeder) one copied
// into a watched buffer, which keeps slot `avoid`. Caller holds g_shLock exclusively.
int Watch(ID3D11Buffer *b, LONGLONG now, bool feeder = false, int avoid = -1)
{
    if (!b) return -1;
    int i = FindSlot(b);
    if (i < 0) {
        int oldest = -1;
        for (int k = 0; k < kCbWatch; ++k) {
            if (k == avoid) continue;
            if (!g_sh[k].buf) { oldest = k; break; }
            if (oldest < 0 || g_sh[k].lastUse < g_sh[oldest].lastUse) oldest = k;
        }
        D3D11_BUFFER_DESC d;
        b->GetDesc(&d);
        const UINT most = feeder ? kFeedBytes : kCbBytes, cap = d.ByteWidth < most ? d.ByteWidth : most;
        uint8_t *data = oldest >= 0 ? (uint8_t *)malloc(cap ? cap : 16) : nullptr;
        if (!data) return -1;
        i = oldest;
        Drop(i);
        b->AddRef();
        Shadow &s = g_sh[i];
        s.buf = b;
        s.desc = d;
        s.data = data;
        s.cap = cap;
        s.feeder = feeder;
        g_cbWatch[i] = b;
        InterlockedExchange(&g_cbWatchOn, 1);
    } else if (!feeder) {
        g_sh[i].feeder = false;   // (a feeder the draws bind too: read whole at its writes from now on)
    }
    g_sh[i].lastUse = now;
    if (g_sh[i].uses < 0xffffffffu) g_sh[i].uses++;
    return i;
}

// The bytes a draw reads of shadow i through the window it bound (VSSetConstantBuffers1's first and count, in 16-byte
// constants; 0 and 0 for the whole buffer): at least `need` of them, if they hold what was last written
const uint8_t *Bytes(int i, UINT first, UINT num, UINT need)
{
    if (i < 0) return nullptr;
    const UINT off = first * 16;
    if (off + need > g_sh[i].desc.ByteWidth || !Known(g_sh[i], off, need)) return nullptr;
    if (num && num * 16 < need) return nullptr;
    return g_sh[i].data + off;
}

const char *CtxText(uint32_t kinds)   // (bits: 1 the immediate context, 2 a deferred one)
{
    return (kinds & 3) == 3 ? "the immediate context and a deferred one" : ((kinds & 1) ? "the immediate context" : ((kinds & 2) ? "a deferred context" : "no context yet"));
}

// How shadow i is written, for the log: " Map(WRITE_DISCARD) UpdateSubresource ..."
void WrittenBy(const Shadow &s, char *out, size_t n)
{
    snprintf(out, n, "%s%s%s%s%s%s", (s.methods & 1) ? " Map(WRITE_DISCARD)" : "", (s.methods & 2) ? " Map(another write)" : "",
             (s.methods & 4) ? " UpdateSubresource" : "", (s.methods & 8) ? " UpdateSubresource1" : "",
             (s.methods & 32) ? " a copy from a buffer written on the CPU" : ((s.methods & 16) ? " a GPU copy" : ""),
             (s.methods & 63) ? "" : " nothing seen yet");
}

// A line for the log on how bound buffer i is filled by copies, and what came through them (cbN: its slots)
void LogCopies(int i, const char *cbN)
{
    const Shadow &d = g_sh[i];
    if (!(d.methods & 16)) return;
    const char *how = (d.copyKinds & 3) == 3 ? "CopyResource and CopySubresourceRegion" : ((d.copyKinds & 1) ? "CopyResource" : "CopySubresourceRegion");
    const char *on = CtxText((d.copyKinds >> 2) & 3);
    if (d.fedBy < 0) {
        LOGI("compositor poses:   %s is filled by %s on %s from something that isn't a buffer (or itself): not followed", cbN, how, on);
        return;
    }
    const Shadow &f = g_sh[d.fedBy];
    char by[160];
    WrittenBy(f, by, sizeof(by));
    UINT lo, hi;
    HotRange(f, lo, hi);
    LOGI("compositor poses:   %s is filled by %s on %s from %p: %u B, %s, cpu 0x%x, bind 0x%x; the last copy took its bytes %u..%u "
         "into %u; that buffer is written by%s on %s (%u writes; its copies have taken bytes %u..%u%s)",
         cbN, how, on, (void *)f.buf, f.desc.ByteWidth, UsageName(f.desc.Usage), f.desc.CPUAccessFlags, f.desc.BindFlags, d.fromLo,
         d.fromHi, d.toLo, by, CtxText(f.ctxKinds), f.seq, lo, hi, f.spread ? ", too far apart to be read at its writes" : "");
}

// A 4x4 at p (registers = rows of v' = v M) as world-from-eye rows of 4 (the axes' components, the position in the fourth),
// if it is a rigid transform: rotation part orthonormal with det +1, reg0..2.w 0, reg3.w 1.
bool Rigid(const float *m, float out[12], double *err)
{
    double e = fabs(m[3]) + fabs(m[7]) + fabs(m[11]) + fabs(m[15] - 1.0);
    for (int a = 0; a < 3; ++a)
        for (int b = 0; b < 3; ++b) {
            double d = (double)m[a * 4] * m[b * 4] + (double)m[a * 4 + 1] * m[b * 4 + 1] + (double)m[a * 4 + 2] * m[b * 4 + 2];
            e = fmax(e, fabs(d - (a == b ? 1.0 : 0.0)));
        }
    const double det = (double)m[0] * ((double)m[5] * m[10] - (double)m[6] * m[9]) - (double)m[1] * ((double)m[4] * m[10] - (double)m[6] * m[8]) +
                       (double)m[2] * ((double)m[4] * m[9] - (double)m[5] * m[8]);
    if (err) *err = e;
    if (!(e < 2e-3) || !(det > 0.99 && det < 1.01)) return false;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) out[i * 4 + j] = m[j * 4 + i];   // R[i][j] = reg_j[i]
        out[i * 4 + 3] = m[12 + i];
    }
    return true;
}

float F32(const uint8_t *p, UINT off)
{
    float v;
    memcpy(&v, p + off, 4);
    return v;
}
uint32_t U32(const uint8_t *p, UINT off)
{
    uint32_t v;
    memcpy(&v, p + off, 4);
    return v;
}

// ---- the GPU readback of cb2's source (a diagnostic, 2026-12-03) ----------------------------------------------------------
// In the headset cb2 was copied at every refresh, on a deferred context, from a 2800 B default constant buffer that no hooked
// call wrote, so nothing of it could be read. Once the reader has failed that way (said after 150 draws), for a minute: around
// each command list the compositor executes on its immediate context (at most one every 4 ms), the buffer copied into cb2 is
// copied on the GPU into a staging buffer of our own before the list and after it, and cb2 after it; they are read back once
// the GPU is done with them (Map with DO_NOT_WAIT: never waiting), and once a second the log says whether they change and
// what they decode to. Our copies read SteamVR's buffers; nothing of SteamVR's is written.
constexpr int kRb = 16;
struct RbSlot {
    ID3D11Buffer *st[3];   // the source before the command list, the source after it, cb2 after it (staging, ours)
    bool busy;             // copies issued, not read back yet
    uint32_t seq;
    LONGLONG issued;
};
struct RbAgg {
    int n, changedBetween, changedWithin, cb2Same, valid, badIndex, shownChanges;
    double delaySum, delayMax;
    uint32_t index, frame, vsync, predicted;
    float pos[3];
};
SRWLOCK g_rbLock = SRWLOCK_INIT;
volatile LONG g_rbOn = 0;
ID3D11Buffer *g_rbSrc = nullptr, *g_rbCb2 = nullptr;   // held while on
RbSlot g_rb[kRb];
int g_rbOpen = -1;                                       // the slot whose "before" copy is issued, waiting for its others
uint32_t g_rbSeq = 0;
LONGLONG g_rbStart = 0, g_rbLastIssue = 0, g_rbLastLog = 0;
RbAgg g_rbAgg;
bool g_rbHavePrev = false, g_rbFirstSaid = false;
uint64_t g_rbPrevHash = 0;
uint32_t g_rbPrevFrame = 0;

uint64_t Fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

void RbStopLocked()   // (caller holds g_rbLock)
{
    for (auto &s : g_rb) {
        for (auto &b : s.st)
            if (b) DeferRelease(b), b = nullptr;
        s.busy = false;
    }
    if (g_rbSrc) DeferRelease(g_rbSrc), g_rbSrc = nullptr;
    if (g_rbCb2) DeferRelease(g_rbCb2), g_rbCb2 = nullptr;
    g_rbOpen = -1;
    InterlockedExchange(&g_rbOn, 0);
}

void RbStop()
{
    AcquireSRWLockExclusive(&g_rbLock);
    RbStopLocked();
    ReleaseSRWLockExclusive(&g_rbLock);
}

void RbStart(ID3D11Buffer *cb2, ID3D11Buffer *src)
{
    if (!cb2 || !src) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    AcquireSRWLockExclusive(&g_rbLock);
    if (!g_rbOn) {
        RbStopLocked();
        g_rbSrc = src;
        g_rbSrc->AddRef();
        g_rbCb2 = cb2;
        g_rbCb2->AddRef();
        g_rbStart = g_rbLastLog = now.QuadPart;
        g_rbLastIssue = 0;
        memset(&g_rbAgg, 0, sizeof(g_rbAgg));
        g_rbHavePrev = g_rbFirstSaid = false;
        InterlockedExchange(&g_rbOn, 1);
        LOGI("compositor poses: for a minute, cb2 and the buffer copied into it are read back from the GPU around each command "
             "list (a diagnostic: does it hold the frames' poses, and does it change)");
    }
    ReleaseSRWLockExclusive(&g_rbLock);
}

// Entry k of a table read back: its ids (nFrameId, nVsyncId, nPredictedVsyncId), eye 0's position; true if both eyes'
// matRendered0 are rigid and matInvRendered0 their inverses
bool RbEntry(const uint8_t *b, uint32_t k, uint32_t ids[3], float pos[3])
{
    const UINT e = 16 + 928 * k;
    for (int i = 0; i < 3; ++i) ids[i] = U32(b, e + 4 * i);
    bool ok = true;
    for (int eye = 0; eye < 2; ++eye) {
        const UINT o = e + 32 + 448 * eye;
        float m[16], inv[16], r[12];
        memcpy(m, b + o + 128, 64);
        memcpy(inv, b + o + 256, 64);
        if (eye == 0) memcpy(pos, m + 12, 12);
        double err = 0, worst = 0;
        if (!Rigid(m, r, &err)) ok = false;
        for (int i = 0; i < 4; ++i)   // m inv = I (v' = v M)
            for (int j = 0; j < 4; ++j) {
                double s = 0;
                for (int t = 0; t < 4; ++t) s += (double)m[i * 4 + t] * inv[t * 4 + j];
                worst = fmax(worst, fabs(s - (i == j ? 1.0 : 0.0)));
            }
        if (!(worst < 1e-2)) ok = false;
    }
    return ok;
}

// One read back: the source before and after a command list, cb2 after it (caller holds g_rbLock)
void RbNote(const uint8_t *pre, const uint8_t *post, const uint8_t *cb2, double delayMs)
{
    RbAgg &a = g_rbAgg;
    const uint64_t hPre = Fnv(pre, kCb2Need), hPost = Fnv(post, kCb2Need);
    a.n++;
    a.delaySum += delayMs;
    a.delayMax = fmax(a.delayMax, delayMs);
    if (g_rbHavePrev && hPost != g_rbPrevHash) a.changedBetween++;
    if (hPre != hPost) a.changedWithin++;
    if (memcmp(post, cb2, kCb2Need) == 0) a.cb2Same++;
    const uint32_t index = U32(post, 0);
    if (index <= 2) {
        uint32_t ids[3] = {};
        float pos[3] = {};
        if (RbEntry(post, index, ids, pos)) a.valid++;
        if (g_rbHavePrev && ids[0] != g_rbPrevFrame) a.shownChanges++;
        a.index = index;
        a.frame = ids[0];
        a.vsync = ids[1];
        a.predicted = ids[2];
        memcpy(a.pos, pos, sizeof(pos));
        g_rbPrevFrame = ids[0];
    } else {
        a.badIndex++;
    }
    g_rbPrevHash = hPost;
    g_rbHavePrev = true;
    if (!g_rbFirstSaid) {   // the first one in full: every entry, and the bytes it starts with
        g_rbFirstSaid = true;
        char hex[3 * 48 + 1] = "", ent[400] = "";
        for (int i = 0; i < 48; ++i) snprintf(hex + 3 * i, 4, "%02x ", post[i]);
        int len = 0;
        for (uint32_t k = 0; k < 3 && len < (int)sizeof(ent); ++k) {
            uint32_t id[3] = {};
            float p[3] = {};
            const bool ok = RbEntry(post, k, id, p);
            len += snprintf(ent + len, sizeof(ent) - len, "%s[%u] frame %u, vsync %u, predicted %u, %s, eye 0 at %.3f %.3f %.3f",
                            k ? "; " : "", k, id[0], id[1], id[2], ok ? "rigid" : "not rigid", p[0], p[1], p[2]);
        }
        LOGI("compositor poses:   read back first: index %u; %s; it starts %s", index, ent, hex);
    }
}

enum Reason { kNoBuffers = 0, kNotWritten, kCopied, kIndex, kEye, kRendered, kInverse, kProj, kProjApp, kCurrent, kFarApart };

// ---- cb1 read back from the GPU (2026-12-04) ------------------------------------------------------------------------------
// In the headset session of 2026-12-04 (SteamVR 2.19.6, motion smoothing off) the warp is at one plane (g_flReprojectNDCZ
// 0.95009, not turning only), whose depth comes from cb1's g_matInvFoveProj; and cb1 (192 B, default, one buffer for both
// eyes) is written by nothing the hooks see: made with its bytes, it seems, or written before it was found. Its bytes were
// never known, and depthWarp planned nothing for 3 h 20 min. Where a draw's cb1 isn't known that way, it is read from the
// GPU: on the immediate context (CompositorCb1Tick, from the render tick) the buffer is copied into a staging buffer of
// ours, which is mapped without waiting (DO_NOT_WAIT) a refresh or two later; the draws after it take those bytes as cb1's.
// A buffer the draws bind for the first time is read at once, one they keep using again every 5 s, in case SteamVR changes
// it. Our copy only reads SteamVR's buffer; nothing of SteamVR's is written.
constexpr UINT kC1Most = 1024;        // the largest cb1 read back (SteamVR's is 192 B)
constexpr int kC1 = 4;                // cb1 buffers kept track of (SteamVR had one, for both eyes)
struct C1Entry {
    ID3D11Buffer *buf;                // SteamVR's cb1 (held)
    ID3D11Buffer *stage;              // ours: staging, CPU read, buf's size
    UINT size;                        // buf's size
    bool busy, have, used, failed;    // a copy in flight; bytes read back; the draws took them since; given up
    int reads;                        // read backs done
    LONGLONG asked, issued, read;     // (QPC) first asked for by a draw, the copy in flight issued, the last read back
    float z;                          // the NDC z the last draw that asked for it goes by (for the log)
    uint8_t bytes[kC1Most];
};
SRWLOCK g_c1Lock = SRWLOCK_INIT;      // (taken inside g_shLock at the draws; alone at the tick)
C1Entry g_c1[kC1];
volatile LONG g_c1On = 0;             // an entry exists: the tick has something to do
int g_c1Said = 0;                     // lines in the log about it so far (at most 12; under g_c1Lock)

// The depth along the display's axis (m) of the display's NDC (0, 0, z, 1) through g_matInvFoveProj, from its [10] [11]
// [14] [15] (c); -1 if it is none
double PlaneDepth(const float c[4], double z)
{
    const double pz = z * c[0] + c[2], pw = z * c[1] + c[3];
    return fabs(pw) > 1e-12 ? -pz / pw : -1.0;
}

void C1Release(C1Entry &e)   // (caller holds g_c1Lock)
{
    if (e.buf) DeferRelease(e.buf);
    if (e.stage) DeferRelease(e.stage);
    memset(&e, 0, sizeof(e));
}

void C1Stop()
{
    AcquireSRWLockExclusive(&g_c1Lock);
    for (auto &e : g_c1) C1Release(e);
    InterlockedExchange(&g_c1On, 0);
    ReleaseSRWLockExclusive(&g_c1Lock);
}

// For a draw that binds cb1 b whose bytes aren't known from its writes: [off, off + 64) as read back from the GPU into dst
// (1), asked for (2: the tick reads it back), or not to be had (0). z: the NDC z the draw's shader goes by (for the log).
int C1Bytes(ID3D11Buffer *b, UINT off, UINT num, float z, uint8_t *dst)
{
    if (!b || (num && num * 16 < 64)) return 0;
    AcquireSRWLockExclusive(&g_c1Lock);
    int k = -1, freeK = -1, oldK = -1;
    for (int i = 0; i < kC1 && k < 0; ++i) {
        if (g_c1[i].buf == b) k = i;
        else if (!g_c1[i].buf) freeK = freeK < 0 ? i : freeK;
        else if (oldK < 0 || g_c1[i].asked < g_c1[oldK].asked) oldK = i;
    }
    if (k < 0) {   // a buffer not read yet: an entry of its own (the one asked for first given up if none is free)
        k = freeK >= 0 ? freeK : oldK;
        C1Entry &e = g_c1[k];
        C1Release(e);
        D3D11_BUFFER_DESC d = {};
        b->GetDesc(&d);
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        b->AddRef();
        e.buf = b;
        e.size = d.ByteWidth;
        e.asked = t.QuadPart;
        e.failed = d.ByteWidth > kC1Most;
        if (g_c1Said < 12) {
            ++g_c1Said;
            LOGI("compositor poses: cb1 %p (%u B, %s, cpu 0x%x) is written by nothing seen here: %s", (void *)b, d.ByteWidth,
                 UsageName(d.Usage), d.CPUAccessFlags, e.failed ? "too large to be read back from the GPU (the plane SteamVR's warp uses stays unknown)"
                                                               : "it is read back from the GPU (a copy into a buffer of ours) for the plane SteamVR's warp uses");
        }
        InterlockedExchange(&g_c1On, 1);
    }
    C1Entry &e = g_c1[k];
    e.z = z;
    int r = 0;
    if (e.have && off + 64 <= e.size) {
        memcpy(dst, e.bytes + off, 64);
        e.used = true;
        r = 1;
    } else if (!e.have && !e.failed) {
        r = 2;
    }
    ReleaseSRWLockExclusive(&g_c1Lock);
    return r;
}

// out.planeKnown and out.planeW from out.planeCoef (cb1's) at the z the shader goes by: 0.99999 turning only, else
// g_flReprojectNDCZ (out.rotationOnly, out.reprojectZ)
void PlaneFrom(CompPose &out)
{
    const double depth = PlaneDepth(out.planeCoef, out.rotationOnly ? 0.99999 : (double)out.reprojectZ);
    out.planeKnown = out.rotationOnly;
    out.planeW = 0.0f;
    if (depth > 0.01 && depth < 1e7) {
        out.planeKnown = true;
        out.planeW = (float)(1.0 / depth);
    }
}

// The plane SteamVR's warp puts every point at: the display's NDC (0, 0, z) through g_matInvFoveProj, its depth along the
// display's axis (z: 0.99999 turning only, else g_flReprojectNDCZ; without cb1, turning only is taken as far). cb1's bytes
// from its writes; or, once it is still without them at its fourth draw (a write before it was found isn't seen, the next
// may be), read back from the GPU (C1Bytes). out.rotationOnly and out.reprojectZ are set. Caller holds g_shLock.
void Plane(int s1, const UINT *first, const UINT *num, CompPose &out)
{
    out.planeKnown = out.rotationOnly;
    out.planeW = 0.0f;
    out.planeCb1 = out.planeAsked = false;
    const uint8_t *c1 = Bytes(s1, first[1], num[1], 64);
    uint8_t gpu[64];
    if (!c1 && s1 >= 0) {
        if (g_sh[s1].uses < 4) {
            out.planeAsked = true;   // (just found: its next write may yet be seen)
        } else {
            const int r = C1Bytes(g_sh[s1].buf, first[1] * 16, num[1], out.rotationOnly ? 0.99999f : out.reprojectZ, gpu);
            if (r == 1) c1 = gpu;
            out.planeAsked = r == 2;
        }
    }
    if (!c1) return;
    float ip[16];
    memcpy(ip, c1, 64);
    out.planeCoef[0] = ip[10];
    out.planeCoef[1] = ip[11];
    out.planeCoef[2] = ip[14];
    out.planeCoef[3] = ip[15];
    out.planeCb1 = true;
    PlaneFrom(out);
}

// cb2 holds, where the draw reads its table, what a GPU copy took from another buffer that the CPU isn't seen writing (its
// bytes aren't known here): then that buffer, and where the table starts in it, are where the GPU reads the table from
// (g_tableSrc, g_tableOff; CompositorGpuTable). Caller holds g_shLock exclusively.
bool GpuTable(int s2, UINT first, UINT num)
{
    if (s2 < 0) return false;
    const Shadow &d = g_sh[s2];
    if (!(d.methods & 16) || d.fedBy < 0 || (num && num * 16 < kCb2Need)) return false;
    const Shadow &f = g_sh[d.fedBy];
    const UINT at = first * 16;   // (the table's start in cb2: the window the draw bound)
    if (!f.buf || at < d.toLo || at + kCb2Need > d.toLo + (d.fromHi - d.fromLo)) return false;   // (the copy covers it)
    const UINT off = d.fromLo + (at - d.toLo);
    if (off + kCb2Need > f.desc.ByteWidth) return false;
    if (g_tableSrc != f.buf) {
        if (g_tableSrc) DeferRelease(g_tableSrc);
        g_tableSrc = f.buf;
        g_tableSrc->AddRef();
    }
    g_tableOff = off;
    return true;
}

// Where the bytes a draw reads of shadow i (through the window it bound, from constant `first`; `need` of them) are written
// on the CPU: the buffer itself, or, when what filled it last was a GPU copy from a buffer that is followed, that buffer and
// where in it. With that buffer's writes so far, a run can tell later whether they were written again after the draw was
// recorded (CompositorLatch). False: nowhere that is watched. Caller holds g_shLock.
bool Source(int i, UINT first, UINT need, const void *&buf, uint32_t &off, uint32_t &seq)
{
    if (i < 0) return false;
    const Shadow &d = g_sh[i];
    const UINT at = first * 16;
    if (d.lastCopy) {
        if (d.fedBy < 0) return false;
        const Shadow &f = g_sh[d.fedBy];
        if (!f.buf || at < d.toLo || at + need > d.toLo + (d.fromHi - d.fromLo)) return false;
        buf = f.buf;
        off = d.fromLo + (at - d.toLo);
        seq = f.seq;
        return true;
    }
    buf = d.buf;
    off = at;
    seq = d.seq;
    return true;
}

// Entry k of the table at c2, eye's part of it, checked as far as the entry goes by itself: matRendered0 rigid and
// matInvRendered0 its inverse, matProj an OpenVR projection whose tangents are the app's. Its frame id and the vsync it was
// predicted for are taken whatever the checks say (the shader goes by them). False with why (and, with `say`, a line in the
// log, once per reason) if a check fails.
bool DecodeEntry(const uint8_t *c2, uint32_t k, uint32_t eye, CompPose::Cand &c, int &why, bool say)
{
    const UINT eb = 16 + k * 928, ob = eb + 32 + eye * 448;
    c.ok = false;
    c.frameId = U32(c2, eb);
    c.predicted = U32(c2, eb + 8);
    float m[16], inv[16], pm[16];
    memcpy(m, c2 + ob + 128, 64);
    memcpy(inv, c2 + ob + 256, 64);
    memcpy(pm, c2 + ob, 64);
    double err = 0;
    if (!Rigid(m, c.render, &err)) {
        why = kRendered;
        if (say)
            SayOnce(kRendered, "matRendered0 is not a rigid transform as read (off by %.2g; reg3 %.3f %.3f %.3f %.3f): the matrix "
                               "convention or the layout differ", err, m[12], m[13], m[14], m[15]);
        return false;
    }
    {   // matRendered0 matInvRendered0 = I (v M M^-1 = v)
        double e = 0;
        for (int a = 0; a < 4; ++a)
            for (int b = 0; b < 4; ++b) {
                double d = 0;
                for (int t = 0; t < 4; ++t) d += (double)m[a * 4 + t] * inv[t * 4 + b];
                e = fmax(e, fabs(d - (a == b ? 1.0 : 0.0)));
            }
        if (!(e < 2e-3)) {
            why = kInverse;
            if (say) SayOnce(kInverse, "matRendered0 and matInvRendered0 are not each other's inverse (off by %.2g)", e);
            return false;
        }
    }
    // matProj: reg0.x 2/(r-l), reg1.y 2/(b-t), reg2 ((r+l)/(r-l), (b+t)/(b-t), ., -1) (OpenVR's projection, transposed)
    if (!(fabs(pm[11] + 1.0f) < 1e-3f) || !(pm[0] > 0.0f) || !(fabs(pm[5]) > 1e-6f) || fabs(pm[1]) + fabs(pm[4]) > 1e-4f) {
        why = kProj;
        if (say)
            SayOnce(kProj, "matProj is not an OpenVR projection as read (reg0 %.4f %.4f, reg1.y %.4f, reg2 %.4f %.4f %.4f %.4f)", pm[0],
                    pm[1], pm[5], pm[8], pm[9], pm[10], pm[11]);
        return false;
    }
    c.proj[0] = (pm[8] - 1.0f) / pm[0];
    c.proj[1] = (pm[8] + 1.0f) / pm[0];
    c.proj[2] = (pm[9] - 1.0f) / pm[5];
    c.proj[3] = (pm[9] + 1.0f) / pm[5];
    {   // the same as the app's (SteamVR's GetProjectionRaw, which the app sends): within 1% of the span
        const float *pj = g_cfg.eyeProj + eye * 4;
        if (pj[1] > pj[0]) {
            const float sx = pj[1] - pj[0], sy = fabsf(pj[3] - pj[2]);
            if (fabsf(c.proj[0] - pj[0]) > 0.01f * sx || fabsf(c.proj[1] - pj[1]) > 0.01f * sx || fabsf(c.proj[2] - pj[2]) > 0.01f * sy ||
                fabsf(c.proj[3] - pj[3]) > 0.01f * sy) {
                why = kProjApp;
                if (say)
                    SayOnce(kProjApp, "eye %u's matProj gives tangents %.4f %.4f %.4f %.4f, the app's projection %.4f %.4f %.4f %.4f", eye,
                            c.proj[0], c.proj[1], c.proj[2], c.proj[3], pj[0], pj[1], pj[2], pj[3]);
                return false;
            }
        }
    }
    c.ok = true;
    return true;
}

// The entry the shader shows, of those read at the draw (out.cand): the index, or the fallback when the index's entry
// wasn't predicted for the target vsync; into out (its frame, render pose and projection), with the eye it is turned to
// (out.current) checked against it. False with why if that entry failed its checks, or the two eyes are over 25 cm apart.
bool TakeEntry(CompPose &out, int &why, double *apart)
{
    if (out.index > 2 || out.fallback > 2) { why = kIndex; return false; }
    const uint32_t entry = out.cand[out.index].predicted != out.target ? out.fallback : out.index;
    const CompPose::Cand &c = out.cand[entry];
    out.entry = (int)entry;
    if (!c.ok) { why = kRendered; return false; }
    memcpy(out.render, c.render, sizeof(out.render));
    memcpy(out.proj, c.proj, sizeof(out.proj));
    out.frameId = c.frameId;
    // the eye it warps to is near the eye the frame was rendered from
    const double dx = out.current[3] - out.render[3], dy = out.current[7] - out.render[7], dz = out.current[11] - out.render[11];
    if (apart) *apart = sqrt(dx * dx + dy * dy + dz * dz);
    if (dx * dx + dy * dy + dz * dz > 0.25 * 0.25) { why = kFarApart; return false; }
    return true;
}

// What the draw's shader reads, from the three shadows through the windows it bound (caller holds g_shLock exclusively):
// 1 read (out); 2 all of it but the table of frames, which a GPU copy fills from a buffer the CPU isn't seen writing, and
// which is then read on the GPU (out.gpuTable; GpuTable); 0 not (why) if anything is off.
int Decode(int s0, int s1, int s2, int s3, const UINT *first, const UINT *num, int side, CompPose &out, int &why)
{
    const uint8_t *c0 = Bytes(s0, first[0], num[0], kCb0Need), *c2 = Bytes(s2, first[2], num[2], kCb2Need),
                  *c3 = Bytes(s3, first[3], num[3], kCb3Need);
    // (where cb3 is written, for a run to take it again when its command list is executed: late latching)
    if (c3 && !Source(s3, first[3], kCb3Need, out.cb3Src, out.cb3Off, out.cb3Seq)) out.cb3Src = nullptr;
    if (c0 && c3 && !c2 && GpuTable(s2, first[2], num[2])) {   // (the table on the GPU: everything else here, as below)
        const uint32_t fallback = U32(c3, 384), target = U32(c3, 388), eye = U32(c0, 288);
        if (fallback > 2 || eye > 1) {
            why = kIndex;
            SayOnce(kIndex, "fallback entry %u or eye %u out of range: not the layout expected", fallback, eye);
            return 0;
        }
        if (side >= 0 && (int)eye != side) {
            why = kEye;
            SayOnce(kEye, "the shader's eye (%u) is not the draw's (%d, by its viewport)", eye, side);
            return 0;
        }
        float cur[16];
        memcpy(cur, c3, 64);
        double err = 0;
        if (!Rigid(cur, out.current, &err)) {
            why = kCurrent;
            SayOnce(kCurrent, "g_matCurrent0 is not a rigid transform as read (off by %.2g)", err);
            return 0;
        }
        out.eye = (int)eye;
        out.rotationOnly = U32(c0, 296) != 0;
        out.reprojectZ = F32(c3, 392);
        Plane(s1, first, num, out);
        out.gpuTable = true;
        out.target = target;
        out.fallback = fallback;
        return 2;
    }
    if (!c0 || !c2 || !c3) {
        const bool copied = (s0 >= 0 && (g_sh[s0].methods & 16)) || (s2 >= 0 && (g_sh[s2].methods & 16)) || (s3 >= 0 && (g_sh[s3].methods & 16));
        why = copied ? kCopied : kNotWritten;
        // said once it has lasted 150 draws without any read right (about a second; the first draws after a buffer is found
        // have nothing of it yet), with how each buffer not read is filled
        if (g_goodEver == 0 && g_gpuEver == 0 && InterlockedIncrement(&g_failEver) == 150) {
            if (why == kNotWritten)
                SayOnce(kNotWritten, "no write seen into the vertex shader's cb0 (%u B), cb2 (%u B) or cb3 (%u B) of an eye draw (or too small)",
                        s0 >= 0 ? g_sh[s0].desc.ByteWidth : 0, s2 >= 0 ? g_sh[s2].desc.ByteWidth : 0, s3 >= 0 ? g_sh[s3].desc.ByteWidth : 0);
            else
                SayOnce(kCopied, "the eye draws' constant buffers are filled by GPU copies, and in 150 draws nothing readable came through "
                                 "them; the app's poses stay in use");
            const int sl[3] = { s0, s2, s3 }, role[3] = { 0, 2, 3 };
            const uint8_t *got[3] = { c0, c2, c3 };
            for (int k = 0; k < 3; ++k) {
                if (got[k] || sl[k] < 0) continue;
                const Shadow &s = g_sh[sl[k]];
                char by[160], name[8];
                WrittenBy(s, by, sizeof(by));
                snprintf(name, sizeof(name), "cb%d", role[k]);
                LOGI("compositor poses:   %s (%u B, %s, cpu 0x%x, bind 0x%x) is written by%s on %s", name, s.desc.ByteWidth,
                     UsageName(s.desc.Usage), s.desc.CPUAccessFlags, s.desc.BindFlags, by, CtxText(s.ctxKinds | ((s.copyKinds >> 2) & 3)));
                LogCopies(sl[k], name);
            }
            // cb2 copied from a buffer nothing is seen writing: read both back from the GPU for a while (a diagnostic)
            if (why == kCopied && !c2 && s2 >= 0 && g_sh[s2].fedBy >= 0 && g_sh[s2].desc.ByteWidth == kCb2Need &&
                g_sh[g_sh[s2].fedBy].desc.ByteWidth == kCb2Need)
                RbStart(g_sh[s2].buf, g_sh[g_sh[s2].fedBy].buf);
        }
        return false;
    }
    const uint32_t index = U32(c2, 0), fallback = U32(c3, 384), target = U32(c3, 388), eye = U32(c0, 288);
    if (index > 2 || fallback > 2 || eye > 1) {
        why = kIndex;
        SayOnce(kIndex, "entry %u (fallback %u) or eye %u out of range: not the layout expected", index, fallback, eye);
        return false;
    }
    if (side >= 0 && (int)eye != side) {
        why = kEye;
        SayOnce(kEye, "the shader's eye (%u) is not the draw's (%d, by its viewport)", eye, side);
        return false;
    }
    // every entry's part for this eye (the one the shader shows is taken below, and again by CompositorLatch if cb3 is
    // written once more before the draw's command list is executed)
    out.index = index;
    out.fallback = fallback;
    out.target = target;
    for (uint32_t k = 0; k < 3; ++k) {
        int w = -1;
        DecodeEntry(c2, k, eye, out.cand[k], w, false);
    }
    const uint32_t entry = out.cand[index].predicted != target ? fallback : index;
    if (!out.cand[entry].ok) {   // (said, once per reason, for the entry shown only: one never filled fails quietly)
        CompPose::Cand again;
        DecodeEntry(c2, entry, eye, again, why, true);
        return false;
    }
    float cur[16];
    memcpy(cur, c3, 64);
    double err = 0;
    if (!Rigid(cur, out.current, &err)) {
        why = kCurrent;
        SayOnce(kCurrent, "g_matCurrent0 is not a rigid transform as read (off by %.2g)", err);
        return false;
    }
    double apart = 0;
    if (!TakeEntry(out, why, &apart)) {
        if (why == kFarApart)
            SayOnce(kFarApart, "g_matCurrent0's eye is %.2f m from matRendered0's: not the same space or eye", apart);
        return false;
    }
    out.valid = true;
    out.eye = (int)eye;
    out.rotationOnly = U32(c0, 296) != 0;
    out.reprojectZ = F32(c3, 392);
    Plane(s1, first, num, out);
    return 1;
}

// The lines the log says once about the plane SteamVR's warp uses (for depthWarp)
void SayPlane(const CompPose &out)
{
    if (!out.rotationOnly && InterlockedExchange(&g_saidReason[15], 1) == 0)
        LOGI("compositor poses: SteamVR reprojects at NDC z %.5f, not turning only", out.reprojectZ);
    // (while cb1 is being read back from the GPU, said once that is done)
    if (g_cfg.depthWarp && !out.planeAsked && !InterlockedExchange(&g_saidReason[14], 1))
        LOGI("compositor poses: for depthWarp, SteamVR's warp puts every point %s", !out.planeKnown ? "at a depth not known (no cb1)"
             : (out.planeW > 1e-3f ? "at one depth: the warp moves points by their inverse depth beyond it" : "far (turning only)"));
    if (g_cfg.depthWarp && out.planeKnown && out.planeW > 1e-3f && !InterlockedExchange(&g_saidReason[13], 1))
        LOGI("compositor poses:   that depth: %.2f m along the display's axis", 1.0 / out.planeW);
}

} // namespace

// ---- the write detours' handlers (hooks.cpp; inside our own scope) ------------------------------

void OnCbMapped(ID3D11DeviceContext *ctx, ID3D11Resource *r, UINT type, void *data)
{
    if (!data) return;
    AcquireSRWLockExclusive(&g_shLock);
    int free = -1;
    for (int k = 0; k < 16; ++k) {
        if (g_pend[k].r == r && g_pend[k].ctx == ctx) { free = k; break; }
        if (!g_pend[k].r && free < 0) free = k;
    }
    if (free >= 0) g_pend[free] = { ctx, r, data, type };
    ReleaseSRWLockExclusive(&g_shLock);
}

void OnCbUnmap(ID3D11DeviceContext *ctx, ID3D11Resource *r)
{
    AcquireSRWLockExclusive(&g_shLock);
    for (int k = 0; k < 16; ++k) {
        if (g_pend[k].r != r || g_pend[k].ctx != ctx) continue;
        const int i = FindSlot(r);
        if (i >= 0) {
            Shadow &s = g_sh[i];
            const uint8_t *p = (const uint8_t *)g_pend[k].ptr;
            if (!s.feeder) {   // a buffer the draws bind: all of it (what is kept)
                memcpy(s.data, p, s.cap);
                SetKnown(s, 0, s.cap, true);
            } else {           // a feeder: the part its copies have taken (nothing else of it is vouched for any more)
                memset(s.known, 0, sizeof(s.known));
                UINT lo, hi;
                HotRange(s, lo, hi);
                if (hi - lo <= kFeedSpan) {
                    memcpy(s.data + lo, p + lo, hi - lo);
                    SetKnown(s, lo, hi - lo, true);
                } else {
                    s.spread++;
                }
            }
            s.seq++;
            s.methods |= g_pend[k].type == D3D11_MAP_WRITE_DISCARD ? 1u : 2u;
            const bool imm = ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
            s.ctxKinds |= imm ? 1u : 2u;
            s.wrImm = (s.wrImm << 1) | (imm ? 1u : 0u);
            s.lastCopy = false;
            if (imm && s.lastDrawDeferred) s.lateWrites++;
        }
        g_pend[k] = PendingMap();
        break;
    }
    ReleaseSRWLockExclusive(&g_shLock);
}

void OnCbUpdate(ID3D11DeviceContext *ctx, ID3D11Resource *r, const D3D11_BOX *box, const void *src, int how)
{
    AcquireSRWLockExclusive(&g_shLock);
    const int i = FindSlot(r);
    if (i >= 0) {
        Shadow &s = g_sh[i];
        if (how == 3) memset(s.known, 0, sizeof(s.known));   // (D3D11_COPY_DISCARD: the rest of it is gone)
        UINT at = 0, n = s.desc.ByteWidth;
        if (box) {   // (a buffer's box is in bytes; a constant buffer is normally updated whole)
            at = box->left;
            n = box->right > box->left ? box->right - box->left : 0;
        }
        if (at < s.cap) {
            const UINT m = n < s.cap - at ? n : s.cap - at;
            memcpy(s.data + at, src, m);
            SetKnown(s, at, m, true);
        }
        s.seq++;
        s.methods |= how == 0 ? 4u : 8u;
        const bool imm = ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
        s.ctxKinds |= imm ? 1u : 2u;
        s.wrImm = (s.wrImm << 1) | (imm ? 1u : 0u);
        s.lastCopy = false;
        if (imm && s.lastDrawDeferred) s.lateWrites++;
    }
    ReleaseSRWLockExclusive(&g_shLock);
}

void CbNoteCopy(ID3D11DeviceContext *ctx, ID3D11Resource *dst, UINT dstX, ID3D11Resource *src, const D3D11_BOX *box, bool whole)
{
    if (!CbWatchOn() || !CbWatched(dst)) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    ID3D11Buffer *sb = nullptr;
    if (src) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        src->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) src->QueryInterface(__uuidof(ID3D11Buffer), (void **)&sb);
    }
    const bool imm = ctx && ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    bool carried = false, seen = false;
    AcquireSRWLockExclusive(&g_shLock);
    const int i = FindSlot(dst);
    if (i >= 0) {
        seen = true;
        int j = -1;
        UINT lo = 0, hi = 0;
        if (sb) {
            D3D11_BUFFER_DESC sd;
            sb->GetDesc(&sd);
            lo = whole || !box ? 0 : box->left;
            hi = whole || !box ? sd.ByteWidth : box->right;
            if (hi > sd.ByteWidth) hi = sd.ByteWidth;
            if (lo > hi) lo = hi;
            j = FindSlot(sb);
            if (j < 0) j = Watch(sb, now.QuadPart, true, i);   // (its writes are followed from now on)
            if (j == i) j = -1;                                  // (a copy within the buffer itself: not followed)
        }
        Shadow &d = g_sh[i];
        const UINT at = whole ? 0 : dstX, n = hi - lo;
        d.methods |= 16;
        d.copyKinds |= (whole ? 1u : 2u) | (imm ? 4u : 8u);
        d.lastCopy = true;
        d.fedBy = j;
        d.fromLo = lo;
        d.fromHi = hi;
        d.toLo = at;
        if (j >= 0) {
            Shadow &f = g_sh[j];
            f.lastUse = now.QuadPart;
            if (!f.hot || lo < f.hotLo) f.hotLo = lo;
            if (!f.hot || hi > f.hotHi) f.hotHi = hi;
            f.hot = true;
            if (at < d.cap && Known(f, lo, n)) {   // what the copy takes is what was last written there: carried over
                const UINT m = n < d.cap - at ? n : d.cap - at;
                memcpy(d.data + at, f.data + lo, m);
                SetKnown(d, at, m, true);
                d.methods |= 32;
                d.seq++;
                carried = true;
            }
        }
        if (!carried) SetKnown(d, at, whole ? d.cap : n, false);   // (what it holds there now came from where the CPU isn't seen)
    }
    ReleaseSRWLockExclusive(&g_shLock);
    if (seen) InterlockedIncrement(carried ? &g_copyCarried : &g_copyLost);
    if (sb) sb->Release();
}

// ---- at the draws, and the render thread's tick ---------------------------------------------------

bool CompositorReaderWanted() { return g_wanted != 0; }

// hooks.cpp's ExecuteCommandList detour, before (after = false) and after the command list runs: the GPU readback of cb2's
// source while it is on (see RbStart)
void CompositorReadback(ID3D11DeviceContext *ctx, bool after)
{
    if (!g_rbOn || !ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    AcquireSRWLockExclusive(&g_rbLock);
    if (!g_rbOn || !g_rbSrc || !g_rbCb2) {
        ReleaseSRWLockExclusive(&g_rbLock);
        return;
    }
    if (now.QuadPart - g_rbStart > 60 * f.QuadPart) {
        RbStopLocked();
        ReleaseSRWLockExclusive(&g_rbLock);
        LOGI("compositor poses: the read back from the GPU (a diagnostic) is done");
        return;
    }
    ID3D11Device *dc = nullptr, *ds = nullptr;   // (only on the buffers' own device)
    ctx->GetDevice(&dc);
    g_rbSrc->GetDevice(&ds);
    const bool same = dc && dc == ds;
    if (!same || !g_rb[0].st[0]) {
        bool ok = same;
        for (int i = 0; i < kRb && ok; ++i)   // the staging buffers, on first use
            for (int k = 0; k < 3 && ok; ++k) {
                D3D11_BUFFER_DESC d = {};
                (k < 2 ? g_rbSrc : g_rbCb2)->GetDesc(&d);
                D3D11_BUFFER_DESC sd = { d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
                ok = SUCCEEDED(dc->CreateBuffer(&sd, nullptr, &g_rb[i].st[k]));
            }
        if (same && !ok) {
            RbStopLocked();
            LOGI("compositor poses: no staging buffers for the read back from the GPU");
        }
        if (!ok) {
            if (dc) dc->Release();
            if (ds) ds->Release();
            ReleaseSRWLockExclusive(&g_rbLock);
            return;
        }
    }
    if (dc) dc->Release();
    if (ds) ds->Release();
    if (!after) {   // before the command list: the source, at most every 4 ms
        if (g_rbOpen < 0 && now.QuadPart - g_rbLastIssue >= f.QuadPart / 250) {
            for (int i = 0; i < kRb && g_rbOpen < 0; ++i)
                if (!g_rb[i].busy) g_rbOpen = i;
            if (g_rbOpen >= 0) ctx->CopyResource(g_rb[g_rbOpen].st[0], g_rbSrc);
        }
    } else if (g_rbOpen >= 0) {   // after it: the source and cb2
        RbSlot &s = g_rb[g_rbOpen];
        ctx->CopyResource(s.st[1], g_rbSrc);
        ctx->CopyResource(s.st[2], g_rbCb2);
        s.busy = true;
        s.seq = ++g_rbSeq;
        s.issued = now.QuadPart;
        g_rbOpen = -1;
        g_rbLastIssue = now.QuadPart;
    }
    for (;;) {   // what the GPU has done, oldest first, never waiting
        int o = -1;
        for (int i = 0; i < kRb; ++i)
            if (g_rb[i].busy && (o < 0 || g_rb[i].seq < g_rb[o].seq)) o = i;
        if (o < 0) break;
        RbSlot &s = g_rb[o];
        D3D11_MAPPED_SUBRESOURCE mp[3] = {};
        int mapped = 0;
        HRESULT hr = S_OK;
        for (; mapped < 3; ++mapped)
            if (FAILED(hr = ctx->Map(s.st[mapped], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mp[mapped]))) break;
        if (mapped < 3) {
            for (int k = 0; k < mapped; ++k) ctx->Unmap(s.st[k], 0);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) break;
            s.busy = false;   // (another failure: dropped)
            continue;
        }
        static uint8_t b[3][kCb2Need];   // (under g_rbLock)
        for (int k = 0; k < 3; ++k) {
            memcpy(b[k], mp[k].pData, kCb2Need);
            ctx->Unmap(s.st[k], 0);
        }
        s.busy = false;
        RbNote(b[0], b[1], b[2], double(now.QuadPart - s.issued) * 1000.0 / double(f.QuadPart));
    }
    if (now.QuadPart - g_rbLastLog >= f.QuadPart) {   // once a second, what was read back
        const RbAgg &a = g_rbAgg;
        if (a.n)
            LOGI("compositor poses:   read back %d times (%.1f ms after the copies, at most %.1f): the source changed %d times between "
                 "them and %d times while a command list ran; cb2 after it = the source %d times; the entry shown (index %u): frame %u, "
                 "vsync %u, predicted %u, a new frame %d times; rigid with its inverse %d times (index out of range %d); eye 0 at %.3f "
                 "%.3f %.3f",
                 a.n, a.delaySum / a.n, a.delayMax, a.changedBetween, a.changedWithin, a.cb2Same, a.index, a.frame, a.vsync,
                 a.predicted, a.shownChanges, a.valid, a.badIndex, a.pos[0], a.pos[1], a.pos[2]);
        else
            LOGI("compositor poses:   nothing read back from the GPU in the last second");
        memset(&g_rbAgg, 0, sizeof(g_rbAgg));
        g_rbLastLog = now.QuadPart;
    }
    ReleaseSRWLockExclusive(&g_rbLock);
}

void CompositorCb1Tick(ID3D11DeviceContext *ctx, LONGLONG now)
{
    if (!g_c1On || !ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    const LONGLONG f = g_qpf.QuadPart;
    ID3D11Device *dev = nullptr;
    AcquireSRWLockExclusive(&g_c1Lock);
    for (auto &e : g_c1) {
        // a copy in flight, or one to issue: the buffer's first, or again every 5 s while the draws keep taking its bytes
        if (!e.buf || e.failed || (!e.busy && e.have && !(e.used && now - e.read > 5 * f))) continue;
        if (!dev) ctx->GetDevice(&dev);
        ID3D11Device *bd = nullptr;   // (only on the buffer's own device)
        e.buf->GetDevice(&bd);
        const bool same = bd && bd == dev;
        if (bd) bd->Release();
        const char *fail = nullptr;
        char why[64] = "";
        if (!same) {
            if (!e.have && !e.busy && now - e.asked > 5 * f) fail = "no render tick on its device in 5 s";
        } else if (e.busy) {   // done? (never waiting)
            D3D11_MAPPED_SUBRESOURCE mp = {};
            const HRESULT hr = ctx->Map(e.stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mp);
            if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
                e.busy = false;
                if (FAILED(hr)) {
                    snprintf(why, sizeof(why), "its staging copy didn't map (0x%08lx)", (unsigned long)hr);
                    fail = why;
                } else {
                    const bool first = !e.have, changed = e.have && memcmp(e.bytes, mp.pData, e.size) != 0;
                    memcpy(e.bytes, mp.pData, e.size);
                    ctx->Unmap(e.stage, 0);
                    e.have = true;
                    e.used = false;
                    e.read = now;
                    e.reads++;
                    if ((first || changed) && g_c1Said < 12) {
                        ++g_c1Said;
                        float m[16], sb[4] = {};
                        memcpy(m, e.bytes, 64);
                        if (e.size >= 80) memcpy(sb, e.bytes + 64, 16);
                        const float c[4] = { m[10], m[11], m[14], m[15] };
                        LOGI("compositor poses: cb1 %p %s from the GPU (%u B, %.1f ms after the copy): g_matInvFoveProj %.5g %.5g %.5g %.5g | "
                             "%.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g, g_vScaleBias %.4g %.4g %.4g %.4g; at NDC z "
                             "%.5f SteamVR's warp puts every point %.3f m along the display's axis",
                             (void *)e.buf, first ? "read back" : "changed, read back again", e.size,
                             double(now - e.issued) * 1000.0 / double(f), m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9],
                             m[10], m[11], m[12], m[13], m[14], m[15], sb[0], sb[1], sb[2], sb[3], e.z, PlaneDepth(c, e.z));
                    }
                }
            }
        } else {   // a copy into a staging buffer of ours, on the immediate context
            if (!e.stage) {
                const D3D11_BUFFER_DESC sd = { e.size, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
                if (FAILED(dev->CreateBuffer(&sd, nullptr, &e.stage))) fail = "no staging buffer";
            }
            if (e.stage) {
                ctx->CopyResource(e.stage, e.buf);
                e.busy = true;
                e.issued = now;
            }
        }
        if (fail) {
            e.failed = true;
            e.busy = false;
            if (g_c1Said < 12) {
                ++g_c1Said;
                LOGI("compositor poses: cb1 %p isn't read back from the GPU (%s): the plane SteamVR's warp uses stays unknown", (void *)e.buf, fail);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_c1Lock);
    if (dev) dev->Release();
}

bool CompositorPoseAtDraw(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, int side, CompPose &out)
{
    out = CompPose();
    if (!g_wanted && !g_watch) return false;
    InterlockedIncrement(&g_draws);
    ID3D11Buffer *b[4] = {};
    UINT first[4] = {}, num[4] = {};
    if (ctx1) ctx1->VSGetConstantBuffers1(0, 4, b, first, num);
    else ctx->VSGetConstantBuffers(0, 4, b);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const bool deferred = ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED;
    int why = -1;
    AcquireSRWLockExclusive(&g_shLock);
    const int s0 = Watch(b[0], now.QuadPart), s2 = Watch(b[2], now.QuadPart), s3 = Watch(b[3], now.QuadPart);
    // (cb1 only for depthWarp: the plane SteamVR's warp puts every point at)
    const int s1 = g_cfg.depthWarp ? Watch(b[1], now.QuadPart) : -1;
    int res = 0;   // (Decode's: 1 read, 2 the table on the GPU)
    UINT tableOff = 0, tableBytes = 0;
    if (s0 < 0 || s2 < 0 || s3 < 0) {
        why = kNoBuffers;
    } else {
        res = Decode(s0, s1, s2, s3, first, num, side, out, why);
        out.recorded = deferred;
        if (res == 2 && g_tableSrc) {
            D3D11_BUFFER_DESC td;
            g_tableSrc->GetDesc(&td);
            tableOff = g_tableOff;
            tableBytes = td.ByteWidth;
        }
        const int sIdx[4] = { s0, s2, s3, s1 }, roles[4] = { 0, 2, 3, 1 };
        for (int k = 0; k < 4; ++k) {
            if (sIdx[k] < 0) continue;
            Shadow &s = g_sh[sIdx[k]];
            s.lastDrawDeferred = deferred;
            if (res && !s.logged) {   // how SteamVR fills it: once per buffer, with the first good decode
                s.logged = true;
                char slots[32] = "", windows[200] = "";
                int ls = 0, lw = 0;
                bool window = false;
                for (int j = k; j < 4; ++j) {   // the slots of this draw that bind this buffer, and their windows
                    if (sIdx[j] != sIdx[k]) continue;
                    const int r = roles[j];
                    ls += snprintf(slots + ls, sizeof(slots) - ls, "%scb%d", ls ? "+" : "", r);
                    if (first[r] != 0 || (num[r] != 0 && num[r] != D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT)) window = true;
                    lw += snprintf(windows + lw, sizeof(windows) - lw, "%scb%d from constant %u, %u constants", lw ? "; " : "", r, first[r], num[r]);
                }
                char by[160];
                WrittenBy(s, by, sizeof(by));
                LOGI("compositor poses: VS %s is %p: %u B, %s, cpu 0x%x, bind 0x%x, misc 0x%x; bound %s; written by%s on %s; %u writes "
                     "so far",
                     slots, (void *)s.buf, s.desc.ByteWidth, UsageName(s.desc.Usage), s.desc.CPUAccessFlags, s.desc.BindFlags,
                     s.desc.MiscFlags, window ? "with an offset (VSSetConstantBuffers1)" : "whole", by,
                     CtxText(s.ctxKinds | ((s.copyKinds >> 2) & 3)), s.seq);
                if (window) LOGI("compositor poses:   windows: %s (the buffer may hold others' constants too)", windows);
                LogCopies(sIdx[k], slots);
            }
            if (s.lateWrites && !InterlockedExchange(&g_saidLate[sIdx[k]], 1))
                LOGI("compositor poses: VS cb%d is written on the immediate context after draws reading it were recorded on a deferred "
                     "context (late latching): %s", roles[k],
                     roles[k] == 3 ? "a run takes it as it is when its command list is executed"
                                   : "a recorded draw shows the later write, not the one read at its recording");
        }
    }
    ReleaseSRWLockExclusive(&g_shLock);
    for (ID3D11Buffer *x : b)
        if (x) x->Release();
    if (res == 0) {
        InterlockedIncrement(&g_fail);
        if (why == kNoBuffers) SayOnce(kNoBuffers, "an eye draw binds no vertex shader constant buffers 0, 2 and 3 (not SteamVR's distortion draw?)");
        return false;
    }
    if (res == 2) {   // the table on the GPU: nothing for the CPU's own use (captures), the rest for the run (POSE)
        InterlockedIncrement(&g_gpuDraws);
        InterlockedIncrement(&g_gpuEver);
        if (!InterlockedExchange(&g_saidGpu, 1))
            LOGI("compositor poses: cb2, the table of frames, is copied from a buffer nothing is seen writing (the table at %u of its %u "
                 "bytes): it is read on the GPU before each run that needs it, the rest here (eye %d; SteamVR warps %s). The GPU's "
                 "counts follow",
                 tableOff, tableBytes, out.eye, out.rotationOnly ? "turning only (at NDC z 0.99999)" : "at one plane (g_flReprojectNDCZ)");
        SayPlane(out);
        return false;
    }
    InterlockedIncrement(&g_good);
    InterlockedIncrement(&g_goodEver);
    if (!InterlockedExchange(&g_saidCase, 1))
        LOGI("compositor poses: reading them (frame %u, entry %d, eye %d at %.3f %.3f %.3f m; projection %.4f %.4f %.4f %.4f); SteamVR "
             "warps %s", out.frameId, out.entry, out.eye, out.render[3], out.render[7], out.render[11], out.proj[0], out.proj[1], out.proj[2],
             out.proj[3], out.rotationOnly ? "turning only (at NDC z 0.99999)" : "at one plane (g_flReprojectNDCZ)");
    SayPlane(out);
    return true;
}

bool CompositorGpuTable(ID3D11Device *dev, ID3D11Buffer **src, UINT *off)
{
    *src = nullptr;
    *off = 0;
    AcquireSRWLockShared(&g_shLock);
    ID3D11Buffer *t = g_tableSrc;
    const UINT o = g_tableOff;
    if (t) t->AddRef();
    ReleaseSRWLockShared(&g_shLock);
    if (!t) return false;
    ID3D11Device *td = nullptr;
    t->GetDevice(&td);
    const bool same = td == dev;
    if (td) td->Release();
    if (!same) {
        t->Release();
        return false;
    }
    *src = t;
    *off = o;
    return true;
}

bool CompositorCopyDrawTable(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, ID3D11Buffer *dst)
{
    ID3D11Buffer *b[4] = {};
    UINT first[4] = {}, num[4] = {};
    if (ctx1) ctx1->VSGetConstantBuffers1(0, 4, b, first, num);
    else ctx->VSGetConstantBuffers(0, 4, b);
    bool ok = b[2] && b[3];
    for (int k = 2; k <= 3 && ok; ++k) {
        D3D11_BUFFER_DESC d = {};
        b[k]->GetDesc(&d);
        const UINT off = first[k] * 16, need = k == 2 ? kCb2Need : kCb3Need;
        ok = off + need <= d.ByteWidth && (num[k] == 0 || num[k] * 16 >= need);
        if (!ok) break;
        const D3D11_BOX box = { off, 0, 0, off + need, 1, 1 };
        ctx->CopySubresourceRegion(dst, 0, k == 2 ? 0u : kCapCb3At, 0, 0, b[k], 0, &box);
    }
    for (ID3D11Buffer *x : b)
        if (x) x->Release();
    return ok;
}

bool CompositorTableEntry(const uint8_t *bytes, int entry, int eye, uint32_t *frameId, float pose[12])
{
    static_assert(kCb2Need <= kCapCb3At && kCapCb3At + kCb3Need <= kCapTableBytes, "the capture's copy of cb2 and cb3");
    if (eye < 0 || eye > 1) return false;
    const uint8_t *c2 = bytes, *c3 = bytes + kCapCb3At;
    const uint32_t index = U32(c2, 0), fallback = U32(c3, 384), target = U32(c3, 388);
    if (index > 2 || fallback > 2) return false;
    const uint32_t k = entry >= 0 && entry <= 2 ? (uint32_t)entry : (U32(c2, 16 + index * 928 + 8) != target ? fallback : index);
    CompPose::Cand c;
    int why = 0;
    if (!DecodeEntry(c2, k, (uint32_t)eye, c, why, false)) return false;
    float cur[16], current[12];
    memcpy(cur, c3, sizeof(cur));
    if (!Rigid(cur, current, nullptr)) return false;
    const double dx = current[3] - c.render[3], dy = current[7] - c.render[7], dz = current[11] - c.render[11];
    if (dx * dx + dy * dy + dz * dz > 0.25 * 0.25) return false;
    *frameId = c.frameId;
    memcpy(pose, c.render, sizeof(c.render));
    return true;
}

LONG CompositorGpuEpoch() { return g_gpuEpoch; }

bool CompositorLatchSeen() { return g_latchSeen != 0; }

bool CompositorLatch(CompPose &cp)
{
    if (!cp.recorded || !cp.cb3Src || (!cp.valid && !cp.gpuTable)) return false;
    bool changed = false, kept = false, bad = false, viaCopy = false;
    CompPose was;
    AcquireSRWLockExclusive(&g_shLock);
    const int i = FindSlot((ID3D11Resource *)cp.cb3Src);
    if (i >= 0 && g_sh[i].seq != cp.cb3Seq) {   // written since the draw was recorded
        const Shadow &s = g_sh[i];
        viaCopy = s.feeder;
        // (its last writes, up to 8 of them: all on the immediate context?)
        const uint32_t nw = s.seq < 8 ? s.seq : 8, mask = (1u << nw) - 1u;
        if (nw < 2 || (s.wrImm & mask) != mask) {
            // (written on deferred contexts too lately: the write may be a later draw's of the same command list, or the next
            // one's; what the draw read at its recording stays)
            kept = true;
        } else if (!Known(s, cp.cb3Off, kCb3Need)) {
            bad = true;
        } else {
            const uint8_t *c3 = s.data + cp.cb3Off;
            float cur[16];
            memcpy(cur, c3, 64);
            CompPose now = cp;
            double err = 0;
            int why = -1;
            now.target = U32(c3, 388);
            now.fallback = U32(c3, 384);
            now.reprojectZ = F32(c3, 392);
            if (!Rigid(cur, now.current, &err) || now.fallback > 2) {
                bad = true;   // (what was written then isn't cb3 as known: kept as recorded)
            } else {
                // with the CPU's table: the entry the shader will show by the target and fallback as latched; if that one
                // didn't read right at the draw, the frame on show has no pose here (the run goes without the compositor's)
                if (cp.valid && !TakeEntry(now, why, nullptr)) {
                    now.valid = false;
                    bad = true;
                }
                // (the plane SteamVR's warp uses goes by reprojectZ as latched: at one plane, as in the session of 2026-12-04)
                if (now.planeCb1) PlaneFrom(now);
                now.cb3Seq = s.seq;
                now.latched = true;
                was = cp;
                cp = now;
                changed = true;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_shLock);
    if (kept) InterlockedIncrement(&g_latchKept);
    if (bad) InterlockedIncrement(&g_latchBad);
    if (!changed) {
        if (g_latchSeen && InterlockedIncrement(&g_latchQuiet) > 2000) InterlockedExchange(&g_latchSeen, 0);
        return false;
    }
    InterlockedIncrement(&g_latched);
    InterlockedExchange(&g_latchQuiet, 0);
    InterlockedExchange(&g_latchSeen, 1);
    if (!InterlockedExchange(&g_saidLatch, 1)) {
        const double dx = cp.current[3] - was.current[3], dy = cp.current[7] - was.current[7], dz = cp.current[11] - was.current[11];
        LOGI("compositor poses: cb3 (g_matCurrent0, the target vsync, the fallback) is written on the immediate context after the eye "
             "draws are recorded%s: late latching. Each run takes it as it is when its command list is executed (the first: the eye "
             "it turns to %.2f mm from where it was at the recording, target vsync %u -> %u, fallback %u -> %u%s)",
             viaCopy ? ", into the buffer it is copied from on the GPU" : "", sqrt(dx * dx + dy * dy + dz * dz) * 1000.0, was.target,
             cp.target, was.fallback, cp.fallback, cp.valid && cp.frameId != was.frameId ? "; another frame's entry than at the recording" : "");
    }
    return true;
}

// The app's poses as the fallback ([temporal] poseSource auto): when an eye's run last had the compositor's own poses, and
// when one last fell back to the app's or went without (on the CPU's table each run says, CompositorNoteRun; on the GPU's
// POSE's counts, every half second, CompositorNoteGpu). While the compositor's have served every run for a while the app
// need not ask SteamVR for its records (ControlTick: VuPoseShare::paused).
static volatile LONGLONG g_servedQpc = 0, g_fellBackQpc = 0;

static void NoteServed(bool served, bool fellBack)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (served) InterlockedExchange64(&g_servedQpc, t.QuadPart);
    if (fellBack) InterlockedExchange64(&g_fellBackQpc, t.QuadPart);
}

bool CompositorNoteGpu(const uint32_t *v, uint32_t *prev)
{
    // what changed since this device's last read (counts: words 0..21, from zero when its buffer was made; 22 is the most so
    // far; 24.. the last entry read right). Fewer runs than at the last read: the counts are another buffer's (made anew),
    // from zero.
    if (v[0] < prev[0]) memset(prev, 0, kGpuWords * sizeof(uint32_t));
    uint32_t d[22] = {};
    for (int i = 0; i < 22; ++i) {
        d[i] = v[i] - prev[i];
        g_gpuAcc[i] += d[i];
    }
    // the entry the shader shows read right lately (words 23 and 35: right, not), and the table's index and fallback in range:
    // a warp may be planned on the table (temporal.cpp's StreamWarpPlan), as which texture is shown is known on the GPU
    const uint32_t shownOk = v[23] - prev[23], shownBad = v[35] - prev[35];
    const bool ok = shownOk > 0 && shownBad == 0 && d[7] == 0;
    // (the app's poses as the fallback: runs posed from the compositor, and runs posed from the app or without poses;
    // runs of an older texture of the eye's, which process nothing, are in neither)
    if (g_wanted) NoteServed(d[2] > 0, d[3] + d[4] > 0);
    g_gpuAcc[23] += shownOk;
    g_gpuAcc[35] += shownBad;
    // (the index or the fallback; frames listed ahead; shownOnly: runs of a texture not shown, skipped, slots not known)
    for (int i = 36; i < kGpuWords; ++i) g_gpuAcc[i] += v[i] - prev[i];
    memcpy(prev, v, kGpuWords * sizeof(uint32_t));
    if (v[22] > g_gpuAcc[22]) g_gpuAcc[22] = v[22];
    if (!g_gpuSaidRead && d[1] > 0) {
        g_gpuSaidRead = true;
        float pos[3], t[4];
        memcpy(pos, &v[28], sizeof(pos));
        memcpy(t, &v[31], sizeof(t));
        LOGI("compositor poses: reading them on the GPU (frame %u, entry %u, the entry shown %u, g_nSceneTextureIndex %u; the eye at "
             "%.3f %.3f %.3f m; projection %.4f %.4f %.4f %.4f)", v[24], v[25], v[26], v[27], pos[0], pos[1], pos[2], t[0], t[1], t[2], t[3]);
    }
    static const char *const kWhy[6] = { "the index or the fallback out of range", "matRendered0 not a rigid transform",
                                         "matRendered0 and matInvRendered0 not each other's inverse", "matProj not an OpenVR projection",
                                         "matProj's tangents not the app's projection", "g_matCurrent0's eye over 25 cm from matRendered0's" };
    for (int k = 0; k < 6; ++k)
        if (d[7 + k] && !g_gpuSaidWhy[k]) {
            g_gpuSaidWhy[k] = true;
            LOGI("compositor poses: on the GPU, %u entries not read: %s (the app's poses, or none, for those runs)", d[7 + k], kWhy[k]);
        }
    return ok;
}

void CompositorNoteNewFrame() { InterlockedIncrement(&g_newFrames); }

void CompositorNoteHoldRanOut() { InterlockedExchange(&g_holdRanOut, 1); }

void CompositorNoteWait() { InterlockedIncrement(&g_waits); }

void CompositorNoteRun(int src, bool switched, bool eye)
{
    if (!g_wanted) return;
    InterlockedIncrement(src == 2 ? &g_runsComp : (src == 1 ? &g_runsApp : &g_runsNone));
    if (switched) InterlockedIncrement(&g_switches);
    if (eye) NoteServed(src == 2, src != 2);
}

bool CompositorPosesServe(LONGLONG now)
{
    // (served within the last 1.5 s, three of POSE's counts; nothing fell back for 2 s)
    const LONGLONG f = g_qpf.QuadPart, served = g_servedQpc, fell = g_fellBackQpc;
    return g_wanted && served != 0 && now - served < f * 3 / 2 && (fell == 0 || now - fell > 2 * f);
}

void CompositorTick()
{
    const LONG want = (g_cfg.headModel == 2 && g_cfg.poseSource != 2 && g_cfg.enabled && g_cfg.mode == Mode::Temporal) ? 1 : 0;
    const LONG watch = g_cfg.translate ? 1 : 0;   // (for the captures alone: CompositorReaderWanted stays the settings')
    if (want == g_wanted && watch == g_watch) return;
    InterlockedExchange(&g_wanted, want);
    InterlockedExchange(&g_watch, watch);
    if (!want && !watch) ReleaseAll();   // (nothing watched: the write detours pass everything on)
}

void CompositorLogStats(double seconds)
{
    const LONG d = InterlockedExchange(&g_draws, 0), good = InterlockedExchange(&g_good, 0), nf = InterlockedExchange(&g_newFrames, 0),
               fail = InterlockedExchange(&g_fail, 0), rc = InterlockedExchange(&g_runsComp, 0), ra = InterlockedExchange(&g_runsApp, 0),
               rn = InterlockedExchange(&g_runsNone, 0), sw = InterlockedExchange(&g_switches, 0), wt = InterlockedExchange(&g_waits, 0),
               cc = InterlockedExchange(&g_copyCarried, 0), cl = InterlockedExchange(&g_copyLost, 0),
               gd = InterlockedExchange(&g_gpuDraws, 0), lt = InterlockedExchange(&g_latched, 0),
               lk = InterlockedExchange(&g_latchKept, 0), lb = InterlockedExchange(&g_latchBad, 0);
    uint32_t a[kGpuWords];
    memcpy(a, g_gpuAcc, sizeof(a));
    memset(g_gpuAcc, 0, sizeof(g_gpuAcc));
    g_gpuAcc[22] = a[22];   // (the most so far stays)
    if (!g_wanted || (d == 0 && rc + ra + rn + a[0] == 0)) return;
    char copies[120] = "", latch[200] = "";
    if (cc + cl) snprintf(copies, sizeof(copies), "; GPU copies into its buffers %ld, their bytes carried over from a CPU write %ld", (long)(cc + cl), (long)cc);
    if (lt + lk + lb)   // (late latching, CompositorLatch)
        snprintf(latch, sizeof(latch), "; cb3 written again before its command list ran: taken so at %ld runs, kept as recorded at %ld "
                                       "(written on deferred contexts too), not read right at %ld", (long)lt, (long)lk, (long)lb);
    LOGI("stats:   compositor poses: %ld eye draws read (%.1f/s), %ld of them right, %ld with the table of frames left to the GPU, %ld "
         "not (the first reasons are in the log); %ld new game frames; runs posed from the compositor %ld, from the app %ld, without "
         "poses %ld; source changes %ld; runs left to the eye's own draw %ld%s%s",
         (long)d, seconds > 0 ? d / seconds : 0.0, (long)good, (long)gd, (long)fail, (long)nf, (long)rc, (long)ra, (long)rn, (long)sw,
         (long)wt, copies, latch);
    if (a[0])   // POSE's counts since the last line (CompositorNoteGpu)
        LOGI("stats:   compositor poses on the GPU: %u runs, %u of them of an older texture of the eye's (nothing needed of those); "
             "of the others: their own entry read right %u, not %u; %u new game frames; posed from the compositor %u, from the app "
             "%u, without poses %u; source changes %u. The entry shown read right %u times, not %u. depthWarp: %u runs of the "
             "texture shown, %u of another (no warp), %u with the one shown not known; the eye moved over 5 cm %u times; its "
             "movement since the frame: %.1f mm at first showings, %.1f mm shown again, %.1f mm at most. The shader showed the "
             "table's index at %u runs and cb3's fallback at %u (at %u of them another entry than the index); %u new frames were "
             "in the table before the refresh that showed them",
             a[0], a[13], a[1], a[7] + a[8] + a[9] + a[10] + a[11] + a[12], a[6], a[2], a[3], a[4], a[5], a[23], a[35], a[14], a[15],
             a[16], a[17], a[19] ? a[18] / 1000.0 / a[19] : 0.0, a[21] ? a[20] / 1000.0 / a[21] : 0.0, a[22] / 1000.0, a[36], a[37],
             a[38], a[39]);
    if (a[0]) {
        // [temporal] shownOnly (an experiment, off by default): the runs it skips, and whether these counts say it can be on:
        // it is right only where POSE knows which texture SteamVR shows (the entry shown read right, the run's slots known),
        // and where no frame waits in a texture not shown longer than DECIDE's hold allows (which says the table or the slots
        // aren't what they are taken for)
        char why[200] = "";
        int wn = 0;
        if (a[35]) wn += snprintf(why + wn, sizeof(why) - wn, "%sthe entry shown not read right at %u runs", wn ? "; " : "", a[35]);
        if (a[42]) wn += snprintf(why + wn, sizeof(why) - wn, "%sthe run's slots not known at %u runs", wn ? "; " : "", a[42]);
        if (g_holdRanOut) wn += snprintf(why + wn, sizeof(why) - wn, "%sa stream held a new frame until the wait ran out", wn ? "; " : "");
        LOGI("stats:   shownOnly: %u runs of a texture SteamVR didn't show at that refresh (%u skipped: shownOnly %s); %s%s%s",
             a[40], a[41], g_cfg.shownOnly ? "on" : "off",
             wn ? "it would not be safe by these counts (" : (a[40] ? "it would be safe by these counts" : "nothing to skip"), why,
             wn ? ")" : "");
    }
}

} // namespace vu
