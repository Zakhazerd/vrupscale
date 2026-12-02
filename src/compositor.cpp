// The compositor's own record of each frame it shows ([temporal] poseSource). SteamVR's distortion vertex shader reads, at
// every draw of an eye, which entry of a small table describes the texture it samples: the game frame's id, the pose and
// projection the game rendered it with, and the pose the compositor warps it to (build\deep-2026-12-02\steamvr-shaders,
// distort_vs_reproject_*). That is each frame's exact render pose, with no app between and no question of timing.
//
// Read only (approved 2026-12-02): at an eye draw the vertex shader's constant buffers are asked for (VSGetConstantBuffers1
// or VSGetConstantBuffers: getters, no hook), and what SteamVR writes into those few buffers is copied as it is written
// (the Map / Unmap / UpdateSubresource / UpdateSubresource1 detours in hooks.cpp). Nothing of SteamVR's is written to.
//
// Layout (the cbuffers of distort_vs_reproject_fv.asm, byte offsets):
//   cb0 DistortConstantBuffer_t: g_nEye 288, g_bSceneRotationOnlyReprojection 296
//   cb2 SceneTextureIndexConstantBuffer_t, 2800 B: g_nSceneTextureIndex 0; g_SceneTextureData[3] at 16 + 928 k: nFrameId +0,
//       nVsyncId +4, nPredictedVsyncId +8; eye[e] at +32 + 448 e: matProj +0, matInvProj +64, matRendered0 +128,
//       matRendered1 +192, matInvRendered0 +256, matInvRendered1 +320, matTexDetails +384
//   cb3 CompositorFrameInfoConstantBuffer_t: g_matCurrent0 0, g_nSceneTextureIndexFallback 384, g_nTargetVsyncId 388,
//       g_flReprojectNDCZ 392
// The shader takes entry g_nSceneTextureIndex, or the fallback when that entry's nPredictedVsyncId isn't g_nTargetVsyncId.
// It maps the display's eye space through g_matCurrent0 (to the tracking space), the entry's matInvRendered0 (to the
// rendered eye) and matProj, at z = 0.99999 when rotation-only, else at g_flReprojectNDCZ. A matrix's four registers are
// its rows in v' = v M (x reg0 + y reg1 + z reg2 + w reg3): an eye-to-world matrix holds the eye's axes in reg0..2 and its
// position in reg3. Everything is checked before it is used (see Decode); what fails falls back to the app's poses.
#include "internal.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace vu {

volatile LONG g_cbWatchOn = 0;
ID3D11Resource *volatile g_cbWatch[kCbWatch] = {};

namespace {

constexpr UINT kCbBytes = 4096;          // the most of a buffer copied (the three hold 300, 2800 and 400 bytes)
constexpr UINT kCb0Need = 300, kCb2Need = 2800, kCb3Need = 396;

struct Shadow {
    ID3D11Buffer *buf;                    // held (AddRef) while watched; g_cbWatch[i] is the same object
    D3D11_BUFFER_DESC desc;
    uint8_t data[kCbBytes];
    uint32_t seq;                         // whole writes copied
    uint32_t methods;                     // bits: 1 Map(WRITE_DISCARD), 2 Map(other write), 4 UpdateSubresource, 8 Update-
                                          // Subresource1, 16 a copy from another resource (no CPU copy then)
    uint32_t ctxKinds;                    // bits: 1 the immediate context, 2 a deferred one
    uint32_t lateWrites;                  // writes on the immediate context after a draw reading it was recorded on a
                                          // deferred context (and before the next such draw): late latching
    bool valid;                           // data holds what was last written
    bool lastDrawDeferred;                // the last draw that read it was recorded on a deferred context
    bool logged;
    LONGLONG lastUse;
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
              g_waits = 0;

int FindSlot(ID3D11Resource *r)
{
    for (int i = 0; i < kCbWatch; ++i)
        if (g_sh[i].buf && (ID3D11Resource *)g_sh[i].buf == r) return i;
    return -1;
}

void ReleaseAll()
{
    AcquireSRWLockExclusive(&g_shLock);
    InterlockedExchange(&g_cbWatchOn, 0);
    for (int i = 0; i < kCbWatch; ++i) {
        g_cbWatch[i] = nullptr;
        if (g_sh[i].buf) DeferRelease(g_sh[i].buf);
        memset(&g_sh[i], 0, sizeof(g_sh[i]));
    }
    memset(g_pend, 0, sizeof(g_pend));
    ReleaseSRWLockExclusive(&g_shLock);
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

// A buffer the draw binds: watched from now on (held), its shadow's index; -1 if there is none.
// Caller holds g_shLock exclusively.
int Watch(ID3D11Buffer *b, LONGLONG now)
{
    if (!b) return -1;
    int i = FindSlot(b);
    if (i < 0) {
        int oldest = 0;
        for (int k = 0; k < kCbWatch; ++k) {
            if (!g_sh[k].buf) { oldest = k; break; }
            if (g_sh[k].lastUse < g_sh[oldest].lastUse) oldest = k;
        }
        i = oldest;
        if (g_sh[i].buf) DeferRelease(g_sh[i].buf);
        memset(&g_sh[i], 0, sizeof(g_sh[i]));
        b->AddRef();
        g_sh[i].buf = b;
        b->GetDesc(&g_sh[i].desc);
        g_cbWatch[i] = b;
        InterlockedExchange(&g_cbWatchOn, 1);
    }
    g_sh[i].lastUse = now;
    return i;
}

// The bytes a draw reads of shadow i through the window it bound (VSSetConstantBuffers1's first and count, in 16-byte
// constants; 0 and 0 for the whole buffer): at least `need` of them
const uint8_t *Bytes(int i, UINT first, UINT num, UINT need)
{
    if (i < 0 || !g_sh[i].valid) return nullptr;
    const UINT off = first * 16;
    if (off + need > g_sh[i].desc.ByteWidth || off + need > kCbBytes) return nullptr;
    if (num && num * 16 < need) return nullptr;
    return g_sh[i].data + off;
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

enum Reason { kNoBuffers = 0, kNotWritten, kCopied, kIndex, kEye, kRendered, kInverse, kProj, kProjApp, kCurrent, kFarApart };

// What the draw's shader reads, from the three shadows through the windows it bound (caller holds g_shLock). False (and
// why) if anything is off.
bool Decode(int s0, int s2, int s3, const UINT *first, const UINT *num, int side, CompPose &out, int &why)
{
    const uint8_t *c0 = Bytes(s0, first[0], num[0], kCb0Need), *c2 = Bytes(s2, first[2], num[2], kCb2Need),
                  *c3 = Bytes(s3, first[3], num[3], kCb3Need);
    if (!c0 || !c2 || !c3) {
        const bool copied = (s0 >= 0 && (g_sh[s0].methods & 16)) || (s2 >= 0 && (g_sh[s2].methods & 16)) || (s3 >= 0 && (g_sh[s3].methods & 16));
        why = copied ? kCopied : kNotWritten;
        if (why == kNotWritten)
            SayOnce(kNotWritten, "no write seen yet into the vertex shader's cb0 (%u B), cb2 (%u B) or cb3 (%u B) of an eye draw (or too small)",
                    s0 >= 0 ? g_sh[s0].desc.ByteWidth : 0, s2 >= 0 ? g_sh[s2].desc.ByteWidth : 0, s3 >= 0 ? g_sh[s3].desc.ByteWidth : 0);
        else
            SayOnce(kCopied, "a constant buffer of the eye draws is filled by a GPU copy: its contents can't be read on the CPU; the app's "
                             "poses stay in use");
        return false;
    }
    const uint32_t index = U32(c2, 0), fallback = U32(c3, 384), target = U32(c3, 388), eye = U32(c0, 288);
    if (index > 2 || fallback > 2 || eye > 1) {
        why = kIndex;
        SayOnce(kIndex, "entry %u (fallback %u) or eye %u out of range: not the layout expected", index, fallback, eye);
        return false;
    }
    const uint32_t entry = U32(c2, 16 + index * 928 + 8) != target ? fallback : index;
    const UINT eb = 16 + entry * 928, ob = eb + 32 + eye * 448;
    if (side >= 0 && (int)eye != side) {
        why = kEye;
        SayOnce(kEye, "the shader's eye (%u) is not the draw's (%d, by its viewport)", eye, side);
        return false;
    }
    float m[16], inv[16], pm[16], cur[16];
    memcpy(m, c2 + ob + 128, 64);
    memcpy(inv, c2 + ob + 256, 64);
    memcpy(pm, c2 + ob, 64);
    memcpy(cur, c3, 64);
    double err = 0;
    if (!Rigid(m, out.render, &err)) {
        why = kRendered;
        SayOnce(kRendered, "matRendered0 is not a rigid transform as read (off by %.2g; reg3 %.3f %.3f %.3f %.3f): the matrix "
                           "convention or the layout differ", err, m[12], m[13], m[14], m[15]);
        return false;
    }
    {   // matRendered0 matInvRendered0 = I (v M M^-1 = v)
        double e = 0;
        for (int a = 0; a < 4; ++a)
            for (int b = 0; b < 4; ++b) {
                double d = 0;
                for (int k = 0; k < 4; ++k) d += (double)m[a * 4 + k] * inv[k * 4 + b];
                e = fmax(e, fabs(d - (a == b ? 1.0 : 0.0)));
            }
        if (!(e < 2e-3)) {
            why = kInverse;
            SayOnce(kInverse, "matRendered0 and matInvRendered0 are not each other's inverse (off by %.2g)", e);
            return false;
        }
    }
    // matProj: reg0.x 2/(r-l), reg1.y 2/(b-t), reg2 ((r+l)/(r-l), (b+t)/(b-t), ., -1) (OpenVR's projection, transposed)
    if (!(fabs(pm[11] + 1.0f) < 1e-3f) || !(pm[0] > 0.0f) || !(fabs(pm[5]) > 1e-6f) || fabs(pm[1]) + fabs(pm[4]) > 1e-4f) {
        why = kProj;
        SayOnce(kProj, "matProj is not an OpenVR projection as read (reg0 %.4f %.4f, reg1.y %.4f, reg2 %.4f %.4f %.4f %.4f)", pm[0],
                pm[1], pm[5], pm[8], pm[9], pm[10], pm[11]);
        return false;
    }
    out.proj[0] = (pm[8] - 1.0f) / pm[0];
    out.proj[1] = (pm[8] + 1.0f) / pm[0];
    out.proj[2] = (pm[9] - 1.0f) / pm[5];
    out.proj[3] = (pm[9] + 1.0f) / pm[5];
    {   // the same as the app's (SteamVR's GetProjectionRaw, which the app sends): within 1% of the span
        const float *pj = g_cfg.eyeProj + eye * 4;
        if (pj[1] > pj[0]) {
            const float sx = pj[1] - pj[0], sy = fabsf(pj[3] - pj[2]);
            if (fabsf(out.proj[0] - pj[0]) > 0.01f * sx || fabsf(out.proj[1] - pj[1]) > 0.01f * sx || fabsf(out.proj[2] - pj[2]) > 0.01f * sy ||
                fabsf(out.proj[3] - pj[3]) > 0.01f * sy) {
                why = kProjApp;
                SayOnce(kProjApp, "eye %u's matProj gives tangents %.4f %.4f %.4f %.4f, the app's projection %.4f %.4f %.4f %.4f", eye,
                        out.proj[0], out.proj[1], out.proj[2], out.proj[3], pj[0], pj[1], pj[2], pj[3]);
                return false;
            }
        }
    }
    if (!Rigid(cur, out.current, &err)) {
        why = kCurrent;
        SayOnce(kCurrent, "g_matCurrent0 is not a rigid transform as read (off by %.2g)", err);
        return false;
    }
    {   // the eye it warps to is near the eye the frame was rendered from
        const double dx = out.current[3] - out.render[3], dy = out.current[7] - out.render[7], dz = out.current[11] - out.render[11];
        if (dx * dx + dy * dy + dz * dz > 0.25 * 0.25) {
            why = kFarApart;
            SayOnce(kFarApart, "g_matCurrent0's eye is %.2f m from matRendered0's: not the same space or eye", sqrt(dx * dx + dy * dy + dz * dz));
            return false;
        }
    }
    out.valid = true;
    out.frameId = U32(c2, eb);
    out.eye = (int)eye;
    out.entry = (int)entry;
    out.rotationOnly = U32(c0, 296) != 0;
    out.reprojectZ = F32(c3, 392);
    return true;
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
            const UINT n = s.desc.ByteWidth < kCbBytes ? s.desc.ByteWidth : kCbBytes;
            memcpy(s.data, g_pend[k].ptr, n);
            s.seq++;
            s.valid = true;
            s.methods |= g_pend[k].type == D3D11_MAP_WRITE_DISCARD ? 1u : 2u;
            const bool imm = ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
            s.ctxKinds |= imm ? 1u : 2u;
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
        const UINT w = s.desc.ByteWidth < kCbBytes ? s.desc.ByteWidth : kCbBytes;
        UINT at = 0, n = w;
        if (box) {   // (a buffer's box is in bytes; a constant buffer is normally updated whole)
            at = box->left < w ? box->left : w;
            n = box->right > at ? (box->right < w ? box->right : w) - at : 0;
        }
        memcpy(s.data + at, src, n);
        s.seq++;
        s.valid = s.valid || !box || (at == 0 && n == w);
        s.methods |= how == 0 ? 4u : 8u;
        const bool imm = ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
        s.ctxKinds |= imm ? 1u : 2u;
        if (imm && s.lastDrawDeferred) s.lateWrites++;
    }
    ReleaseSRWLockExclusive(&g_shLock);
}

void CbNoteCopy(ID3D11Resource *dst)
{
    if (!CbWatchOn() || !CbWatched(dst)) return;
    AcquireSRWLockExclusive(&g_shLock);
    const int i = FindSlot(dst);
    if (i >= 0) {
        g_sh[i].methods |= 16;
        g_sh[i].valid = false;   // (its contents now come from somewhere the CPU doesn't see)
    }
    ReleaseSRWLockExclusive(&g_shLock);
}

// ---- at the draws, and the render thread's tick ---------------------------------------------------

bool CompositorReaderWanted() { return g_wanted != 0; }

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
    bool ok = false;
    if (s0 < 0 || s2 < 0 || s3 < 0) {
        why = kNoBuffers;
    } else {
        ok = Decode(s0, s2, s3, first, num, side, out, why);
        const int sIdx[3] = { s0, s2, s3 }, roles[3] = { 0, 2, 3 };
        for (int k = 0; k < 3; ++k) {
            Shadow &s = g_sh[sIdx[k]];
            s.lastDrawDeferred = deferred;
            if (ok && !s.logged) {   // how SteamVR fills it: once per buffer, with the first good decode
                s.logged = true;
                char slots[32] = "", windows[200] = "";
                int ls = 0, lw = 0;
                bool window = false;
                for (int j = k; j < 3; ++j) {   // the slots of this draw that bind this buffer, and their windows
                    if (sIdx[j] != sIdx[k]) continue;
                    const int r = roles[j];
                    ls += snprintf(slots + ls, sizeof(slots) - ls, "%scb%d", ls ? "+" : "", r);
                    if (first[r] != 0 || (num[r] != 0 && num[r] != D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT)) window = true;
                    lw += snprintf(windows + lw, sizeof(windows) - lw, "%scb%d from constant %u, %u constants", lw ? "; " : "", r, first[r], num[r]);
                }
                LOGI("compositor poses: VS %s is %p: %u B, %s, cpu 0x%x, bind 0x%x, misc 0x%x; bound %s; written by%s%s%s%s%s on %s%s; "
                     "%u writes so far",
                     slots, (void *)s.buf, s.desc.ByteWidth, UsageName(s.desc.Usage), s.desc.CPUAccessFlags, s.desc.BindFlags,
                     s.desc.MiscFlags, window ? "with an offset (VSSetConstantBuffers1)" : "whole", (s.methods & 1) ? " Map(WRITE_DISCARD)" : "",
                     (s.methods & 2) ? " Map(another write)" : "", (s.methods & 4) ? " UpdateSubresource" : "", (s.methods & 8) ? " UpdateSubresource1" : "",
                     (s.methods & 16) ? " a copy" : "", (s.ctxKinds & 1) ? "the immediate context" : "",
                     (s.ctxKinds & 3) == 3 ? " and a deferred one" : ((s.ctxKinds & 2) ? "a deferred context" : ""), s.seq);
                if (window) LOGI("compositor poses:   windows: %s (the buffer may hold others' constants too)", windows);
            }
            if (s.lateWrites && !InterlockedExchange(&g_saidLate[sIdx[k]], 1))
                LOGI("compositor poses: VS cb%d is written on the immediate context after draws reading it were recorded on a deferred "
                     "context (late latching): a recorded draw shows the later write, not the one read at its recording", roles[k]);
        }
    }
    ReleaseSRWLockExclusive(&g_shLock);
    for (ID3D11Buffer *x : b)
        if (x) x->Release();
    if (!ok) {
        InterlockedIncrement(&g_fail);
        if (why == kNoBuffers) SayOnce(kNoBuffers, "an eye draw binds no vertex shader constant buffers 0, 2 and 3 (not SteamVR's distortion draw?)");
        return false;
    }
    InterlockedIncrement(&g_good);
    if (!InterlockedExchange(&g_saidCase, 1))
        LOGI("compositor poses: reading them (frame %u, entry %d, eye %d at %.3f %.3f %.3f m; projection %.4f %.4f %.4f %.4f); SteamVR "
             "warps %s", out.frameId, out.entry, out.eye, out.render[3], out.render[7], out.render[11], out.proj[0], out.proj[1], out.proj[2],
             out.proj[3], out.rotationOnly ? "turning only (at NDC z 0.99999)" : "at one plane (g_flReprojectNDCZ)");
    if (!out.rotationOnly && InterlockedExchange(&g_saidReason[15], 1) == 0)
        LOGI("compositor poses: SteamVR reprojects at NDC z %.5f, not turning only", out.reprojectZ);
    return true;
}

void CompositorNoteNewFrame() { InterlockedIncrement(&g_newFrames); }

void CompositorNoteWait() { InterlockedIncrement(&g_waits); }

void CompositorNoteRun(int src, bool switched)
{
    if (!g_wanted) return;
    InterlockedIncrement(src == 2 ? &g_runsComp : (src == 1 ? &g_runsApp : &g_runsNone));
    if (switched) InterlockedIncrement(&g_switches);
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
               rn = InterlockedExchange(&g_runsNone, 0), sw = InterlockedExchange(&g_switches, 0), wt = InterlockedExchange(&g_waits, 0);
    if (!g_wanted || (d == 0 && rc + ra + rn == 0)) return;
    LOGI("stats:   compositor poses: %ld eye draws read (%.1f/s), %ld of them right, %ld not (the first reasons are in the log); "
         "%ld new game frames; runs posed from the compositor %ld, from the app %ld, without poses %ld; source changes %ld; runs left "
         "to the eye's own draw %ld", (long)d, seconds > 0 ? d / seconds : 0.0, (long)good, (long)fail, (long)nf, (long)rc, (long)ra,
         (long)rn, (long)sw, (long)wt);
}

} // namespace vu
