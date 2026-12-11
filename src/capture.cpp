// Pictures of what the user sees, for the app's translation (control_shared.h: VuCapture).
//
// While [translate] is on, captureHz times a second: when the compositor draws an eye's upscaled
// texture, a part of it (captureSize pixels a side, centred on the gaze, or on straight ahead without
// live eye tracking) is copied into a texture of ours that the app opens by its shared handle. Both
// eyes are taken in the same compositor frame, so they show the same frame of the game and the app
// can tell how far away a text is from where it sits in each. One CopySubresourceRegion per eye and
// capture is all that happens here: nothing is read back, and the picture the compositor shows is not
// touched.
//
// Which game frame a capture shows, and the pose the game rendered it with (the app places the texts
// it reads with that pose). Two ways:
//   - SteamVR's own record of the frame, which its distortion shader reads at the very draw the
//     picture is taken at (compositor.cpp, CompositorPoseAtDraw): the eye's pose goes out with the
//     picture (VuCaptureEye::pose). The buffers are watched while Translation is on, also when
//     [temporal] headModel isn't pose. A draw's buffers are known from the first read on, and what
//     SteamVR writes into them from then on: the first eye of the first capture has no pose.
//     Where SteamVR copies its table of frames from a buffer the CPU never sees written (seen in
//     the headset, 2026-12-03), the table can't be read at the draw: the draw's own cb2 and cb3 (the
//     table and the frame the shader picks) are copied on the draw's context into a buffer of ours,
//     with the capture's round in a stamp written after them, and read back on the immediate
//     context once the stamp says the copies ran (CaptureTick, from RenderTick: a refresh or two
//     later). The capture goes to the app then, with the pose of the frame its picture shows (the
//     texture's slot in the table), or after kPoseWaitMs without it. Our copies read SteamVR's
//     buffers; nothing of SteamVR's is written.
//   - Where that can't be read: a game hands the compositor another texture with every frame, so
//     each eye's frames are counted by the changes of the texture drawn for it. A capture carries the
//     count (VuCaptureEye::shown) and how long that frame had been on show (VuCapture::shownUs), and
//     the app finds SteamVR's record of that frame by them (app/trcore.h, FramePoses).
#include "internal.h"
#include "control_shared.h"

#include <math.h>

namespace vu {

namespace {

struct EyeTex {
    Ref<ID3D11Texture2D> tex;
    ID3D11Device *dev = nullptr;   // key only
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint64_t handle = 0;
    bool failed = false;           // this device, size and format could not be shared (not tried again)
};

// all of it under g_workLock
EyeTex g_eye[2];
VuCapture g_round = {};        // the capture being taken
bool g_open = false;
LONGLONG g_openQpc = 0;        // when it was started
LONGLONG g_lastQpc = 0;        // ... the same, kept once it is done (0: none since Translate went on)
uint32_t g_rounds = 0;
bool g_loggedOn = false, g_loggedFail = false, g_loggedIdle = false;
int g_loggedPose = 0;          // what the log has said of the frames' poses: 1 read, 2 not read
uint32_t g_poseless = 0;       // captures in a row without a pose from the compositor
// Which eye the compositor draws first in a frame: the one that follows the longer pause. A capture
// starts with that eye, so that its two eyes are of one frame.
LONGLONG g_drawQpc[2] = {};    // each eye's last draw
LONGLONG g_pause[2] = {};      // how long after the other eye's last draw each eye's turn started
int g_firstEye = 0;
LONGLONG g_sinceQpc = 0;       // the first draw since Translation was switched on
// the game frame each eye shows: the texture last drawn for it, since when, and how many there have been
const TexState *g_shownTex[2] = {};
LONGLONG g_shownQpc[2] = {};
uint32_t g_shownCount[2] = {};
// Each eye's pose where the table of frames is read on the GPU (see the top): the draw's cb2 and cb3 copied into `table`,
// the round into `stamp` after them, both copied into the staging buffers on the immediate context and read back there
struct GpuPose {
    ID3D11Device *dev = nullptr;   // key only
    Ref<ID3D11Buffer> table, stamp, stTable, stStamp;
    bool failed = false;           // (this device: no buffers; not tried again)
    bool pending = false;          // copied at the draw, not read back yet
    bool issued = false;           // the staging copies issued (since the last stamp that didn't match)
    int entry = -1, side = -1;
};
GpuPose g_gp[2];
bool g_posesWait = false;      // the capture is complete but for its poses on the GPU
LONGLONG g_posesQpc = 0;       // since when
bool g_roundGpu = false;       // the capture's pose came that way (for the log)
constexpr int kPoseWaitMs = 100;

void DropEye(EyeTex &e) { e = EyeTex(); }

// The texture eye i's part goes into: w x h of fmt on dev, shared. Null if that can't be made.
ID3D11Texture2D *EnsureEye(int i, ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt)
{
    EyeTex &e = g_eye[i];
    if (e.dev == dev && e.w == w && e.h == h && e.fmt == fmt) return e.failed ? nullptr : e.tex.Get();
    DropEye(e);
    e.dev = dev;
    e.w = w;
    e.h = h;
    e.fmt = fmt;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    HANDLE shared = nullptr;
    Ref<IDXGIResource> res;
    HRESULT hr = dev->CreateTexture2D(&d, nullptr, e.tex.Put());
    if (SUCCEEDED(hr)) hr = e.tex->QueryInterface(__uuidof(IDXGIResource), (void **)res.Put());
    if (SUCCEEDED(hr)) hr = res->GetSharedHandle(&shared);
    if (FAILED(hr) || !shared) {
        e.tex.Reset();
        e.failed = true;
        if (!g_loggedFail) {
            g_loggedFail = true;
            LOGE("translate: a %ux%u %s texture can't be shared with the app (0x%08lx): nothing to read text from", w, h,
                 FormatName(fmt), (unsigned long)hr);
        }
        return nullptr;
    }
    UINT32 ours = 1;
    e.tex->SetPrivateData(kGuidOurs, sizeof(ours), &ours);
    e.handle = (uint64_t)(uintptr_t)shared;
    return e.tex.Get();
}

bool EnsureGpuPose(GpuPose &p, ID3D11Device *dev)
{
    if (p.dev == dev) return !p.failed;
    p = GpuPose();
    p.dev = dev;
    const D3D11_BUFFER_DESC t = { kCapTableBytes, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0,
                                  D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
    const D3D11_BUFFER_DESC s = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
    const D3D11_BUFFER_DESC st = { kCapTableBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
    const D3D11_BUFFER_DESC ss = { 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
    p.failed = FAILED(dev->CreateBuffer(&t, nullptr, p.table.Put())) || FAILED(dev->CreateBuffer(&s, nullptr, p.stamp.Put())) ||
               FAILED(dev->CreateBuffer(&st, nullptr, p.stTable.Put())) || FAILED(dev->CreateBuffer(&ss, nullptr, p.stStamp.Put()));
    return !p.failed;
}

void PublishNow()
{
    // (said once each way: whether the pictures carry their frame's pose)
    const VuCaptureEye *posed = (g_round.eyes & 1) && g_round.eye[0].poseValid ? &g_round.eye[0] :
                                ((g_round.eyes & 2) && g_round.eye[1].poseValid ? &g_round.eye[1] : nullptr);
    g_poseless = posed ? 0 : g_poseless + 1;
    if (posed && g_loggedPose != 1) {
        g_loggedPose = 1;
        LOGI("translate: the pictures carry the pose their frame was rendered with, from the compositor's own record%s "
             "(capture %u: SteamVR's frame %u)", g_roundGpu ? ", read back from a copy of the draw's table of frames" : "",
             g_round.round, posed->poseFrame);
    } else if (!posed && g_poseless == 12 && g_loggedPose != 2) {
        g_loggedPose = 2;
        LOGI("translate: the compositor's record of the frames isn't read (the 'compositor poses' lines say why): the app "
             "finds each picture's pose among SteamVR's frame records itself");
    }
    ControlPublishCapture(g_round);
}

void Publish()
{
    g_open = false;
    if (!g_round.eyes) return;
    if (g_gp[0].pending || g_gp[1].pending) {   // (its poses are on the GPU yet: CaptureTick sends it once they are read)
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_posesWait = true;
        g_posesQpc = t.QuadPart;
        return;
    }
    PublishNow();
}

// A capture waiting for its poses on the GPU: the staging copies issued, then read back once done (never waiting) and
// checked by their stamp (the copies at the draw run when its command list does: a copy issued before that holds the
// capture before's); out it goes when every eye's is read, or after kPoseWaitMs as it is.
void ReadPoses(ID3D11DeviceContext *ctx, LONGLONG now)
{
    const bool late = now - g_posesQpc > g_qpf.QuadPart * kPoseWaitMs / 1000;
    Ref<ID3D11Device> dev;
    ctx->GetDevice(dev.Put());
    for (int e = 0; e < 2; ++e) {
        GpuPose &p = g_gp[e];
        if (!p.pending) continue;
        if (late || dev.Get() != p.dev) {
            p.pending = false;
            continue;
        }
        if (!p.issued) {
            ctx->CopyResource(p.stTable.Get(), p.table.Get());
            ctx->CopyResource(p.stStamp.Get(), p.stamp.Get());
            p.issued = true;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m;
        HRESULT hr = ctx->Map(p.stStamp.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        if (FAILED(hr)) {
            p.pending = false;
            continue;
        }
        uint32_t stamp = 0;
        memcpy(&stamp, m.pData, sizeof(stamp));
        ctx->Unmap(p.stStamp.Get(), 0);
        if (stamp != g_round.round) {   // (copied before the draw's command list ran: again)
            p.issued = false;
            continue;
        }
        hr = ctx->Map(p.stTable.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        if (SUCCEEDED(hr)) {
            VuCaptureEye &ce = g_round.eye[e];
            uint32_t frame = 0;
            float pose[12];
            if (CompositorTableEntry((const uint8_t *)m.pData, p.entry, p.side, &frame, pose)) {
                ce.poseValid = 1;
                ce.poseFrame = frame;
                memcpy(ce.pose, pose, sizeof(ce.pose));
                g_roundGpu = true;
            }
            ctx->Unmap(p.stTable.Get(), 0);
        }
        p.pending = false;
    }
    if (!g_gp[0].pending && !g_gp[1].pending) {
        g_posesWait = false;
        PublishNow();
    }
}

// Straight ahead in an eye's picture (0..1 from the top left), from the projection SteamVR reports
// for it: its raw "top" and "bottom" are the tangents at the picture's bottom and top edge, counted
// upwards (its own projection matrix puts "bottom" at the top), so the larger of the two is the top
// edge. The middle while the projection is not known.
void Ahead(int side, float *u, float *v)
{
    *u = *v = 0.5f;
    if (side != 0 && side != 1) return;
    const float *p = g_cfg.eyeProj + side * 4;
    const float l = p[0] < p[1] ? p[0] : p[1], r = p[0] < p[1] ? p[1] : p[0];
    const float lo = p[2] < p[3] ? p[2] : p[3], hi = p[2] < p[3] ? p[3] : p[2];
    if (!(r - l > 0.1f) || !(hi - lo > 0.1f) || !(l < 0 && r > 0 && lo < 0 && hi > 0)) return;
    const float t = -tanf(g_cfg.eyeYaw[side]);   // the head's straight ahead, in a picture turned in the head
    *u = std::min(1.0f, std::max(0.0f, (t - l) / (r - l)));
    *v = hi / (hi - lo);
}

// Where a part of `size` pixels starts so that it is centred on t (0..1) of the picture, inside it.
UINT Place(float t, UINT origin, UINT pic, UINT size)
{
    const long c = (long)origin + lroundf(t * (float)pic) - (long)(size / 2);
    const long lo = (long)origin, hi = (long)(origin + pic - size);
    return (UINT)(c < lo ? lo : (c > hi ? hi : c));
}

// eyeDraw: the draw it is taken at shows that eye (its viewport says so), so the compositor's record read at it is
// that eye's frame. Not so where a texture holding both eyes is taken by its slices at a draw that doesn't tell. entry:
// the texture's slot in SteamVR's table of frames (-1 not known).
void TakeEye(ID3D11DeviceContext *ctx, TexState *ts, int eye, UINT slice, int side, bool eyeDraw, int entry)
{
    if (g_round.eyes & (1u << eye)) return;
    ID3D11Texture2D *proxy = ts->proxy.Get();
    if (!proxy || slice >= ts->src.ArraySize) return;
    const LinkGeo geo = ContentGeo(ts);
    if (geo.outW < 64 || geo.outH < 64) return;
    const UINT size = (UINT)g_cfg.captureSize;
    const UINT w = geo.outW < size ? geo.outW : size, h = geo.outH < size ? geo.outH : size;
    Ref<ID3D11Device> dev;
    ctx->GetDevice(dev.Put());
    ID3D11Texture2D *dst = dev ? EnsureEye(eye, dev.Get(), w, h, ts->plan.uavFmt) : nullptr;
    if (!dst) return;
    float u = 0.5f, v = 0.5f;
    const bool live = GazePoint(side, &u, &v);
    if (!live) Ahead(side, &u, &v);
    const UINT x = Place(u, geo.ox, geo.outW, w), y = Place(v, geo.oy, geo.outH, h);
    const D3D11_BOX box = { x, y, 0, x + w, y + h, 1 };
    ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, proxy, slice, &box);   // (the proxy has one mip level)

    VuCaptureEye &e = g_round.eye[eye];
    e.handle = g_eye[eye].handle;
    e.w = w;
    e.h = h;
    e.format = (uint32_t)ts->plan.uavFmt;
    e.cropX = x;
    e.cropY = y;
    e.picX = geo.ox;
    e.picY = geo.oy;
    e.picW = geo.outW;
    e.picH = geo.outH;
    e.side = side;
    e.shown = g_shownCount[eye];
    if (eyeDraw) {   // SteamVR's own record of the frame this draw shows: the eye's pose the game rendered it with
        Ref<ID3D11DeviceContext1> ctx1;
        ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)ctx1.Put());
        CompPose cp;
        if (CompositorPoseAtDraw(ctx, ctx1.Get(), side, cp) && cp.valid) {
            e.poseValid = 1;
            e.poseFrame = cp.frameId;
            memcpy(e.pose, cp.render, sizeof(e.pose));
        } else if (cp.gpuTable && (side == 0 || side == 1)) {   // the table on the GPU: copied now, read back later
            GpuPose &p = g_gp[eye];
            if (dev && EnsureGpuPose(p, dev.Get()) && CompositorCopyDrawTable(ctx, ctx1.Get(), p.table.Get())) {
                const uint32_t stamp[4] = { g_round.round, 0, 0, 0 };   // (after the copies: when it is there, so are they)
                ctx->UpdateSubresource(p.stamp.Get(), 0, nullptr, stamp, 0, 0);
                p.pending = true;
                p.issued = false;
                p.entry = entry;
                p.side = side;
            }
        }
    }
    g_round.eyes |= 1u << eye;
    if (live) g_round.gazeLive = 1;
}

} // namespace

void CaptureAtDraw(ID3D11DeviceContext *ctx, TexState *ts, int side, LONGLONG now, int entry)
{
    if (!g_cfg.translate || !ts || ts->failed) return;
    const LONGLONG f = g_qpf.QuadPart;
    const bool both = ts->src.ArraySize == 2;   // an array of the two eyes
    if (!g_sinceQpc) g_sinceQpc = now;
    const int eye = side == 1 ? 1 : 0;
    for (int e = 0; e < 2; ++e) {   // another texture than the last one drawn for the eye: the game's next frame
        if (!(side >= 0 ? e == eye : both) || g_shownTex[e] == ts) continue;
        g_shownTex[e] = ts;
        g_shownQpc[e] = now;
        if (!++g_shownCount[e]) g_shownCount[e] = 1;
    }
    const LONGLONG firstSeen = g_drawQpc[g_firstEye];   // the first eye's last draw before this one
    if (side >= 0) {
        if (g_drawQpc[1 - eye] > g_drawQpc[eye]) {   // the other eye was drawn since: this eye's turn starts
            g_pause[eye] = now - g_drawQpc[1 - eye];
            if (g_pause[0] && g_pause[1]) g_firstEye = g_pause[0] >= g_pause[1] ? 0 : 1;
        }
        g_drawQpc[eye] = now;
    } else {
        // A draw that doesn't tell which eye it shows gives no picture. SteamVR's VR View draws both
        // eyes' textures over its whole window (seen as viewport 0,0 2560x1336 next to the headset's
        // 5088x2544 target), the texture such a draw samples may be either eye's, and it went out
        // as the left eye's: the app then put its labels where the right eye's picture, read as the
        // left's, has the text (26 degrees to the left on a Beyond 2e). Only where no draw tells at
        // all (none for a second), a texture that holds both eyes is taken by its slices.
        const LONGLONG told = g_drawQpc[0] > g_drawQpc[1] ? g_drawQpc[0] : g_drawQpc[1];
        if (!both || now - (told ? told : g_sinceQpc) < f) return;
    }
    // A capture that has waited for its other eye: the same eye again a while later is the
    // compositor's next frame, so what it got (one eye) goes out as it is.
    if (g_open && now - g_openQpc > ((g_round.eyes & (1u << eye)) ? f / 250 : f / 50)) Publish();
    if (!g_open) {
        // While the app takes no captures (it is closed, or busy), one every two seconds does.
        const bool idle = g_rounds - ControlCaptureAck() >= 4;
        const double period = idle ? 2.0 : 1.0 / (double)g_cfg.captureHz;
        if (g_lastQpc != 0 && (double)(now - g_lastQpc) < period * (double)f) return;
        // (the other eye only starts one if the first has not been drawn for a while: one eye alone)
        if (side >= 0 && eye != g_firstEye && firstSeen != 0 && now - firstSeen < f / 10) return;
        if (g_posesWait) {   // (the one before still waits for its poses: it goes out without them)
            g_gp[0].pending = g_gp[1].pending = false;
            g_posesWait = false;
            PublishNow();
        }
        if (!g_loggedOn) {
            g_loggedOn = true;
            LOGI("translate: handing the app %d px of each eye's picture, %.1f times a second", g_cfg.captureSize,
                 g_cfg.captureHz);
        }
        if (idle != g_loggedIdle) {
            g_loggedIdle = idle;
            LOGI("translate: %s", idle ? "the app isn't taking the pictures: one every two seconds until it does"
                                       : "the app is taking the pictures");
        }
        g_open = true;
        g_openQpc = g_lastQpc = now;
        g_round = VuCapture();
        g_round.round = ++g_rounds;
        g_roundGpu = false;
        g_round.qpc = now;
        // how long the frame it shows had been on show (of the eye it starts with)
        const int e = both && side < 0 ? 0 : eye;
        const LONGLONG us = g_shownQpc[e] ? (now - g_shownQpc[e]) * 1000000 / f : -1;
        g_round.shownUs = us < 0 ? 0 : (int32_t)(us > 2000000000 ? 2000000000 : us) + 1;
    }
    if (both && side < 0) {
        TakeEye(ctx, ts, 0, 0, 0, false, -1);
        TakeEye(ctx, ts, 1, 1, 1, false, -1);
    } else {
        TakeEye(ctx, ts, eye, both ? (UINT)eye : 0u, side, side >= 0, entry);
    }
    if (g_round.eyes == 3) Publish();
}

void CaptureTick(ID3D11DeviceContext *ctx, LONGLONG now)
{
    if (g_posesWait && ctx) ReadPoses(ctx, now);
    if (g_open && now - g_openQpc > g_qpf.QuadPart / 50) Publish();
    if (!g_cfg.translate && (g_eye[0].dev || g_eye[1].dev || g_loggedOn)) {
        g_open = false;
        DropEye(g_eye[0]);
        DropEye(g_eye[1]);
        g_gp[0] = GpuPose();
        g_gp[1] = GpuPose();
        g_posesWait = false;
        g_lastQpc = 0;
        g_drawQpc[0] = g_drawQpc[1] = g_pause[0] = g_pause[1] = g_sinceQpc = 0;
        g_shownTex[0] = g_shownTex[1] = nullptr;   // (the counts go on: the app tells a new count from an old one by its going back)
        g_firstEye = 0;
        if (g_loggedOn) LOGI("translate: off");
        g_loggedOn = g_loggedFail = g_loggedIdle = false;
        g_loggedPose = 0;
        g_poseless = 0;
        VuCapture none = {};
        none.round = ++g_rounds;   // (tells the app the textures are gone)
        ControlPublishCapture(none);
    }
}

} // namespace vu
