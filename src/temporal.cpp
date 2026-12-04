// Temporal path: per-eye "streams" that hold history, a luma pyramid and the motion field.
//
// Which history does a texture belong to?
//   - A texture slice range is linked to one stream for its whole life.
//   - A texture seen for the first time continues an existing stream only if exactly one stream
//     of the same size/format already renders to the same place (render-target description +
//     viewport), and that stream was not bound moments ago (that would be the other eye of the
//     same compositor frame). This lets a rotating pool of per-eye textures share one history,
//     while two eyes that render through the same viewport never get mixed: they stay separate.
//   - Anything ambiguous gets its own stream. Worst case is extra memory, never cross-eye ghosting.
//   - "Same size" means the same picture size: a stream works on a texture's content rectangle
//     (ContentProbe), so after a SteamVR resolution change one eye's textures of different sizes,
//     which hold the same picture in a corner, still share one history.
//     When one of an eye's textures takes a new content rectangle, the others whose latest changes
//     show the same picture take it in the same moment (ProbeAlignPool), so a resolution change
//     moves the whole eye to one new history at once.
//   - If an eye's textures end up on different histories anyway (or some on none), all of them are
//     upscaled spatially until that resolves (PoolMixed), so the eye never alternates in quality.
//
// Frame identity is decided on the GPU (fingerprint ring in temporal.hlsl), so re-sampling an
// older or the same app frame never advances the history, and the CPU never waits on the GPU.
#include "internal.h"

#include <math.h>
#include <string.h>
#include <algorithm>

#define A_CPU 1
#include "ffx_a.h"
#include "ffx_fsr1.h"

namespace vu {

const char *const kTPassNames[kTPasses] = { "luma+decide", "pyramid", "search", "lucas-kanade", "global fit",
                                            "refine",      "accumulate", "output",  "copy" };

void PollPassQueries(DevState *ds, ID3D11DeviceContext *ctx, bool wait)
{
    for (auto &q : ds->pq) {
        // read once the batch's disjoint query was (PollQueries): its frequency, and whether the
        // clock stayed steady
        if (!q.busy || !q.batchRead) continue;
        UINT64 t[kTPasses + 1] = {};
        bool ok = q.freq != 0;
        for (int i = 0; i <= kTPasses && ok; ++i)
            ok = ctx->GetData(q.t[i].Get(), &t[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        for (int i = 0; i < kTPasses && ok; ++i) ok = t[i + 1] >= t[i];
        // Was it a new frame's update? (copied before the batch's disjoint query ended, so it is ready by now)
        uint32_t ctrl[4] = {};
        if (ok) {
            D3D11_MAPPED_SUBRESOURCE m;
            HRESULT mr;
            int spins = 0;
            while ((mr = ctx->Map(q.ctrl.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m)) == DXGI_ERROR_WAS_STILL_DRAWING &&
                   wait && ++spins < 200000)
                Sleep(0);
            if (mr == DXGI_ERROR_WAS_STILL_DRAWING) continue;   // (not yet: next time)
            ok = SUCCEEDED(mr);
            if (ok) {
                memcpy(ctrl, m.pData, sizeof(ctrl));
                ctx->Unmap(q.ctrl.Get(), 0);
            }
        }
        if (ok && ctrl[1]) {
            for (int i = 0; i < kTPasses; ++i) ds->passMs[i] += double(t[i + 1] - t[i]) * 1000.0 / double(q.freq);
            ds->passRuns++;
        } else if (ok) {
            ds->checkMs += double(t[kTPasses] - t[0]) * 1000.0 / double(q.freq);
            ds->checkRuns++;
        }
        UINT64 tw[2] = {};
        if (ok && q.warp && ctx->GetData(q.tw[0].Get(), &tw[0], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            ctx->GetData(q.tw[1].Get(), &tw[1], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && tw[1] >= tw[0]) {
            ds->warpMs += double(tw[1] - tw[0]) * 1000.0 / double(q.freq);   // ([temporal] depthWarp)
            ds->warpRuns++;
        }
        q.warp = false;
        q.busy = false;
    }
}

const UINT kTParamsBytes = sizeof(TParams);
volatile LONG g_listsOff = 0;
volatile LONG g_debugGen = 0;                        // test hooks (internal.h)
ID3D11ShaderResourceView *g_debugExtra = nullptr;   // (held; never released at exit)
namespace {

float g_debugFlow[3] = {};   // test hook (VrUpscaleDebugForceFlow)

bool CreateStaging(ID3D11Device *dev, Ref<ID3D11Buffer> &out, UINT bytes);

PassQueries *AcquirePassQueries(DevState *ds, ID3D11DeviceContext *ctx)
{
    PollPassQueries(ds, ctx, false);
    for (auto &q : ds->pq) {
        if (q.busy) continue;
        if (!q.ctrl) {
            D3D11_QUERY_DESC qt = { D3D11_QUERY_TIMESTAMP, 0 };
            bool ok = true;
            for (auto &t : q.t) ok = ok && SUCCEEDED(ds->dev->CreateQuery(&qt, t.Put()));
            for (auto &t : q.tw) ok = ok && SUCCEEDED(ds->dev->CreateQuery(&qt, t.Put()));
            ok = ok && CreateStaging(ds->dev.Get(), q.ctrl, 16);
            if (!ok) { q.ctrl.Reset(); return nullptr; }
        }
        return &q;
    }
    return nullptr;
}

enum { A_DOWN2, A_DOWN3, A_DOWN4, A_SEARCH, A_LK, A_ACC01, A_ACC10, A_OUT1, A_OUT0, A_COPY, A_GLOBAL, A_REFINE, A_OUTER,
       A_LUMA, A_MARGIN, A_FXPRE, A_FXPOST,
       // [temporal] opticalFlow=fsr3: levels 5..7, then per level FSR 3's search, filter and upscale to the next
       A_DOWN5, A_DOWN6, A_DOWN7, A_OFS1, A_OFF1 = A_OFS1 + 7, A_OFU2 = A_OFF1 + 7, A_COUNT = A_OFU2 + 6 };
static_assert(A_DOWN5 == 17 && A_OFS1 == 20 && A_OFF1 == 27 && A_OFU2 == 34, "must match DECIDE in temporal.hlsl");
static_assert(A_COUNT == 40, "POSE zeroes 40 entries for [temporal] shownOnly (POSE_ARGS in temporal.hlsl)");
// StreamRun::shape: the xform (low bits), and which passes and shader variants a run issues
constexpr uint32_t SHAPE_XFORM = 3, SHAPE_RCAS = 4, SHAPE_SHARPOUT = 8, SHAPE_OUTER = 16, SHAPE_MARGIN = 32, SHAPE_LOCAL = 64,
                   SHAPE_FXPRE = 128, SHAPE_FXPOST = 256,   // FXAA before / after the upscale
                   SHAPE_SHARPHIST = 512,                    // Lanczos-3 history resampling
                   SHAPE_FSRFLOW = 1024,                     // FSR 3's optical flow in place of SEARCH
                   SHAPE_DEPTH = 2048,                       // [temporal] depth=alpha: the depth variants, and the depth history
                   SHAPE_HMODEL = 4096,                      // the head model (headModel=turn / pose; depth=alpha has it too)
                   SHAPE_FRAMES = 8192,                      // [temporal] frames: the frames kept and gathered (with depth and poses)
                   SHAPE_WARP = 16384,                       // [temporal] depthWarp: WMAX, and WPLAN + WARP (their args the
                                                             // CPU's: zero unless the run's refresh is warped)
                   SHAPE_FPI = 32768;                        // [temporal] shownOnly: FP dispatched indirectly (POSE zeroes it
                                                             // for the run of a texture SteamVR doesn't show)
constexpr UINT kDStatsStride = 288;  // temporal.hlsl's DSTATS_STRIDE: per slice, 4 counts, 4 unused, 64 bins of the alpha
constexpr UINT kWarpBytes = 256;      // temporal.hlsl's Warp buffer (see its depthWarp section): 128 bytes per slice
constexpr UINT kCamsStride = 1104;   // temporal.hlsl's CAM_STRIDE: per slice, a header, 16 slots of 64 bytes and
constexpr UINT kCamsStats = 1040;    // 64 bytes of counts for the log (CAM_STATS)
constexpr UINT TF_TINT = 1, TF_FORCE = 2, TF_RESET = 4, TF_PROBE = 8, TF_PRIME = 16, TF_BILINEAR = 32, TF_MARGIN = 64,
               TF_SHARPOUT = 128, TF_HOLD = 512;   // (256 is TF_OLDER, which POSE alone sets)
constexpr UINT kStateBytes = 96;     // temporal.hlsl's State (DECIDE): 16 words, then TF_OLDER's and TF_HOLD's (64..87)

struct Tex {
    Ref<ID3D11Texture2D> tex;
    Ref<ID3D11ShaderResourceView> srv;
    Ref<ID3D11UnorderedAccessView> uav;
    void Drop()
    {
        DeferRelease(uav.Detach());
        DeferRelease(srv.Detach());
        DeferRelease(tex.Detach());
    }
};

struct Buf {
    Ref<ID3D11Buffer> buf;
    Ref<ID3D11ShaderResourceView> srv;
    Ref<ID3D11UnorderedAccessView> uav;
    void Drop()
    {
        DeferRelease(uav.Detach());
        DeferRelease(srv.Detach());
        DeferRelease(buf.Detach());
    }
};

volatile LONG g_streamIds = 0;
volatile LONG g_streamsFreed = 0;   // bumped when a stream loses its last texture (a slot under maxStreams opens)
volatile LONG g_resetGen = 1;
volatile LONG g_capLogged = 0;

} // namespace

class Stream final : public RefObj {
public:
    Stream()
    {
        id = (int)InterlockedIncrement(&g_streamIds);
        InterlockedIncrement(&g_stats.liveStreams);
    }
    int id = 0;
    ID3D11Device *dev = nullptr;   // comparison only (our resources keep the device alive)
    LONG cfgGen = 0;
    LONG resetGen = 0;
    UINT w = 0, h = 0, slices = 0, outW = 0, outH = 0;   // the picture (content rectangle) and its output size
    double scaleX = 1, scaleY = 1;
    int xform = kRaw;
    UINT lw[8] = {}, lh[8] = {};   // the pyramid: L0 (the input) .. L4, and L5..L7 for FSR 3's flow
    // Foveation: the output region with history (the rest is upscaled spatially) and the band
    // inside its edge over which the two are blended. Its size is fixed for the stream's life; its
    // position is centred, or follows the gaze (the GPU keeps track of where the history it holds
    // was made, see DECIDE).
    UINT rx = 0, ry = 0, rw = 0, rh = 0, band = 0;
    bool foveated = false;
    int side = -1;                 // which eye it shows (StreamSide), as of its last run
    OutSig sig;
    Tex cur[8], prev[8], pack[4], flow4, flowLoc, flow2, flowPrev, hist[2];   // cur/prev [0] unused
    Tex dhist[2];   // [temporal] depth=alpha: the depth each history pixel was made at (beside hist; made only then)
    Buf dstats;     // ... and the fit's counts of the depth for the log (temporal.hlsl's DStats: kDStatsStride a slice)
    // [temporal] frames (made only then, at the first run of a stream that is an eye's: EnsureRing): the last `frames` input
    // frames of each slice (colour as the passes read it, alpha the depth), and per slice which slot is the newest and each
    // slot's eye pose and validity
    Tex ring;
    Buf cams;
    Tex slide;      // ... and how far the oldest kept frame's picture is off, per L3 cell (RINGCELL, for REFINE)
    UINT frames = 0;
    bool ringFailed = false;
    Tex ofT1[7], ofT2[7];   // FSR 3's flow, level 1..7's vectors (8x8-pixel blocks): the prediction, then the
                            // filtered result | the search's result
    Buf fp, state, ctrl, args, model;
    Ref<ID3D11Buffer> staging, debugStaging;
    bool stagingPending = false;
    uint64_t runsCopied = 0;                         // runs issued before the counters in staging were copied
    bool haveCounters = false;                       // gpuNew.. valid (TemporalPollCounters)
    uint32_t gpuNew = 0, gpuCalls = 0, gpuForced = 0;   // GPU totals: new app frames, checks, forced repaints
    uint32_t gpuEarly = 0, baseEarly = 0;               // ... and new frames found a refresh before SteamVR's table listed them
    // ... and DECIDE's TF_HOLD: runs that held new pixels back, held frames processed once shown or listed, frames
    // processed because the wait ran out (0..2), and the same at the last stats line
    uint32_t gpuHold[3] = {}, baseHold[3] = {};
    bool haveBaseline = false;
    uint32_t baseNew = 0, baseCalls = 0, baseForced = 0;
    // [temporal] frames: slice 0's counts (RingAdvance in temporal.hlsl), read the same way
    Ref<ID3D11Buffer> camStaging;
    // [temporal] depth=alpha: the depth's counts (DStats), read the same way; and whether the last frames had depth (the log
    // says when that changes: -1 not known yet, 0 none, 1 some)
    Ref<ID3D11Buffer> dstatsStaging;
    bool dstatsPending = false, haveDstats = false, haveDstatsBase = false;
    uint32_t dst[2 * 72] = {}, dstBase[2 * 72] = {}, dstSeen[2 * 4] = {};
    int depthState = -1;
    bool camPending = false, haveCam = false, haveCamBase = false;
    uint32_t cam[16] = {}, camBase[16] = {};
    // [temporal] poseSource: the frames the compositor's draws of each eye showed, newest first (StreamNoteCompPose), and where
    // the last run's poses came from (0 none, 1 the app, 2 the compositor)
    struct CompFrame { uint32_t id = 0; float pose[12] = {}; bool valid = false; } comp[2][2];
    int poseSrc = -1;
    LONGLONG compQpc = 0;          // when an eye draw of it was last read
    // ... and the same where SteamVR's table of frames is read on the GPU (POSE: its PState, made on first use); it starts
    // anew (poseGpuReset) when the stream does, and after runs posed on the CPU
    Buf poseGpu;
    bool poseGpuReset = true;
    // [temporal] shownOnly: FP's dispatch size (FP is dispatched indirectly), which the CPU writes before each run and POSE
    // zeroes for the run of a texture SteamVR doesn't show (made on first use)
    Buf fpArgs;
    // [temporal] depthWarp (made on first use, see the depthWarp section of temporal.hlsl): WPLAN's decisions and counts
    // (warp), the nearest depth per 16 x 16 input px of the newest frame (wmax), the warped picture that the compositor's
    // draws in the headset sample instead of the proxy (warpTex: the proxy's size, format and slices; one per stream: SteamVR
    // binds an eye's last three frames at once and shows one, whose run alone makes it), and WPLAN's and WARP's dispatch
    // sizes, which the CPU writes before each run (wargs: zero unless the run's refresh is warped; POSE zeroes them for a run
    // whose texture isn't the one shown)
    Buf warp, wargs;
    Tex wmax, wmask;               // (wmask: per REFINE cell, 1 = the warp moves it, 0 = it moves along with the head; WMASK)
    Ref<ID3D11Texture2D> warpTex;
    Ref<ID3D11UnorderedAccessView> warpUAV;
    D3D11_TEXTURE2D_DESC warpDesc = {};
    bool warpOk = false, warpFailed = false;
    // the plan for the refresh being drawn (StreamWarpPlan): made at its first draw in the headset, kept for its other draws
    // and its run
    LONGLONG planQpc = 0;
    bool planWarp = false;
    float planCorr = 0;            // the CPU's estimate of the correction (output px)
    uint32_t planFrame = 0;        // the game frame the last run of the texture shown was for (another one: a first showing)
    LONGLONG movedQpc = 0;         // ... and when (the eye's movement since the frame is counted once per refresh)
    LONGLONG warpRunQpc = 0;       // the last run that issued the warp
    // the warp buffer, read back now and then (the log, the nearest depth)
    Ref<ID3D11Buffer> warpStaging;
    bool warpPending = false, haveWarp = false, haveWarpBase = false;
    uint32_t warpRd[64] = {}, warpBase[64] = {};
    float nearAlpha = 1.0f;        // the largest alpha WPLAN last found in the area (1: not known, or not lately)
    LONGLONG nearQpc = 0;          // when it was read
    struct WarpCpu {               // the CPU's plans since the last log line (why: WarpInputs', 9 the table on the GPU not read
        uint32_t plans = 0, warped = 0, why[10] = {}, gpu = 0;   // right lately); gpu: those left to POSE
        uint32_t nFirst = 0, nAgain = 0;   // the eye's movement since the frame was rendered: at first showings, shown again
        double movedFirst = 0, movedAgain = 0, movedMax = 0;
        float corrMax = 0;
    } wc;
    uint64_t lastTexSerial = 0, lastBindSerial = 0;
    LONGLONG lastRunQpc = 0, lastBindQpc = 0;
    volatile LONG textures = 0;
    uint64_t runs = 0, runsInterval = 0;
    bool needReset = true;
    bool ok = false;
    size_t bytes = 0;

protected:
    ~Stream() override
    {
        for (auto &t : cur) t.Drop();
        for (auto &t : prev) t.Drop();
        for (auto &t : pack) t.Drop();
        for (auto &t : ofT1) t.Drop();
        for (auto &t : ofT2) t.Drop();
        flow4.Drop();
        flowLoc.Drop();
        flow2.Drop();
        flowPrev.Drop();
        model.Drop();
        hist[0].Drop();
        dhist[0].Drop();
        dhist[1].Drop();
        dstats.Drop();
        ring.Drop();
        cams.Drop();
        slide.Drop();
        warp.Drop();
        wargs.Drop();
        wmax.Drop();
        wmask.Drop();
        poseGpu.Drop();
        fpArgs.Drop();
        DeferRelease(warpUAV.Detach());
        DeferRelease(warpTex.Detach());
        DeferRelease(warpStaging.Detach());
        hist[1].Drop();
        fp.Drop();
        state.Drop();
        ctrl.Drop();
        args.Drop();
        DeferRelease(staging.Detach());
        DeferRelease(debugStaging.Detach());
        DeferRelease(camStaging.Detach());
        DeferRelease(dstatsStaging.Detach());
        InterlockedDecrement(&g_stats.liveStreams);
    }
};

namespace {

// Guards the stream list (a second D3D11 device could draw on another thread).
SRWLOCK g_streamLock = SRWLOCK_INIT;

// Heap-allocated and never freed (hooks may run during process teardown). Guarded by g_streamLock.
std::vector<Stream *> &Streams()
{
    static std::vector<Stream *> *v = new std::vector<Stream *>();
    return *v;
}

bool CreateTex(ID3D11Device *dev, Tex &t, UINT w, UINT h, UINT n, DXGI_FORMAT f, UINT bpp, size_t &bytes, bool zero = false)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = n;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    // zero: textures the passes write only in part but read further out (D3D11 leaves new contents undefined)
    std::vector<uint8_t> zeros;
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    if (zero) {
        zeros.assign((size_t)w * h * bpp, 0);
        init.assign(n, D3D11_SUBRESOURCE_DATA{ zeros.data(), w * bpp, w * h * bpp });
    }
    if (FAILED(dev->CreateTexture2D(&d, zero ? init.data() : nullptr, t.tex.Put()))) return false;
    UINT32 ours = 1;
    t.tex->SetPrivateData(kGuidOurs, sizeof(ours), &ours);
    D3D11_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Format = f;
    s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    s.Texture2DArray.MipLevels = 1;
    s.Texture2DArray.ArraySize = n;
    if (FAILED(dev->CreateShaderResourceView(t.tex.Get(), &s, t.srv.Put()))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = f;
    u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
    u.Texture2DArray.ArraySize = n;
    if (FAILED(dev->CreateUnorderedAccessView(t.tex.Get(), &u, t.uav.Put()))) return false;
    bytes += (size_t)w * h * n * bpp;
    return true;
}

bool CreateRaw(ID3D11Device *dev, Buf &b, UINT size, bool srv, bool indirect, uint8_t fill = 0)
{
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = size;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | (srv ? D3D11_BIND_SHADER_RESOURCE : 0);
    d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | (indirect ? D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS : 0);
    std::vector<uint8_t> zeros(size, fill);
    D3D11_SUBRESOURCE_DATA init = { zeros.data(), 0, 0 };
    if (FAILED(dev->CreateBuffer(&d, &init, b.buf.Put()))) return false;
    if (srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format = DXGI_FORMAT_R32_TYPELESS;
        s.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        s.BufferEx.NumElements = size / 4;
        s.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(dev->CreateShaderResourceView(b.buf.Get(), &s, b.srv.Put()))) return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = DXGI_FORMAT_R32_TYPELESS;
    u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = size / 4;
    u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    return SUCCEEDED(dev->CreateUnorderedAccessView(b.buf.Get(), &u, b.uav.Put()));
}

bool CreateStaging(ID3D11Device *dev, Ref<ID3D11Buffer> &out, UINT bytes = kStateBytes)
{
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = bytes;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(dev->CreateBuffer(&d, nullptr, out.Put()));
}

// Can a texture whose picture is at geo continue stream s? The picture must be the same size: to
// within a few pixels when it is a measured part of the texture (the measurement is only that
// exact), and s's rectangle must fit in the texture at the corner the picture is anchored to.
// *use = the geometry this texture then has on s.
bool Compatible(const Stream *s, const DevState *ds, const TexState *ts, UINT count, const LinkGeo &geo, LinkGeo *use)
{
    if (!(s->ok && s->dev == ds->dev.Get() && s->cfgGen == g_cfgGen && s->slices == count && s->xform == ts->plan.xform))
        return false;
    if (s->w == geo.cw && s->h == geo.ch && s->outW == geo.outW && s->outH == geo.outH) {
        if (use) *use = geo;
        return true;
    }
    if (s->scaleX != ts->plan.scaleX || s->scaleY != ts->plan.scaleY) return false;
    auto off = [](UINT a, UINT b) { return a > b ? a - b : b - a; };
    const UINT tw = ts->src.Width, th = ts->src.Height;
    if (off(s->w, geo.cw) > 24 || off(s->h, geo.ch) > 24 || s->w > tw + 8 || s->h > th + 8) return false;
    LinkGeo g = geo;
    if (geo.sx > 0) g.sx = tw > s->w ? tw - s->w : 0;   // anchored right / bottom
    if (geo.sy > 0) g.sy = th > s->h ? th - s->h : 0;
    g.cw = s->w;
    g.ch = s->h;
    g.outW = s->outW;
    g.outH = s->outH;
    g.ox = (UINT)std::min(floor(g.sx * s->scaleX + 0.5), (double)ts->plan.outW);
    g.oy = (UINT)std::min(floor(g.sy * s->scaleY + 0.5), (double)ts->plan.outH);
    g.full = g.sx == 0 && g.sy == 0 && g.cw == tw && g.ch == th && g.outW == ts->plan.outW && g.outH == ts->plan.outH;
    if (use) *use = g;
    return true;
}

// Streams in use (one only the list still holds is freed at the next sweep).
int CurrentStreams()
{
    int n = 0;
    for (Stream *s : Streams())
        if (s->cfgGen == g_cfgGen && s->RefCount() > 1) ++n;
    return n;
}

// One side of the area: `area` of the output, in whole 16-pixel tiles; nearly everything becomes
// everything (no thin spatial rim).
UINT AreaSide(UINT out, float area)
{
    if (area >= 0.999f) return out;
    const UINT r = ((UINT)ceilf((float)out * area / 16.0f)) * 16;
    return r + 32 >= out ? out : r;
}

UINT AreaBand(UINT outW, UINT outH) { return std::max(16u, (UINT)lroundf(0.02f * (float)std::min(outW, outH))); }

// The centred output rectangle that keeps history: the area of the width and height.
void PlanRegion(Stream *s, float area)
{
    s->rw = AreaSide(s->outW, area);
    s->rh = AreaSide(s->outH, area);
    s->rx = (s->outW - s->rw) / 2;
    s->ry = (s->outH - s->rh) / 2;
    s->foveated = s->rw < s->outW || s->rh < s->outH;
    s->band = s->foveated ? AreaBand(s->outW, s->outH) : 0u;
}

// Returns a stream holding two references (one for the list, one for the caller's link).
Stream *CreateStream(DevState *ds, const TexState *ts, UINT count, const OutSig &sig, const LinkGeo &geo)
{
    if (CurrentStreams() >= g_cfg.maxStreams) {
        if (InterlockedExchange(&g_capLogged, 1) == 0)
            LOGI("temporal: maxStreams (%d) reached; further textures use FSR 1. Raise [temporal] maxStreams "
                 "if the log shows more than two eyes' worth of textures.", g_cfg.maxStreams);
        return nullptr;
    }
    ID3D11Device *dev = ds->dev.Get();
    Stream *s = new Stream();
    s->dev = dev;
    s->cfgGen = g_cfgGen;
    s->w = geo.cw;
    s->h = geo.ch;
    s->slices = count;
    s->outW = geo.outW;
    s->outH = geo.outH;
    s->scaleX = ts->plan.scaleX;
    s->scaleY = ts->plan.scaleY;
    s->xform = ts->plan.xform;
    s->sig = sig;
    PlanRegion(s, RegionArea(g_cfg));
    s->lw[0] = s->w;
    s->lh[0] = s->h;
    for (int l = 1; l < 8; ++l) {
        s->lw[l] = (s->lw[l - 1] + 1) / 2;
        s->lh[l] = (s->lh[l - 1] + 1) / 2;
    }
    size_t &b = s->bytes;
    bool ok = true;
    for (int l = 1; l < 8 && ok; ++l)   // no full-resolution level: LUMA writes L1 directly
        ok = CreateTex(dev, s->cur[l], s->lw[l], s->lh[l], count, DXGI_FORMAT_R16_UNORM, 2, b) &&
             CreateTex(dev, s->prev[l], s->lw[l], s->lh[l], count, DXGI_FORMAT_R16_UNORM, 2, b);
    for (int l = 1; l < 8 && ok; ++l)   // (a few MB: kept whichever flow runs, so that switching needs no new stream)
        ok = CreateTex(dev, s->ofT1[l - 1], (s->lw[l] + 7) / 8, (s->lh[l] + 7) / 8, count, DXGI_FORMAT_R16G16_SINT, 4, b) &&
             CreateTex(dev, s->ofT2[l - 1], (s->lw[l] + 7) / 8, (s->lh[l] + 7) / 8, count, DXGI_FORMAT_R16G16_SINT, 4, b);
    for (int l = 1; l <= 3 && ok; ++l)
        ok = CreateTex(dev, s->pack[l], s->lw[l], s->lh[l], count, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, b);
    ok = ok && CreateTex(dev, s->flow4, s->lw[4], s->lh[4], count, DXGI_FORMAT_R16G16_FLOAT, 4, b) &&
         CreateTex(dev, s->flowLoc, s->lw[3], s->lh[3], count, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, b) &&
         CreateTex(dev, s->flow2, s->lw[2], s->lh[2], count, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, b, true) &&
         CreateTex(dev, s->flowPrev, s->lw[2], s->lh[2], count, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, b, true) &&
         CreateRaw(dev, s->model, 64 * count, true, false) &&
         CreateTex(dev, s->hist[0], s->rw, s->rh, count, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, b) &&
         CreateTex(dev, s->hist[1], s->rw, s->rh, count, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, b) &&
         CreateRaw(dev, s->fp, 16, false, false) && CreateRaw(dev, s->state, kStateBytes, false, false) &&
         CreateRaw(dev, s->ctrl, 16, true, false) && CreateRaw(dev, s->args, A_COUNT * 12, false, true) &&
         CreateStaging(dev, s->staging) && CreateStaging(dev, s->debugStaging);
    if (ok && g_cfg.depthAlpha) {
        ok = CreateTex(dev, s->dhist[0], s->rw, s->rh, count, DXGI_FORMAT_R16_FLOAT, 2, b) &&
             CreateTex(dev, s->dhist[1], s->rw, s->rh, count, DXGI_FORMAT_R16_FLOAT, 2, b) &&
             CreateRaw(dev, s->dstats, kDStatsStride * 2, false, false);
        if (ok) CreateStaging(dev, s->dstatsStaging, kDStatsStride * 2);   // (without it: no line in the log)
    }
    // ([temporal] frames: the ring is made at the stream's first run as an eye's, EnsureRing)
    if (!ok) {
        LOGE("temporal: could not allocate a %ux%u x%u -> %ux%u history (out of video memory?); using FSR 1",
             s->w, s->h, count, s->outW, s->outH);
        s->Release();
        return nullptr;
    }
    s->ok = true;
    s->AddRef();   // list reference
    Streams().push_back(s);
    char fov[96] = "history covers the whole image";
    if (s->foveated)
        snprintf(fov, sizeof(fov), "history in the centre %ux%u at (%u,%u), blend band %u px", s->rw, s->rh, s->rx, s->ry, s->band);
    char part[96] = "";
    if (!geo.full)
        snprintf(part, sizeof(part), " (the part at %u,%u of a %ux%u texture)", geo.sx, geo.sy, ts->src.Width, ts->src.Height);
    LOGI("temporal: stream #%d created for %ux%u%s x%u (%s) -> %ux%u, %s, %.0f MB, output rt %ux%u vp (%d,%d %dx%d)%s", s->id,
         s->w, s->h, part, count, XformName(s->xform), s->outW, s->outH, fov, s->bytes / (1024.0 * 1024.0), sig.rtW, sig.rtH,
         sig.vx, sig.vy, sig.vw, sig.vh, sig.valid ? "" : " (no render target)");
    return s;
}

void ReadCounters(const uint32_t *st, uint32_t &newFrames, uint32_t &calls, uint32_t &forced, uint32_t &early, uint32_t hold[3])
{
    newFrames = st[12];
    calls = st[13];
    forced = st[14];
    early = st[16];
    hold[0] = st[17];
    hold[1] = st[19] & 0xffffu;
    hold[2] = st[19] >> 16;
}

} // namespace

OutSig CaptureOutSig(ID3D11DeviceContext *ctx)
{
    OutSig sig;
    ID3D11RenderTargetView *rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    if (rtv) {
        Ref<ID3D11Resource> r;
        rtv->GetResource(r.Put());
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        if (r) r->GetType(&dim);
        Ref<ID3D11Texture2D> t;
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D &&
            SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void **)t.Put()))) {
            D3D11_TEXTURE2D_DESC d;
            t->GetDesc(&d);
            sig.rtW = d.Width;
            sig.rtH = d.Height;
            sig.rtFmt = d.Format;
        }
        rtv->Release();
    }
    UINT n = 1;
    D3D11_VIEWPORT vp = {};
    ctx->RSGetViewports(&n, &vp);
    if (n >= 1) {
        sig.vx = (int)vp.TopLeftX;
        sig.vy = (int)vp.TopLeftY;
        sig.vw = (int)vp.Width;
        sig.vh = (int)vp.Height;
    }
    sig.valid = sig.rtW > 0;
    return sig;
}

StreamLink *FindLink(TexState *ts, UINT first, UINT count)
{
    for (int i = 0; i < ts->nlinks; ++i)
        if (ts->links[i].first == first && ts->links[i].count == count) return &ts->links[i];
    return nullptr;
}

namespace {

bool CreateLinkBuffer(ID3D11Device *dev, StreamLink &l)
{
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = 16;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    const uint32_t zeros[4] = {};
    D3D11_SUBRESOURCE_DATA init = { zeros, 0, 0 };
    if (FAILED(dev->CreateBuffer(&d, &init, &l.linkBuf))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = DXGI_FORMAT_R32_TYPELESS;
    u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = 4;
    u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(dev->CreateUnorderedAccessView(l.linkBuf, &u, &l.linkUAV))) {
        l.linkBuf->Release();
        l.linkBuf = nullptr;
        return false;
    }
    return true;
}

// ---- content rectangles -------------------------------------------------------------------------

// Probes on the render thread's list (references held), guarded by g_workLock.
std::vector<ContentProbe *> &Probes()
{
    static std::vector<ContentProbe *> *v = new std::vector<ContentProbe *>();
    return *v;
}

volatile LONG g_probeFailLogged = 0;
volatile LONG g_contentLogBudget = 64;

ContentProbe *EnsureProbe(DevState *ds, TexState *ts)
{
    if (ts->probe) return ts->probe->mem ? ts->probe.Get() : nullptr;   // a failed allocation stays failed
    if (!g_cfg.detectContent || ts->gen != g_cfgGen) return nullptr;
    Ref<ContentProbe> p(new ContentProbe(), false);
    p->dev = ds->dev.Get();
    p->texW = ts->src.Width;
    p->texH = ts->src.Height;
    p->slices = ts->src.ArraySize;
    p->rw = p->texW;
    p->rh = p->texH;
    ts->probe = p;
    const UINT blocks = ((p->texW + 7) / 8) * ((p->texH + 7) / 8) * p->slices;
    Buf mem, box;
    Ref<ID3D11Buffer> staging;
    if (!CreateRaw(ds->dev.Get(), mem, blocks * 4, false, false) || !CreateRaw(ds->dev.Get(), box, 16, false, false, 0xFF) ||
        !CreateStaging(ds->dev.Get(), staging, 16)) {
        if (InterlockedExchange(&g_probeFailLogged, 1) == 0)
            LOGE("content: could not allocate change detection for a %ux%u texture; its render size stays unknown", p->texW, p->texH);
        return nullptr;
    }
    p->mem = mem.buf;
    p->memUAV = mem.uav;
    p->box = box.buf;
    p->boxUAV = box.uav;
    p->staging = staging;
    p->AddRef();   // the list's reference
    Probes().push_back(p.Get());
    return p.Get();
}

// Until then (QPC), after the app's notice of a resolution change: short windows, short memory.
LONGLONG g_probeFastUntil = 0;   // guarded by g_workLock

typedef ContentProbe::Box Box;

bool BoxDiffers(const Box &a, const Box &c, UINT tol)
{
    auto off = [](UINT x, UINT y) { return x > y ? x - y : y - x; };
    return off(a.x0, c.x0) > tol || off(a.y0, c.y0) > tol || off(a.x1, c.x1) > tol || off(a.y1, c.y1) > tol;
}

Box ProbeRect(const ContentProbe *p) { return { p->rx, p->ry, p->rx + p->rw, p->ry + p->rh }; }

// Another texture of the same eye, drawn there lately.
bool PoolPeer(const ContentProbe *p, const ContentProbe *q, LONGLONG now)
{
    return q != p && !q->dead && q->dev == p->dev && p->pool >= 0 && q->pool == p->pool && q->poolEpoch == p->poolEpoch &&
           now - q->drawQpc < g_qpf.QuadPart;
}

// Does q's own latest evidence show a picture of r's size? Its latest changes lie in r and reach
// r's far edges. (The game renders into the top-left corner; r must fit the texture.)
bool ProbeFits(const ContentProbe *q, const Box &r, LONGLONG now)
{
    if (r.x0 != 0 || r.y0 != 0 || r.x1 > q->texW || r.y1 > q->texH) return false;
    if (q->newestQpc == 0 || now - q->newestQpc > 2 * g_qpf.QuadPart) return false;   // nothing seen lately
    const Box &n = q->newest;
    return n.x0 < 24 && n.y0 < 24 && n.x1 <= r.x1 + 8 && n.y1 <= r.y1 + 8 && n.x1 + 24 >= r.x1 && n.y1 + 24 >= r.y1;
}

void ProbeAccept(ContentProbe *p, const Box &r, LONGLONG now, const char *how)
{
    const UINT W = p->texW, H = p->texH;
    p->rx = r.x0;
    p->ry = r.y0;
    p->rw = r.x1 - r.x0;
    p->rh = r.y1 - r.y0;
    p->sub = p->rw < W || p->rh < H;
    p->gen++;
    p->candN = 0;
    p->acceptQpc = now;
    // windows from before the change (larger than the rectangle now) no longer count
    for (int k = 0; k < 8; ++k) {
        Box &e = p->ring[k];
        if (e.x1 != 0 && (e.x1 > r.x1 + 8 || e.y1 > r.y1 + 8 || e.x0 + 8 < r.x0 || e.y0 + 8 < r.y0)) e = Box{};
    }
    if (InterlockedDecrement(&g_contentLogBudget) >= 0) {
        if (p->sub)
            LOGI("content: a %ux%u texture holds a %ux%u picture at (%u,%u) (the app renders into part of it)%s", W, H, p->rw,
                 p->rh, p->rx, p->ry, how);
        else
            LOGI("content: a %ux%u texture is used whole%s", W, H, how);
    }
}

// p just took a new rectangle: the other textures of its eye whose latest changes show the same
// picture take it too, in the same moment, so the eye's textures never sit on two histories.
void ProbeAlignPool(ContentProbe *p, LONGLONG now)
{
    if (p->pool < 0) return;
    const Box r = ProbeRect(p);
    for (ContentProbe *q : Probes())
        if (PoolPeer(p, q, now) && BoxDiffers(r, ProbeRect(q), 0) && ProbeFits(q, r, now))
            ProbeAccept(q, r, now, " (with the other textures of its eye)");
}

// p's latest window fits the rectangle another texture of its eye took last: take it as well (a
// texture that saw the change later, or a new one).
bool ProbeJoinPool(ContentProbe *p, LONGLONG now)
{
    if (p->pool < 0) return false;
    const ContentProbe *best = nullptr;
    for (const ContentProbe *q : Probes())
        if (PoolPeer(p, q, now) && q->acceptQpc != 0 && (!best || q->acceptQpc > best->acceptQpc)) best = q;
    if (!best) return false;
    const Box r = ProbeRect(best);
    if (!BoxDiffers(r, ProbeRect(p), 0) || !ProbeFits(p, r, now)) return false;
    ProbeAccept(p, r, now, " (like the other textures of its eye)");
    return true;
}

// One observation window is over: b = min x, min y, ~max x, ~max y of the samples that changed
// (all ones: none). Updates the accepted rectangle when the evidence is clear.
void ProbeWindow(ContentProbe *p, const uint32_t *b, LONGLONG now)
{
    const UINT W = p->texW, H = p->texH;
    Box w = {};
    if (b[0] != ~0u && b[0] < W && b[1] < H) {
        // the outermost changed samples: each block samples one pixel at its own spot, so along an
        // edge of the picture (hundreds of blocks) some block samples its last row or column
        w.x0 = b[0];
        w.y0 = b[1];
        w.x1 = std::min(W, (~b[2]) + 1);
        w.y1 = std::min(H, (~b[3]) + 1);
        p->active++;
        p->newest = w;
        p->newestQpc = now;
    }
    p->ring[p->ringHead] = w;
    p->ringHead = (p->ringHead + 1) % 8;
    if (p->ringN < 8) p->ringN++;
    if (w.x1 != 0 && ProbeJoinPool(p, now)) return;
    // the newest windows with changes: all eight kept, or after a resolution change the last two
    // (what came before the change says nothing about the picture now)
    const int keep = now < g_probeFastUntil ? 2 : 8;
    Box u = { ~0u, ~0u, 0, 0 };
    int n = 0;
    for (int i = 0; i < p->ringN && n < keep; ++i) {
        const Box &r = p->ring[(p->ringHead + 7 - i) % 8];
        if (r.x1 == 0) continue;
        u.x0 = std::min(u.x0, r.x0);
        u.y0 = std::min(u.y0, r.y0);
        u.x1 = std::max(u.x1, r.x1);
        u.y1 = std::max(u.y1, r.y1);
        ++n;
    }
    if (n == 0 || p->active < 3) return;   // too little to go on (yet)
    if (u.x0 < 8) u.x0 = 0;                // within a block of an edge reaches it
    if (u.y0 < 8) u.y0 = 0;
    if (u.x1 + 8 > W) u.x1 = W;
    if (u.y1 + 8 > H) u.y1 = H;
    // A viewport scaled down from one corner keeps the texture's shape. Changes of any other shape
    // (say a still scene where only an animated part changes) say nothing about the rectangle,
    // unless they reach outside it: then the whole texture, to be safe.
    auto differs = BoxDiffers;
    const Box cur = ProbeRect(p);
    const UINT cw = u.x1 - u.x0, ch = u.y1 - u.y0;
    const bool corner = (u.x0 == 0 || u.x1 == W) && (u.y0 == 0 || u.y1 == H);
    const double shape = ((double)cw / (double)ch) / ((double)W / (double)H);
    Box r = u;
    if (!(corner && cw >= W / 4 && ch >= H / 4 && fabs(shape - 1.0) < 0.03)) {
        const bool outside = u.x0 + 16 < cur.x0 || u.y0 + 16 < cur.y0 || u.x1 > cur.x1 + 16 || u.y1 > cur.y1 + 16;
        if (!outside) {
            p->candN = 0;
            return;
        }
        r = { 0, 0, W, H };
    }
    if (!differs(r, cur, 16)) {
        p->candN = 0;
        return;
    }
    // The game drawing outside the rectangle is taken at once; a smaller one must hold for two
    // windows (it only shows once the older windows have left the ring).
    const bool grows = r.x0 < cur.x0 || r.y0 < cur.y0 || r.x1 > cur.x1 || r.y1 > cur.y1;
    if (p->candN > 0 && !differs(r, p->cand, 8)) p->candN++;
    else {
        p->cand = r;
        p->candN = 1;
    }
    if (!grows && p->candN < 2) return;
    // within a few pixels of what another texture of the eye renders: the same picture (the
    // changed samples' extent varies by a pixel or two between textures), so exactly the same
    // rectangle, or the two would be on different histories
    if (p->pool >= 0)
        for (const ContentProbe *q : Probes()) {
            const Box qr = ProbeRect(q);
            if (PoolPeer(p, q, now) && qr.x0 == 0 && qr.y0 == 0 && qr.x1 <= W && qr.y1 <= H && !differs(r, qr, 8)) {
                r = qr;
                break;
            }
        }
    if (!differs(r, cur, 0)) {
        p->candN = 0;
        return;
    }
    ProbeAccept(p, r, now, "");
    ProbeAlignPool(p, now);
}

// ---- eye pools -------------------------------------------------------------------------------

// The last draws into one eye viewport. What matters is whether textures on different histories
// take turns there (the compositor shows one, then the other): one texture simply replacing
// another (a new swapchain, a re-plan) is not that.
struct PoolDraw {
    uint64_t serial;
    int streamId;          // 0 = spatial path
    DXGI_FORMAT fmt;
    UINT texW, texH;
    LONGLONG qpc;
};
struct Pool {
    OutSig sig;
    PoolDraw d[16];        // ring, oldest first from head
    int head = 0, n = 0;
    LONGLONG lastQpc = 0, mixedSince = 0, holdUntil = 0;
    LONGLONG mixedSeen = 0;   // the last draw that found the eye mixed
    LONGLONG relinkQpc = 0;   // a texture of this eye last left its history for a new content rectangle
    uint32_t epoch = 0;       // tells a slot's pools apart when it is reused for another viewport
};
Pool g_pools[4];   // guarded by g_workLock
int g_poolN = 0;
uint32_t g_poolEpochs = 0;

bool SameShape(UINT w0, UINT h0, UINT w1, UINT h1)
{
    const double a = ((double)w0 / (double)h0) / ((double)w1 / (double)h1);
    return fabs(a - 1.0) < 0.03;
}

bool PoolHeld(int pool, LONGLONG now) { return pool >= 0 && pool < g_poolN && g_pools[pool].holdUntil > now; }

// Interleaved: among the recent draws of textures like (fmt, w x h), a history comes back after
// another one was drawn (X .. Y .. X). Each draw counts with the history its texture is on now (its
// latest draw), so once an eye's textures have all moved to a new history the eye is no longer
// mixed, however their earlier draws went; and a texture not drawn since one of the eye's textures
// moved to a new rectangle does not count yet (it moves too when it is drawn next, if it shows the
// same picture: its rectangle changed in the same moment).
bool PoolInterleaved(const Pool &P, DXGI_FORMAT fmt, UINT w, UINT h, LONGLONG now)
{
    int prev = -1, closed[16], nclosed = 0;
    for (int i = 0; i < P.n; ++i) {
        const PoolDraw &d = P.d[(P.head + i) % 16];
        if (now - d.qpc > g_qpf.QuadPart || d.fmt != fmt || !SameShape(d.texW, d.texH, w, h)) continue;
        int id = d.streamId;
        LONGLONG latest = d.qpc;
        for (int j = i + 1; j < P.n; ++j) {
            const PoolDraw &e = P.d[(P.head + j) % 16];
            if (e.serial == d.serial) {
                id = e.streamId;
                latest = e.qpc;
            }
        }
        if (latest < P.relinkQpc) continue;
        if (prev >= 0 && id != prev && nclosed < 16) closed[nclosed++] = prev;
        for (int c = 0; c < nclosed; ++c)
            if (closed[c] == id) return true;
        prev = id;
    }
    return false;
}

volatile LONG g_pausedDraws = 0;   // draws sent to the spatial path because their eye was mixed (tests)

// Picks an existing stream to continue (rotating pool) or creates one. Caller holds g_streamLock.
Stream *AttachStream(DevState *ds, ID3D11DeviceContext *ctx, TexState *ts, ViewEntry *ve, LONGLONG now, LinkGeo &geo)
{
    OutSig sig = CaptureOutSig(ctx);
    Stream *s = nullptr;
    // When each eye has its own viewport in a larger render target, the viewport says which eye a
    // texture is, so textures drawn back to back there (the compositor draws every texture of
    // the app's swapchain each frame) are the same eye. Otherwise two textures bound moments
    // apart may be the two eyes, and only a later texture can continue a stream.
    const bool eyeByViewport = sig.valid && (sig.vx != 0 || sig.vy != 0 || sig.vw < (int)sig.rtW || sig.vh < (int)sig.rtH);
    if (g_cfg.linkPools && sig.valid) {
        Stream *cand = nullptr;
        LinkGeo candGeo;
        int same = 0;
        for (Stream *x : Streams()) {
            LinkGeo g;
            if (x->RefCount() <= 1 || !(x->sig == sig) || !Compatible(x, ds, ts, ve->count, geo, &g)) continue;
            ++same;
            // several (an eye viewport after textures moved between histories): the busiest, then the latest
            if (!cand || x->textures > cand->textures || (x->textures == cand->textures && x->lastBindQpc > cand->lastBindQpc)) {
                cand = x;
                candGeo = g;
            }
        }
        const LONGLONG gap = (LONGLONG)(g_cfg.linkGapMs * (double)g_qpf.QuadPart / 1000.0);
        // (in an eye's own viewport this texture can't be the other eye, whatever was bound last)
        if (cand && (eyeByViewport ? same >= 1 : (same == 1 && cand->lastBindSerial != ts->serial && now - cand->lastBindQpc > gap))) {
            s = cand;
            s->AddRef();
            geo = candGeo;
            LOGI("temporal: texture #%llu (%ux%u, slices %u..%u) continues stream #%d: same eye (%s)", (unsigned long long)ts->serial,
                 ts->src.Width, ts->src.Height, ve->first, ve->first + ve->count - 1, s->id,
                 eyeByViewport ? "same viewport): another texture of the app's swapchain" : "next texture of a rotating pool)");
        } else if (same > 1) {
            LOGV("temporal: %d streams render to the same place; texture #%llu gets its own history",
                 same, (unsigned long long)ts->serial);
        }
    }
    if (!s) s = CreateStream(ds, ts, ve->count, sig, geo);
    if (s) InterlockedIncrement(&s->textures);
    return s;
}

volatile LONG g_relinkLogBudget = 64;

} // namespace

StreamLink *ResolveStream(DevState *ds, ID3D11DeviceContext *ctx, ViewEntry *ve, LONGLONG now)
{
    TexState *ts = ve->tex.Get();
    const LONG gen = ts->probe ? ts->probe->gen : 0;
    if (StreamLink *l = FindLink(ts, ve->first, ve->count)) {
        const bool hold = PoolHeld(l->pool, now);
        if (l->stream && (hold || gen != l->geoGen)) {
            // The content rectangle moved (the game renders into another part of the texture), or
            // this eye is held on the spatial path: leave the history.
            if (!hold && InterlockedDecrement(&g_relinkLogBudget) >= 0)
                LOGI("temporal: texture #%llu now renders %ux%u at (%u,%u); leaving stream #%d", (unsigned long long)ts->serial,
                     ts->probe->rw, ts->probe->rh, ts->probe->rx, ts->probe->ry, l->stream->id);
            if (!hold && l->pool >= 0 && l->pool < g_poolN) g_pools[l->pool].relinkQpc = now;
            AcquireSRWLockExclusive(&g_streamLock);
            ReleaseStreamRef(l->stream);
            l->stream = nullptr;
            ReleaseSRWLockExclusive(&g_streamLock);
            l->retryQpc = hold ? now : 0;
            l->written = false;
        } else if (!l->stream && gen != l->geoGen) {
            l->retryQpc = 0;   // on the spatial path: try again at once with the new rectangle
        }
        // A range on the spatial path tries for a history again now and then (an allocation may
        // succeed now), at once after a content change, and when another history was let go.
        if (!l->stream && !hold && g_cfg.maxStreams > 0 && l->linkUAV &&
            (l->retryQpc == 0 || now - l->retryQpc > 2 * g_qpf.QuadPart || l->freedSeen != g_streamsFreed)) {
            l->retryQpc = now;
            l->freedSeen = g_streamsFreed;
            l->geo = ContentGeo(ts);
            l->geoGen = gen;
            AcquireSRWLockExclusive(&g_streamLock);
            l->stream = AttachStream(ds, ctx, ts, ve, now, l->geo);
            l->written = false;
            ReleaseSRWLockExclusive(&g_streamLock);
        }
        return l;
    }
    if (ts->nlinks >= 2) return nullptr;

    StreamLink &l = ts->links[ts->nlinks++];
    l.first = ve->first;
    l.count = ve->count;
    l.written = false;
    l.retryQpc = now;
    l.stream = nullptr;
    l.pool = -1;
    l.geo = ContentGeo(ts);
    l.geoGen = gen;
    l.freedSeen = g_streamsFreed;
    if (g_cfg.maxStreams > 0 && CreateLinkBuffer(ds->dev.Get(), l)) {
        AcquireSRWLockExclusive(&g_streamLock);
        l.stream = AttachStream(ds, ctx, ts, ve, now, l.geo);   // null: this slice range stays on the spatial path
        ReleaseSRWLockExclusive(&g_streamLock);
    }
    return &l;
}

void ReleaseLink(StreamLink &l)
{
    if (l.stream) ReleaseStreamRef(l.stream);
    l.stream = nullptr;
    DeferRelease(l.linkUAV);
    DeferRelease(l.linkBuf);
    l.linkUAV = nullptr;
    l.linkBuf = nullptr;
}

void ReleaseStreamRef(Stream *s)
{
    if (InterlockedDecrement(&s->textures) == 0) InterlockedIncrement(&g_streamsFreed);
    s->Release();
}

bool StreamWantsRun(StreamLink *link, TexState *ts, LONGLONG now, LONGLONG dedupeTicks)
{
    Stream *s = link->stream;
    if (!link->written) return true;
    return !(s->lastTexSerial == ts->serial && s->lastRunQpc != 0 && now - s->lastRunQpc < dedupeTicks);
}

void StreamTouch(StreamLink *link, TexState *ts, LONGLONG now)
{
    link->stream->lastBindQpc = now;
    link->stream->lastBindSerial = ts->serial;
}

namespace {

// Which eye a stream shows: the viewport it is drawn into (left or right half of the compositor's
// target), else the slice of a two-slice texture; -1 when neither says.
int StreamSide(const Stream *s, const StreamLink *link, const TexState *ts)
{
    const OutSig &g = s->sig;
    if (g.valid && g.rtW > 0 && g.vw > 0 && (UINT)g.vw < g.rtW) return (g.vx + g.vw / 2) < (int)g.rtW / 2 ? 0 : 1;
    if (link->count == 1 && ts->src.ArraySize == 2) return (int)link->first;
    return -1;
}

// Where the region with history is this frame: centred, or around the gaze. It moves only once
// the gaze leaves a small zone around its centre (fixational eye movements leave it alone; every
// move costs the history in the strip it uncovers). Also places the gaze ring and the calibration
// cross for the output passes.
void PlaceRegion(Stream *s, int side, TParams &p)
{
    p.marks[0] = p.marks[1] = p.marks[2] = p.marks[3] = ~0u;
    float u = 0, v = 0;
    const bool live = GazePoint(side, &u, &v);
    if (s->foveated) {
        if (!g_cfg.gazeFollow) {
            s->rx = (s->outW - s->rw) / 2;
            s->ry = (s->outH - s->rh) / 2;
        } else if (live) {
            const float cx = u * (float)s->outW, cy = v * (float)s->outH;
            const float dead = g_cfg.gazeDeadzone * (float)s->outW;
            if (fabsf(cx - (s->rx + 0.5f * s->rw)) > dead || fabsf(cy - (s->ry + 0.5f * s->rh)) > dead) {
                const long x = lroundf(cx - 0.5f * s->rw), y = lroundf(cy - 0.5f * s->rh);
                s->rx = (UINT)std::max(0L, std::min(x, (long)(s->outW - s->rw)));
                s->ry = (UINT)std::max(0L, std::min(y, (long)(s->outH - s->rh)));
            }
        }   // tracking lost: stay where it is
    }
    if (live && GazeShowRing()) {
        p.marks[0] = (uint32_t)lroundf(u * s->outW);
        p.marks[1] = (uint32_t)lroundf(v * s->outH);
    }
    if (GazeCalibrating()) {
        GazeTarget(side, &u, &v);
        p.marks[2] = (uint32_t)lroundf(u * s->outW);
        p.marks[3] = (uint32_t)lroundf(v * s->outH);
    }
}

} // namespace

void SpatialSpan(const TexState *ts, LONGLONG now, uint32_t span[4])
{
    const UINT ow = ts->plan.outW, oh = ts->plan.outH;
    const LinkGeo g = ContentGeo(ts);
    if (g.full || now < g_probeFastUntil) {
        span[0] = span[1] = 0;
        span[2] = ow;
        span[3] = oh;
        return;
    }
    const UINT m = (UINT)ceil(48.0 * std::max(ts->plan.scaleX, ts->plan.scaleY));   // as Temporal's OUTER band
    const UINT x0 = g.ox > m ? g.ox - m : 0, y0 = g.oy > m ? g.oy - m : 0;
    const UINT x1 = std::min(ow, g.ox + g.outW + m), y1 = std::min(oh, g.oy + g.outH + m);
    span[0] = x0;
    span[1] = y0;
    span[2] = x1 - x0;
    span[3] = y1 - y0;
}

bool PlaceSpatialArea(TexState *ts, UINT first, UINT count, int side, SpatialArea &a)
{
    const LinkGeo g = ContentGeo(ts);
    a.content[0] = g.ox; a.content[1] = g.oy; a.content[2] = g.ox + g.outW; a.content[3] = g.oy + g.outH;
    const UINT rw = AreaSide(g.outW, RegionArea(g_cfg)), rh = AreaSide(g.outH, RegionArea(g_cfg));
    const UINT sw = std::max(rw, AreaSide(g.outW, SharpArea(g_cfg))), sh = std::max(rh, AreaSide(g.outH, SharpArea(g_cfg)));
    const bool on = (rw < g.outW || rh < g.outH) && count <= 2;
    a.sharpBeyond = sw > rw || sh > rh;
    a.band = on ? AreaBand(g.outW, g.outH) : 0u;
    for (UINT z = 0; z < std::min(count, 2u); ++z) {
        // the eye: an array of both holds it in its slice, otherwise the viewport said
        const int eye = (ts->src.ArraySize == 2 && first + z < 2) ? (int)(first + z) : side;
        TexState::Area &st = ts->area[z];
        if (!st.valid || st.w != rw || st.h != rh) {   // (a new size or picture: centred)
            st.x = (g.outW - rw) / 2;
            st.y = (g.outH - rh) / 2;
            st.w = rw;
            st.h = rh;
            st.valid = true;
        }
        float u = 0, v = 0;
        const bool live = GazePoint(eye, &u, &v);
        if (!g_cfg.gazeFollow) {
            st.x = (g.outW - rw) / 2;
            st.y = (g.outH - rh) / 2;
        } else if (live) {   // as a stream's region: moves once the gaze leaves a small zone around its centre
            const float cx = u * (float)g.outW, cy = v * (float)g.outH, dead = g_cfg.gazeDeadzone * (float)g.outW;
            if (fabsf(cx - (st.x + 0.5f * rw)) > dead || fabsf(cy - (st.y + 0.5f * rh)) > dead) {
                const long x = lroundf(cx - 0.5f * rw), y = lroundf(cy - 0.5f * rh);
                st.x = (UINT)std::max(0L, std::min(x, (long)(g.outW - rw)));
                st.y = (UINT)std::max(0L, std::min(y, (long)(g.outH - rh)));
            }
        }
        a.region[z][0] = g.ox + st.x; a.region[z][1] = g.oy + st.y; a.region[z][2] = rw; a.region[z][3] = rh;
        const long sx = (long)(st.x + rw / 2) - (long)(sw / 2), sy = (long)(st.y + rh / 2) - (long)(sh / 2);   // centred on it
        a.sharp[z][0] = g.ox + (UINT)std::max(0L, std::min(sx, (long)(g.outW - sw)));
        a.sharp[z][1] = g.oy + (UINT)std::max(0L, std::min(sy, (long)(g.outH - sh)));
        a.sharp[z][2] = sw; a.sharp[z][3] = sh;
        if (live && GazeShowRing()) {
            a.marks[z][0] = g.ox + (uint32_t)lroundf(u * g.outW);
            a.marks[z][1] = g.oy + (uint32_t)lroundf(v * g.outH);
        }
        if (GazeCalibrating()) {
            GazeTarget(eye, &u, &v);
            a.marks[z][2] = g.ox + (uint32_t)lroundf(u * g.outW);
            a.marks[z][3] = g.oy + (uint32_t)lroundf(v * g.outH);
        }
    }
    return on;
}

namespace {

// Which grid cells the motion passes cover: the input footprint of the output region plus a
// margin for their windows and for the flow interpolation in ACCUM.
void FillRegionParams(const Stream *s, bool localSearch, TParams &p)
{
    const float sx = (float)s->w / (float)s->outW, sy = (float)s->h / (float)s->outH;
    const float ix0 = s->rx * sx, ix1 = (s->rx + s->rw) * sx, iy0 = s->ry * sy, iy1 = (s->ry + s->rh) * sy;
    auto lo = [](float v, float cell, int margin) { return std::max(0, (int)floorf(v / cell) - margin); };
    auto hi = [](float v, float cell, int margin, UINT n) { return std::min((int)n, (int)ceilf(v / cell) + margin); };
    p.region[0] = s->rx; p.region[1] = s->ry; p.region[2] = s->rw; p.region[3] = s->rh;

    // refinement: L2 cells (4 px), 2 cells of margin for ACCUM's bilinear flow lookup
    const int r0x = lo(ix0, 4.0f, 2), r1x = hi(ix1, 4.0f, 2, s->lw[2]);
    const int r0y = lo(iy0, 4.0f, 2), r1y = hi(iy1, 4.0f, 2, s->lh[2]);
    p.refCells[0] = r0x; p.refCells[1] = r0y; p.refCells[2] = r1x - r0x; p.refCells[3] = r1y - r0y;

    // Lucas-Kanade: L3 cells (8 px). With the local search, REFINE reads the cell under each of
    // its cells and the four neighbours, so every cell there; otherwise only the global fit reads
    // them and a sample of at most ~12k is plenty.
    int l0x, l1x, l0y, l1y;
    if (localSearch) {
        l0x = std::max(0, r0x / 2 - 1); l1x = std::min((int)s->lw[3], (r1x - 1) / 2 + 2);
        l0y = std::max(0, r0y / 2 - 1); l1y = std::min((int)s->lh[3], (r1y - 1) / 2 + 2);
    } else {
        l0x = lo(ix0, 8.0f, 0); l1x = hi(ix1, 8.0f, 0, s->lw[3]);
        l0y = lo(iy0, 8.0f, 0); l1y = hi(iy1, 8.0f, 0, s->lh[3]);
    }
    const double cells = (double)(l1x - l0x) * (double)(l1y - l0y);
    const UINT thin = cells > 12000.0 ? (UINT)ceil(sqrt(cells / 12000.0)) : 1u;
    const UINT lkStep = localSearch ? 1u : thin;
    p.lkCells[0] = l0x; p.lkCells[1] = l0y;
    p.lkCells[2] = (UINT)(l1x - l0x + lkStep - 1) / lkStep;
    p.lkCells[3] = (UINT)(l1y - l0y + lkStep - 1) / lkStep;
    p.strides[0] = lkStep;
    p.strides[1] = localSearch ? thin : 1u;

    // block search: L4 pixels (16 px), 2 of margin around the LK cells' predictors
    const int s0x = lo(ix0, 16.0f, 2), s1x = hi(ix1, 16.0f, 2, s->lw[4]);
    const int s0y = lo(iy0, 16.0f, 2), s1y = hi(iy1, 16.0f, 2, s->lh[4]);
    p.searchBox[0] = s0x; p.searchBox[1] = s0y; p.searchBox[2] = s1x - s0x; p.searchBox[3] = s1y - s0y;

    // The pyramid (luma, levels, gradient packs) and its copy for the next frame: only where the
    // motion passes read, the region and [temporal] workMargin input px around it (their windows,
    // the block search's reach and the motion of a frame); the rest of the image never needs it.
    const int m4 = (g_cfg.workMargin + 15) / 16;
    p.strides[3] = (UINT)(m4 * 16);
    p.work[0] = (UINT)lo(ix0, 16.0f, m4); p.work[1] = (UINT)lo(iy0, 16.0f, m4);
    p.work[2] = (UINT)hi(ix1, 16.0f, m4, s->lw[4]); p.work[3] = (UINT)hi(iy1, 16.0f, m4, s->lh[4]);
}

// The turn and the movement from an older eye pose to a newer one (world from eye, rows of 4), as ControlPoseFrame gives
// them from the app's: rotation rows Ro^T Rc, and where the newer eye is in the older eye's space, Ro^T (pc - po)
void PoseRel(const float *o, const float *c, float rel[12])
{
    const double d[3] = { (double)c[3] - o[3], (double)c[7] - o[7], (double)c[11] - o[11] };
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j)
            rel[i * 4 + j] = (float)((double)o[i] * c[j] + (double)o[4 + i] * c[4 + j] + (double)o[8 + i] * c[8 + j]);
        rel[i * 4 + 3] = (float)((double)o[i] * d[0] + (double)o[4 + i] * d[1] + (double)o[8 + i] * d[2]);
    }
}

volatile LONG g_srcSaid = 0;

// ---- [temporal] depthWarp ---------------------------------------------------------------------
// See the depthWarp section of temporal.hlsl. The CPU's part: the resources, the movement for each run (TParams, from the
// compositor's own poses read at the draw), and the plan for each refresh (warp or not), which says which view the
// compositor's draws in the headset sample.

// ---- [temporal] poseSource read on the GPU -------------------------------------------------------------------------------
// See POSE in temporal.hlsl: before a run whose draw's table of frames the CPU couldn't read (CompPose::gpuTable), the buffer
// SteamVR copies it from is copied into one of ours and POSE makes the run's parameters from it. The device's buffers (that
// copy, the run's parameters in and out, the constant buffer the passes read when issued one by one, POSE's counts) and the
// stream's record of its frames (PState), made on first use.
constexpr uint32_t CI_ON = 1, CI_FRAMES = 2, CI_WARP = 4, CI_RESET = 8, CI_APPSRC = 16, CI_PLANE = 32, CI_WARPRUN = 64,
                   CI_SHOWNONLY = 128;
constexpr UINT kTableBytes = 2800, kPoseStateBytes = 128, kPoseStatsBytes = 176;   // (PStats: 44 words)

bool EnsurePoseGpu(DevState *ds, Stream *s)
{
    if (ds->poseFailed) return false;
    ID3D11Device *dev = ds->dev.Get();
    if (!ds->poseOk) {
        Buf table, in, img, stats;
        D3D11_BUFFER_DESC cd = {};
        cd.ByteWidth = kTParamsBytes;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        Ref<ID3D11Buffer> cb, st;
        if (!(CreateRaw(dev, table, kTableBytes, true, false) && CreateRaw(dev, in, kTParamsBytes, true, false) &&
              CreateRaw(dev, img, kTParamsBytes, false, false) && CreateRaw(dev, stats, kPoseStatsBytes, false, false) &&
              SUCCEEDED(dev->CreateBuffer(&cd, nullptr, cb.Put())) && CreateStaging(dev, st, kPoseStatsBytes) && ds->cs[SH_T_POSE])) {
            ds->poseFailed = true;
            LOGE("temporal: no buffers (or no shader) for reading SteamVR's table of frames on the GPU; the app's poses stay in use");
            return false;
        }
        ds->poseTable = table.buf;
        ds->poseTableSRV = table.srv;
        ds->poseIn = in.buf;
        ds->poseInSRV = in.srv;
        ds->poseImg = img.buf;
        ds->poseImgUAV = img.uav;
        ds->poseCb = cb;
        ds->poseStats = stats.buf;
        ds->poseStatsUAV = stats.uav;
        ds->poseStatsStaging = st;
        ds->poseOk = true;
    }
    if (!s->poseGpu.uav) {
        if (!CreateRaw(dev, s->poseGpu, kPoseStateBytes, false, false)) {
            s->poseGpu.Drop();
            return false;
        }
        s->poseGpuReset = true;
    }
    return true;
}

// [temporal] shownOnly: FP's dispatch size in a buffer of the stream's own (FP dispatched indirectly), made on first use
bool EnsureFpArgs(DevState *ds, Stream *s)
{
    if (s->fpArgs.uav) return true;
    if (CreateRaw(ds->dev.Get(), s->fpArgs, 12, false, true)) return true;
    s->fpArgs.Drop();
    return false;
}

// Before r's passes, on ctx: the table of frames copied from the buffer SteamVR fills it from (once per batch of work: it
// is the same for all its runs, between the same two of SteamVR's command lists), and POSE run; r's parameters with the
// compositor's poses put in go into dest, the constant buffer the passes then read. Null when that buffer isn't there (r's
// own parameters go as they are then). The caller has saved the context's compute state.
ID3D11Buffer *IssuePose(ID3D11DeviceContext *ctx, DevState *ds, const StreamRun &r, ID3D11Buffer *dest)
{
    Stream *s = r.link->stream;
    if (!dest || !ds->poseOk || !s->poseGpu.uav) return nullptr;
    if (!ds->poseTableCopied) {
        Ref<ID3D11Buffer> src;
        UINT off = 0;
        if (!CompositorGpuTable(ds->dev.Get(), src.Put(), &off)) return nullptr;
        const D3D11_BOX box = { off, 0, 0, off + kTableBytes, 1, 1 };
        ctx->CopySubresourceRegion(ds->poseTable.Get(), 0, 0, 0, 0, src.Get(), 0, &box);
        ds->poseTableCopied = true;
    }
    ctx->UpdateSubresource(ds->poseIn.Get(), 0, nullptr, &r.p, 0, 0);
    SetCS(ctx, ds->cs[SH_T_POSE].Get());
    const bool fpi = (r.shape & SHAPE_FPI) != 0;   // ([temporal] shownOnly: what DECIDE would write, for a run that skips it)
    BindCS(ctx, { ds->poseInSRV.Get(), ds->poseTableSRV.Get() },
           { s->poseGpu.uav.Get(), ds->poseImgUAV.Get(), ds->poseStatsUAV.Get(), (r.shape & SHAPE_WARP) ? s->wargs.uav.Get() : nullptr,
             fpi ? s->fpArgs.uav.Get() : nullptr, fpi ? s->args.uav.Get() : nullptr, fpi ? s->ctrl.uav.Get() : nullptr,
             fpi ? s->state.uav.Get() : nullptr });
    ctx->Dispatch(1, 1, 1);
    BindCS(ctx, {}, {});   // (the args buffers must not stay bound as UAVs; the parameters are copied next)
    const D3D11_BOX all = { 0, 0, 0, kTParamsBytes, 1, 1 };
    ctx->CopySubresourceRegion(dest, 0, 0, 0, 0, ds->poseImg.Get(), 0, &all);
    return dest;
}

// [temporal] frames: the ring of the last frames, with each slot's pose and part (cams) and RINGCELL's slide, made at the
// stream's first run as an eye's (eye: one eye's viewport, or a texture's slice of both eyes: a picture SteamVR's poses
// and the projection are of). Never for the compositor's other textures: without an eye nothing has poses, every kept
// frame would be dropped at once, and in the session of 2026-12-03 six 1024 x 1024 streams of SteamVR's own backdrop
// each held a ring of 8 frames. Needs the depth history and typed stores to the ring's format; without them, or without
// the memory, frames is off for the stream (as without the setting). True: the stream keeps frames.
// The most input px a frame's part in the ring can span along one axis: the work area (FillRegionParams: the region's
// footprint in whole L4 px, workMargin round it), which RING copies; never more than the picture. region: the region's
// side (output px), out, in: the output's and the input's side, l4: the L4 level's.
UINT WorkSpan(UINT region, UINT out, UINT in, UINT l4)
{
    const int m4 = (g_cfg.workMargin + 15) / 16;
    // (ceil(x1 / 16) - floor(x0 / 16) is at most ceil((x1 - x0) / 16) + 1; one more for the rounding of x0 and x1)
    const UINT cells = (UINT)ceil((double)region * in / out / 16.0) + 2u + 2u * (UINT)m4;
    return std::min(in, 16u * std::min(cells, l4));
}

bool EnsureRing(DevState *ds, Stream *s, bool eye)
{
    if (s->frames) return true;
    if (!eye || s->ringFailed || !g_cfg.depthAlpha || g_cfg.frames < 2 || !s->dhist[0].tex ||
        !UavStoreSupported(ds, DXGI_FORMAT_R8G8B8A8_UNORM))
        return false;
    ID3D11Device *dev = ds->dev.Get();
    const UINT nf = (UINT)std::min(g_cfg.frames, 16), count = s->slices;
    // the work area only (the region and workMargin round it), wherever the region is: a frame is found again only there
    // (temporal.hlsl's RING; a change of workMargin makes the streams anew while frames is on)
    const UINT rw = WorkSpan(s->rw, s->outW, s->lw[0], s->lw[4]), rh = WorkSpan(s->rh, s->outH, s->lh[0], s->lh[4]);
    size_t b = 0;
    if (CreateTex(dev, s->ring, rw, rh, count * nf, DXGI_FORMAT_R8G8B8A8_UNORM, 4, b) &&
        CreateRaw(dev, s->cams, kCamsStride * count, true, false) &&
        CreateTex(dev, s->slide, s->lw[3], s->lh[3], count, DXGI_FORMAT_R32_UINT, 4, b)) {
        s->frames = nf;
        s->bytes += b + kCamsStride * count;
        CreateStaging(dev, s->camStaging, 64);   // (without it: no line in the log)
        LOGI("temporal: stream #%d keeps its last %u frames: the work area's %ux%u of the %ux%u picture, x%u, %.0f MB (the stream "
             "%.0f MB in all)", s->id, nf, rw, rh, s->lw[0], s->lh[0], count * nf, b / (1024.0 * 1024.0), s->bytes / (1024.0 * 1024.0));
        return true;
    }
    s->ring.Drop();
    s->cams.Drop();
    s->slide.Drop();
    s->ringFailed = true;
    LOGE("temporal: no memory for the last %u frames of a %ux%u picture; frames is off for it", nf, s->lw[0], s->lh[0]);
    return false;
}

// POSE's counts of this device, as last read back (TemporalPollPoses, every half second): the table of frames was read right
// lately, so a warp may be planned on it. Not from before the reader last let go of everything (CompositorGpuEpoch), nor
// another device's: each device's counts are its own.
bool PoseTableOk(const DevState *ds)
{
    return ds->poseTableOk && ds->poseTableOkEpoch == CompositorGpuEpoch();
}

bool WarpWanted(const Stream *s)
{
    return g_cfg.depthWarp && g_cfg.depthAlpha && g_cfg.headModel == 2 && g_cfg.poseSource != 2 && g_cfg.depthScale > 0.0f &&
           s->dhist[0].tex && s->slices <= 2 && !s->warpFailed;
}

// The stream's warp resources, and the warped picture in the size and format of ts's proxy (a texture of another size
// than the one it has: not warped). False: none.
bool EnsureWarp(DevState *ds, Stream *s, TexState *ts)
{
    if (!WarpWanted(s) || !ts->proxy) return false;
    ID3D11Device *dev = ds->dev.Get();
    if (!s->warpOk) {
        size_t b = 0;
        if (!(CreateRaw(dev, s->warp, kWarpBytes, true, false) && CreateRaw(dev, s->wargs, 24, false, true) &&
              CreateTex(dev, s->wmax, s->lw[4], s->lh[4], s->slices, DXGI_FORMAT_R16_FLOAT, 2, b, true) &&
              CreateTex(dev, s->wmask, s->lw[2], s->lh[2], s->slices, DXGI_FORMAT_R32_FLOAT, 4, b, true) &&
              CreateStaging(dev, s->warpStaging, kWarpBytes))) {
            s->warp.Drop(); s->wargs.Drop(); s->wmax.Drop(); s->wmask.Drop();
            s->warpFailed = true;
            LOGE("temporal: stream #%d: no memory for depthWarp's buffers; it is off for this stream", s->id);
            return false;
        }
        s->bytes += b + kWarpBytes;
        s->warpOk = true;
    }
    D3D11_TEXTURE2D_DESC pd;
    ts->proxy->GetDesc(&pd);
    if (s->warpTex && (s->warpDesc.Width != pd.Width || s->warpDesc.Height != pd.Height || s->warpDesc.ArraySize != pd.ArraySize ||
                       s->warpDesc.Format != pd.Format))
        return false;   // (one of the eye's textures of another size: left alone)
    if (!s->warpTex) {
        HRESULT hr = dev->CreateTexture2D(&pd, nullptr, s->warpTex.Put());
        if (SUCCEEDED(hr)) {
            UINT32 ours = 1;
            s->warpTex->SetPrivateData(kGuidOurs, sizeof(ours), &ours);
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.Format = ts->plan.uavFmt;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            ud.Texture2DArray.ArraySize = pd.ArraySize;
            hr = dev->CreateUnorderedAccessView(s->warpTex.Get(), &ud, s->warpUAV.Put());
        }
        if (FAILED(hr)) {
            s->warpTex.Reset();
            s->warpUAV.Reset();
            s->warpFailed = true;
            LOGE("temporal: stream #%d: no memory for depthWarp's %ux%u picture (0x%08lx); it is off for this stream", s->id,
                 pd.Width, pd.Height, (unsigned long)hr);
            return false;
        }
        s->warpDesc = pd;
        s->bytes += (size_t)pd.Width * pd.Height * pd.ArraySize * 4;
        LOGI("temporal: stream #%d: depthWarp's picture %ux%u x%u made", s->id, pd.Width, pd.Height, pd.ArraySize);
    }
    if (!ts->proxyRaw) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = ts->plan.uavFmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Texture2DArray.MipLevels = 1;
        sd.Texture2DArray.ArraySize = pd.ArraySize;
        if (FAILED(dev->CreateShaderResourceView(ts->proxy.Get(), &sd, ts->proxyRaw.Put()))) return false;
    }
    return true;
}

// TParams' warp fields for a run of link's slice from the compositor's poses read at its draw (cp), and the CPU's estimate of
// the correction at the nearest depth WPLAN last found (the nearest there can be when it hasn't looked for a second).
// moved: the eye's movement since the frame was rendered (m; -1 not known). slots: the run's pixel-shader slots (bits; 0 not
// known). Returns 0 if a refresh drawn now should be warped, else why not: 1 not one eye's slice of the stream's, 2 no poses
// read at the draw, 3 the draw shows another frame than the stream's newest, 4 the depth SteamVR's warp puts points at not
// known, 5 the eye moved more than 5 cm since the frame (not believed), 6 less than warpMin, 7 far more than warpMax, 8 the
// run's texture isn't the one shown (SteamVR binds an eye's last three frames at t0..t2, and its draws in the headset
// sample the warped picture for all of them: only the run of the texture shown makes it).
int WarpInputs(Stream *s, const StreamLink *link, const CompPose *cp, LONGLONG now, TParams &p, float &corr, float *moved,
               uint32_t slots = 0)
{
    corr = 0.0f;
    if (moved) *moved = -1.0f;
    p.warpInfo[0] = g_cfg.warpMin;
    p.warpInfo[1] = g_cfg.warpMax;
    p.warpInfo[2] = g_cfg.warpClamp ? 1.0f : 0.0f;   // (WPLAN: over warpMax, the nearest points held at warpMax)
    p.warpInfo[3] = g_cfg.depthScale;
    p.warpFlags[0] = 0;
    if (link->count != 1 || s->side < 0 || s->side > 1) return 1;
    if (!cp || !cp->valid || cp->eye != s->side) return 2;
    if (slots && cp->entry >= 0 && cp->entry < 3 && !(slots & (1u << cp->entry))) return 8;
    const Stream::CompFrame &h = s->comp[cp->eye][0];
    if (!h.valid || h.id != cp->frameId) return 3;
    if (!cp->planeKnown) return 4;
    const float *pj = g_cfg.eyeProj + cp->eye * 4;
    if (!(pj[1] > pj[0]) || pj[2] == pj[3]) return 1;
    const float *c = cp->render;
    const double d[3] = { (double)cp->current[3] - c[3], (double)cp->current[7] - c[7], (double)cp->current[11] - c[11] };
    double dl[3];
    for (int k = 0; k < 3; ++k) dl[k] = c[k] * d[0] + c[4 + k] * d[1] + c[8 + k] * d[2];   // R^T d: the frame's eye space
    const double len = sqrt(dl[0] * dl[0] + dl[1] * dl[1] + dl[2] * dl[2]);
    if (moved) *moved = (float)len;
    if (len > 0.05) return 5;
    for (int k = 0; k < 3; ++k) p.warpDelta[k] = (float)dl[k];
    p.warpDelta[3] = cp->planeW;
    p.warpFlags[0] = 1u;
    const bool nearKnown = s->nearQpc != 0 && now - s->nearQpc < g_qpf.QuadPart;
    const double w = (double)(nearKnown ? s->nearAlpha : 1.0f) / g_cfg.depthScale, wb = std::max(w - cp->planeW, (double)cp->planeW);
    const double tm = std::max(std::max(fabs(pj[0]), fabs(pj[1])), std::max(fabs(pj[2]), fabs(pj[3])));
    const double ppt = std::max((double)s->outW / (pj[1] - pj[0]), (double)s->outH / fabs(pj[3] - pj[2]));
    corr = (float)(wb * (hypot(dl[0], dl[1]) + tm * fabs(dl[2])) / std::max(1.0 - fabs(dl[2]) * w, 0.1) * ppt);
    if (corr < g_cfg.warpMin) return 6;
    // (only once WPLAN has found the nearest depth: until then the estimate takes depthScale metres for it, and a refresh
    // planned is how WPLAN gets to look; with warpClamp WPLAN warps such a refresh too)
    if (nearKnown && corr > 2.0f * g_cfg.warpMax && !g_cfg.warpClamp) return 7;
    return 0;
}

} // namespace

void StreamNoteCompPose(StreamLink *link, CompPose &cp, LONGLONG now)
{
    Stream *s = link ? link->stream : nullptr;
    if (!s || !cp.valid || cp.eye < 0 || cp.eye > 1) return;
    if (link->count == 1 && s->side >= 0 && s->side != cp.eye) {   // (the draw's other texture: not this stream's eye)
        cp.valid = false;
        return;
    }
    s->compQpc = now;
    Stream::CompFrame *h = s->comp[cp.eye];
    if (h[0].valid && cp.frameId == h[0].id) {   // the same frame again (shown again, or another draw of this refresh)
        cp.prevValid = h[1].valid;
        cp.prevId = h[1].id;
        memcpy(cp.prev, h[1].pose, sizeof(cp.prev));
        return;
    }
    if (h[0].valid && (int32_t)(cp.frameId - h[0].id) < 0) return;   // an older frame shown again: no frame before it known
    cp.prevValid = h[0].valid;
    cp.prevId = h[0].id;
    memcpy(cp.prev, h[0].pose, sizeof(cp.prev));
    h[1] = h[0];
    h[0].id = cp.frameId;
    memcpy(h[0].pose, cp.render, sizeof(h[0].pose));
    h[0].valid = true;
    CompositorNoteNewFrame();
}

void StreamNoteGpuTable(StreamLink *link, CompPose &cp, LONGLONG now)
{
    Stream *s = link ? link->stream : nullptr;
    if (!s || !cp.gpuTable || cp.eye < 0 || cp.eye > 1) return;
    if (link->count == 1 && s->side >= 0 && s->side != cp.eye) {   // (the draw's other texture: not this stream's eye)
        cp.gpuTable = false;
        return;
    }
    s->compQpc = now;   // (a run at a draw that doesn't tell the eye waits for this eye's own: StreamCompWaits)
}

bool StreamWarpPlan(DevState *ds, StreamLink *link, TexState *ts, LONGLONG now, const CompPose *cp)
{
    Stream *s = link ? link->stream : nullptr;
    if (!s || !g_cfg.depthWarp) return false;
    const LONGLONG window = (LONGLONG)(g_cfg.dedupeMs * (double)g_qpf.QuadPart / 1000.0);
    const bool planned = s->planQpc != 0 && now - s->planQpc < window;
    // (this refresh's other draws; a draw not read: as planned)
    if (planned || !cp || (!cp->valid && !cp->gpuTable)) return planned && s->planWarp;
    s->planQpc = now;
    s->planWarp = false;
    if (link->count != 1 || s->side < 0 || s->side > 1 || !EnsureWarp(ds, s, ts)) return false;   // (one eye's stream only)
    Stream::WarpCpu &c = s->wc;
    if (!cp->valid) {   // the table of frames read on the GPU: POSE decides at the run of the texture shown (warp or copy)
        const float *pj = g_cfg.eyeProj + (cp->eye == 1 ? 4 : 0);
        int why = 0;
        if (link->count != 1 || s->side < 0 || s->side > 1 || cp->eye != s->side || !(pj[1] > pj[0]) || pj[2] == pj[3]) why = 1;
        else if (!cp->planeKnown) why = 4;
        else if (!PoseTableOk(ds)) why = 9;   // (not read right lately on this device: no warped picture shown on it)
        c.plans++;
        c.why[why]++;
        s->planWarp = why == 0;
        if (s->planWarp) {
            c.warped++;
            c.gpu++;
        }
        return s->planWarp;
    }
    TParams p = {};
    float corr = 0.0f, moved = -1.0f;
    int why = WarpInputs(s, link, cp, now, p, corr, &moved);
    // Where SteamVR latches cb3 late (CompositorLatch), the eye's movement read at the draw's recording is not the one the
    // draw is executed with (it is the refresh before's, or an early estimate): it doesn't decide here. The refresh is
    // planned warped, and WPLAN decides with the movement the run takes when the command list is executed (a copy if it
    // is under warpMin after all).
    if ((why == 5 || why == 6 || why == 7) && cp->recorded && CompositorLatchSeen()) why = 0;
    c.plans++;
    c.why[why]++;
    s->planCorr = corr;
    s->planWarp = why == 0;
    if (s->planWarp) {
        c.warped++;
        c.corrMax = std::max(c.corrMax, corr);
    }
    return s->planWarp;
}

bool StreamWarpReady(const StreamLink *link, LONGLONG now)
{
    const Stream *s = link->stream;
    const LONGLONG window = (LONGLONG)(g_cfg.dedupeMs * (double)g_qpf.QuadPart / 1000.0);
    return s && s->warpRunQpc != 0 && now - s->warpRunQpc < window;
}

ID3D11ShaderResourceView *StreamWarpView(DevState *ds, StreamLink *link, ViewEntry *ve)
{
    Stream *s = link ? link->stream : nullptr;
    if (!s || !s->planWarp || !s->warpTex || !ve->proxySRV) return nullptr;
    if (ve->warpFor != s->warpTex.Get() || !ve->warpSRV) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d;
        ve->proxySRV->GetDesc(&d);
        Ref<ID3D11ShaderResourceView> v;
        if (FAILED(ds->dev->CreateShaderResourceView(s->warpTex.Get(), &d, v.Put()))) return nullptr;
        DeferRelease(ve->warpSRV.Detach());
        ve->warpSRV = v;
        ve->warpFor = s->warpTex.Get();
    }
    return ve->warpSRV.Get();
}

bool StreamCompWaits(StreamLink *link, LONGLONG now)
{
    const Stream *s = link ? link->stream : nullptr;
    return s && link->written && s->side >= 0 && s->compQpc != 0 && now - s->compQpc < g_qpf.QuadPart / 4;
}

void PrepareStream(DevState *ds, StreamLink *link, ViewEntry *ve, LONGLONG now, StreamRun &r, const CompPose *cp, bool warp,
                   uint32_t slots)
{
    Stream *s = link->stream;
    TexState *ts = ve->tex.Get();
    const int x = s->xform;
    const UINT n = link->count;
    const bool reset = s->needReset || s->resetGen != g_resetGen;

    TParams &p = r.p;
    p = {};
    p.size01[0] = s->lw[0]; p.size01[1] = s->lh[0]; p.size01[2] = s->lw[1]; p.size01[3] = s->lh[1];
    p.size23[0] = s->lw[2]; p.size23[1] = s->lh[2]; p.size23[2] = s->lw[3]; p.size23[3] = s->lh[3];
    p.size4out[0] = s->lw[4]; p.size4out[1] = s->lh[4]; p.size4out[2] = s->outW; p.size4out[3] = s->outH;
    p.scaleInfo[0] = (float)s->outW / (float)s->w;
    p.scaleInfo[1] = (float)s->outH / (float)s->h;
    p.scaleInfo[2] = (float)s->w / (float)s->outW;
    p.scaleInfo[3] = (float)s->h / (float)s->outH;
    const float sharp = g_cfg.sharpness;
    FsrRcasCon(p.rcasCon, 2.0f - 2.0f * sharp);
    p.tune0[0] = g_cfg.maxWeight;
    p.tune0[1] = g_cfg.clipGamma;
    p.tune0[2] = g_cfg.residualTol;
    p.tune0[3] = g_cfg.sampleSigma;
    p.tune1[0] = g_cfg.minNewWeight;
    p.tune1[1] = g_cfg.lkEps;
    p.tune1[2] = g_cfg.searchLambda;
    p.tune1[3] = g_cfg.clipReject;
    p.misc[0] = link->first;
    const bool repaint = !link->written || link->outGen != g_outGen;   // never written, or settings changed
    p.misc[1] = (g_cfg.tint ? TF_TINT : 0u) | (repaint ? TF_FORCE : 0u) | (reset ? TF_RESET : 0u) |
                (g_cfg.bilinearEdges ? TF_BILINEAR : 0u);
    p.misc[2] = n;
    p.debugFlow[0] = g_debugFlow[0];
    p.debugFlow[1] = g_debugFlow[1];
    p.debugFlow[2] = g_debugFlow[2];
    p.tune2[0] = g_cfg.localTrust;
    p.tune2[1] = g_cfg.localGate;
    p.tune2[2] = g_cfg.localRatio;
    p.tune2[3] = g_cfg.sharpHistory ? 1.0f : 0.0f;
    p.tune3[0] = (float)g_cfg.localCheck;
    p.tune3[1] = g_cfg.localAgree;
    p.tune3[2] = g_cfg.localAperture;
    p.misc[3] = s->band;
    s->side = StreamSide(s, link, ts);
    PlaceRegion(s, s->side, p);
    FillRegionParams(s, g_cfg.localTrust > 0.0f, p);
    // The sharpening area (Sharpness area), centred on the region: past it, OUTER sharpens its upscale
    // too and OUT's band blends into that (the GPU places it, as it knows where the region is)
    p.sharp[0] = std::max(s->rw, AreaSide(s->outW, SharpArea(g_cfg)));
    p.sharp[1] = std::max(s->rh, AreaSide(s->outH, SharpArea(g_cfg)));
    const bool sharpOut = sharp > 0.0f && s->foveated && (p.sharp[0] > s->rw || p.sharp[1] > s->rh);
    if (sharpOut) p.misc[1] |= TF_SHARPOUT;
    const LinkGeo &geo = link->geo;
    const UINT tw = ts->src.Width, th = ts->src.Height;
    p.srcRect[0] = geo.sx; p.srcRect[1] = geo.sy; p.srcRect[2] = tw; p.srcRect[3] = th;
    p.dstRect[0] = geo.ox; p.dstRect[1] = geo.oy; p.dstRect[2] = ts->plan.outW; p.dstRect[3] = ts->plan.outH;
    // OUTER also refreshes this band outside the rectangle: the picture may reach a little further
    p.strides[2] = geo.full ? 0u : (UINT)ceil(48.0 * std::max(ts->plan.scaleX, ts->plan.scaleY));
    // For a few seconds after the app's notice of a resolution change, the rest of the proxy is
    // painted with every new frame as well: a picture that grew shows its new part at once (from
    // this frame alone), before the larger rectangle is confirmed.
    if (!geo.full && now < g_probeFastUntil) p.misc[1] |= TF_MARGIN;
    ContentProbe *probe = EnsureProbe(ds, ts);
    const uint32_t sliceMask = ((1u << n) - 1u) << link->first;
    if (probe) p.misc[1] |= (probe->primed & sliceMask) == sliceMask ? TF_PROBE : TF_PRIME;

    r.link = link;
    r.ve = ve;
    r.probe = probe;
    r.sliceMask = sliceMask;
    r.tw = tw;
    r.th = th;
    r.n = n;
    r.shape = (uint32_t)x | (sharp > 0.0f ? SHAPE_RCAS : 0u) | (sharpOut ? SHAPE_SHARPOUT : 0u) |
              ((s->foveated || !geo.full) ? SHAPE_OUTER : 0u) | (!geo.full ? SHAPE_MARGIN : 0u) |
              (g_cfg.localTrust > 0.0f ? SHAPE_LOCAL : 0u) | (g_cfg.sharpHistory ? SHAPE_SHARPHIST : 0u) |
              (g_cfg.fsrFlow ? SHAPE_FSRFLOW : 0u) | (g_cfg.depthAlpha && s->dhist[0].tex ? SHAPE_DEPTH : 0u);
    if (g_cfg.headModel > 0 || (r.shape & SHAPE_DEPTH)) {
        r.shape |= SHAPE_HMODEL;
        // headModel=pose: each slice's turn since the last game frame, from SteamVR's head poses (the app sends
        // them), and its projection; without them, the fit alone
        bool known = g_cfg.headModel == 2 && n <= 2;
        // [temporal] frames: with the depth and the poses, the last frames are kept and gathered; the poses then
        // give the head's movement too (the depth's scale turns it into motion), and each frame's eye pose. The ring is
        // made at an eye's stream's first run (EnsureRing).
        if ((r.shape & SHAPE_DEPTH) && g_cfg.headModel == 2 && g_cfg.depthScale > 0.0f)
            EnsureRing(ds, s, n == 2 || s->side == 0 || s->side == 1);
        const bool frames = known && (r.shape & SHAPE_DEPTH) && s->frames >= 2 && g_cfg.depthScale > 0.0f;
        // [temporal] poseSource: the compositor's own record of this draw's frame and of the one before it in this eye
        // (CompositorPoseAtDraw: exact, whenever its game frame came), else the app's records (auto), else none (compositor)
        const bool compOk = cp && cp->valid && cp->prevValid && n == 1 && cp->eye == s->side && g_cfg.poseSource != 2;
        // ... or that record read on the GPU before the passes (POSE), where SteamVR's table of frames can't be read here (as in
        // the headset): then the app's poses (auto) or none here, which POSE replaces with the compositor's where the table gives them
        const bool gpu = known && !compOk && cp && cp->gpuTable && n == 1 && cp->eye == s->side && g_cfg.poseSource != 2 &&
                         EnsurePoseGpu(ds, s);
        const int src = !known ? 0 : (compOk ? 2 : (g_cfg.poseSource == 1 ? 0 : 1));
        // (The CPU's table: a run's poses are those of the frames shown. SteamVR binds an eye's last three textures; new
        // pixels in one that isn't the one shown are a frame it shows from a later refresh on, and wait until then:
        // DECIDE's TF_HOLD. Where the table is read on the GPU, POSE says which runs hold.)
        if (known && cp && cp->valid && n == 1 && cp->eye == s->side && g_cfg.poseSource != 2 && slots != 0 && cp->entry >= 0 &&
            cp->entry < 3 && !(slots & (1u << cp->entry)) && s->comp[cp->eye][0].valid)
            p.misc[1] |= TF_HOLD;
        bool switched = false;
        if (gpu) {
            s->poseSrc = -1;   // (POSE keeps track of where its runs' poses came from, and of a change)
        } else {
            switched = s->poseSrc >= 0 && src != s->poseSrc && src != 0 && s->poseSrc != 0;
            if (switched) {   // (one run without poses between two sources: frames drops what it kept, nothing mixes)
                known = false;
                if (!InterlockedExchange(&g_srcSaid, 1))
                    LOGI("temporal: stream #%d's poses now come from %s (the first change of source; the stats line counts them)", s->id,
                         src == 2 ? "the compositor" : "the app");
            }
            s->poseGpuReset = true;   // (the GPU's record of the frames starts anew when it is used again)
        }
        if (src == 0) known = false;
        if (!gpu) {
            if (known || switched) s->poseSrc = src;
            CompositorNoteRun(known ? src : 0, switched, n == 2 || s->side == 0 || s->side == 1);
        }
        for (UINT z = 0; z < n && known; ++z) {
            const int eye = n == 2 ? (int)(link->first + z) : s->side;
            const float *pj = (eye == 0 || eye == 1) ? g_cfg.eyeProj + eye * 4 : nullptr;
            float *pr = z ? p.poseR1 : p.poseR0;
            if (frames) {
                float rel[12], pose[12];
                if (src == 2) {
                    PoseRel(cp->prev, cp->render, rel);
                    memcpy(pose, cp->render, sizeof(pose));
                    known = pj && pj[1] > pj[0] && pj[2] != pj[3];
                } else {
                    known = pj && pj[1] > pj[0] && pj[2] != pj[3] && ControlPoseFrame(eye, rel, pose);
                }
                if (!known) break;
                for (int i = 0; i < 3; ++i) {
                    pr[i * 4] = rel[i * 4]; pr[i * 4 + 1] = rel[i * 4 + 1]; pr[i * 4 + 2] = rel[i * 4 + 2];
                    pr[i * 4 + 3] = rel[i * 4 + 3] / g_cfg.depthScale;
                }
                memcpy(z ? p.eyePose1 : p.eyePose0, pose, sizeof(pose));
            } else {
                float rot[9];
                if (src == 2) {
                    float rel[12];
                    PoseRel(cp->prev, cp->render, rel);
                    for (int i = 0; i < 3; ++i) { rot[i * 3] = rel[i * 4]; rot[i * 3 + 1] = rel[i * 4 + 1]; rot[i * 3 + 2] = rel[i * 4 + 2]; }
                    known = pj && pj[1] > pj[0] && pj[2] != pj[3];
                } else {
                    known = pj && pj[1] > pj[0] && pj[2] != pj[3] && ControlPoseTurn(eye, rot);
                }
                if (!known) break;
                for (int i = 0; i < 3; ++i) { pr[i * 4] = rot[i * 3]; pr[i * 4 + 1] = rot[i * 3 + 1]; pr[i * 4 + 2] = rot[i * 3 + 2]; }
            }
            memcpy(z ? p.proj1 : p.proj0, pj, 4 * sizeof(float));
            if (src == 2 && g_cfg.depthWarp && g_cfg.depthScale > 0.0f) {   // ([temporal] depthWarp's WMASK: the movement too)
                float rel[12];
                PoseRel(cp->prev, cp->render, rel);
                for (int i = 0; i < 3; ++i) p.warpStep[z * 4 + i] = rel[i * 4 + 3] / g_cfg.depthScale;
                p.warpStep[z * 4 + 3] = 1.0f;
            }
        }
        p.poseInfo[0] = known ? 1.0f : 0.0f;
        if ((r.shape & SHAPE_DEPTH) && s->frames >= 2 && g_cfg.headModel == 2 && g_cfg.depthScale > 0.0f) {
            // (the passes run whether or not the poses came this time: without them the frames kept are dropped)
            r.shape |= SHAPE_FRAMES;
            p.poseInfo[1] = g_cfg.depthScale;
            p.poseInfo[2] = (float)s->frames;
            p.poseInfo[3] = g_cfg.framesFit;
            if (!known)   // (no movement in the turn's rows then)
                for (int i = 0; i < 3; ++i) p.poseR0[i * 4 + 3] = p.poseR1[i * 4 + 3] = 0.0f;
        }
        if (gpu) {   // POSE's inputs: what was read at the draw besides the table
            memcpy(p.proj0, g_cfg.eyeProj + s->side * 4, sizeof(p.proj0));
            memcpy(p.compCur, cp->current, sizeof(p.compCur));
            p.compInfo[0] = CI_ON | ((r.shape & SHAPE_FRAMES) ? CI_FRAMES : 0u) | (g_cfg.depthWarp && g_cfg.depthScale > 0.0f ? CI_WARP : 0u) |
                            (s->poseGpuReset ? CI_RESET : 0u) | (src == 1 ? CI_APPSRC : 0u) | (cp->planeKnown ? CI_PLANE : 0u);
            p.compInfo[1] = cp->target;
            p.compInfo[2] = cp->fallback;
            p.compInfo[3] = slots & 7u;
            p.compPlane[0] = cp->planeW;
            p.compPlane[1] = g_cfg.depthScale;
            p.compPlane[2] = (float)cp->eye;
            s->poseGpuReset = false;
            r.gpuPose = true;
            // [temporal] shownOnly: FP dispatched indirectly, so that POSE can keep the run of a texture SteamVR doesn't show
            // at this refresh from doing anything (it says which those are, and counts them, either way)
            if (g_cfg.shownOnly && EnsureFpArgs(ds, s)) {
                r.shape |= SHAPE_FPI;
                p.compInfo[0] |= CI_SHOWNONLY;
                r.fpArgs[0] = (tw + 63) / 64;
                r.fpArgs[1] = (th + 63) / 64;
                r.fpArgs[2] = n;
            }
        }
    }
    // [temporal] depthWarp: the nearest depth of each new frame (WMAX), and the movement for WPLAN; WPLAN and WARP run only if
    // the refresh this run is for was planned warped (its draws in the headset sample the warped picture)
    memset(r.warpArgs, 0, sizeof(r.warpArgs));
    // (Only a stream that is one eye's is ever warped: WarpInputs. Any other texture the compositor draws, the faces of
    // SteamVR's own backdrop for one, gets no warped picture, no WMAX and no WMASK.)
    if ((r.shape & SHAPE_DEPTH) && (r.shape & SHAPE_HMODEL) && n == 1 && s->side >= 0 && s->side <= 1 && EnsureWarp(ds, s, ts)) {
        r.shape |= SHAPE_WARP;
        float corr = 0.0f;
        bool issue = false;
        if (r.gpuPose) {   // (POSE gives the movement to the run of the texture shown, and keeps the others from warping)
            p.warpInfo[0] = g_cfg.warpMin;
            p.warpInfo[1] = g_cfg.warpMax;
            p.warpInfo[2] = g_cfg.warpClamp ? 1.0f : 0.0f;
            p.warpInfo[3] = g_cfg.depthScale;
            p.warpFlags[0] = 0;
            issue = warp;
            if (issue) p.compInfo[0] |= CI_WARPRUN;
        } else {
            float moved = -1.0f;
            const int why = WarpInputs(s, link, cp, now, p, corr, &moved, slots);
            // A refresh planned warped has its draws in the headset sample the warped picture, so the run of the texture
            // shown always writes it: warped, or copied when it can't be warped after all (no movement given: WPLAN's
            // reason 4). Only a run of another texture (8) writes nothing. Where the texture shown isn't known at this run
            // (no poses: 2), the run of the stream's newest frame copies (WarpFlags.y 2, as POSE says it).
            if (warp && why == 2) p.warpFlags[1] = 2u;
            issue = warp && why != 8;
            // the eye's movement since the frame was rendered, for the log: as this run has it (cb3 as it is when the
            // command list is executed), once per refresh; first showings apart (there it is SteamVR's re-prediction)
            if (moved >= 0.0f && why != 8 && (s->movedQpc == 0 || now - s->movedQpc >= (LONGLONG)(g_cfg.dedupeMs * (double)g_qpf.QuadPart / 1000.0))) {
                Stream::WarpCpu &c = s->wc;
                const bool firstShow = cp->frameId != s->planFrame;
                (firstShow ? c.movedFirst : c.movedAgain) += moved;
                (firstShow ? c.nFirst : c.nAgain)++;
                c.movedMax = std::max(c.movedMax, (double)moved);
                s->planFrame = cp->frameId;
                s->movedQpc = now;
            }
        }
        if (issue) {
            r.warpArgs[0] = 1; r.warpArgs[1] = 1; r.warpArgs[2] = n;
            r.warpArgs[3] = (s->warpDesc.Width + 15) / 16; r.warpArgs[4] = (s->warpDesc.Height + 15) / 16; r.warpArgs[5] = n;
        }
    }
    const int fx = EnsureFxaa(ds, ts, g_cfg.fxaa);
    if (fx == kFxaaBefore) r.shape |= SHAPE_FXPRE;
    if (fx == kFxaaAfter) r.shape |= SHAPE_FXPOST;
}

namespace {

// The passes of one run, on ctx (the compositor's context, or the deferred context a command list is
// recorded on). pq: per-pass timestamps (never in a command list).
void IssueStream(ID3D11DeviceContext *ctx, DevState *ds, const StreamRun &r, PassQueries *pq)
{
    const StreamLink *link = r.link;
    Stream *s = link->stream;
    TexState *ts = r.ve->tex.Get();
    ContentProbe *probe = r.probe;
    const int x = (int)(r.shape & SHAPE_XFORM);
    int mark = 0;
    auto Mark = [&]() {
        if (pq && mark <= kTPasses) ctx->End(pq->t[mark++].Get());
    };
    Mark();

    ID3D11Buffer *args = s->args.buf.Get();
    auto Indirect = [&](int shader, int entry) {
        SetCS(ctx, ds->cs[shader].Get());
        ctx->DispatchIndirect(args, entry * 12);
    };
    // what the passes after FP read: the source, or with FXAA before the upscale its result
    ID3D11ShaderResourceView *srcRead = r.ve->srcRead.Get();
    ID3D11ShaderResourceView *src = (r.shape & SHAPE_FXPRE) ? ts->fxSRV.Get() : srcRead;
    // where OUT, OUTER and MARGIN write: the proxy, or with FXAA after the upscale what FXAA reads
    ID3D11UnorderedAccessView *out = (r.shape & SHAPE_FXPOST) ? ts->fxUAV.Get() : ts->proxyUAV.Get();

    // 1. sparse fingerprint of the whole texture, whose last group decides (always: the only work
    //    for a frame already processed) and zeroes the sums for the next run, then luma straight to
    //    L1 (new frames only)
    SetCS(ctx, ds->cs[SH_T_FPD_X0 + x].Get());
    BindCS(ctx, { srcRead }, { s->fp.uav.Get(), probe ? probe->memUAV.Get() : nullptr, probe ? probe->boxUAV.Get() : nullptr,
                               s->state.uav.Get(), s->args.uav.Get(), s->ctrl.uav.Get(), link->linkUAV });
    if (r.shape & SHAPE_FPI)   // ([temporal] shownOnly: the same size, unless POSE zeroed it for a texture not shown)
        ctx->DispatchIndirect(s->fpArgs.buf.Get(), 0);
    else
        ctx->Dispatch((r.tw + 63) / 64, (r.th + 63) / 64, r.n);   // one sample per 8x8 block (the shader counts these groups)
    if (r.shape & SHAPE_FXPRE) {   // FXAA before the upscale, whenever the proxy is written
        BindCS(ctx, { srcRead }, { ts->fxUAV.Get() });   // (the args buffer must not stay bound as a UAV)
        Indirect(SH_T_FXPRE_X0 + x, A_FXPRE);
    }
    BindCS(ctx, { src }, { s->cur[1].uav.Get() });   // (the args buffer must not stay bound as a UAV)
    Indirect(SH_T_LUMA_X0 + x, A_LUMA);
    const bool warp = (r.shape & SHAPE_WARP) != 0;
    if (warp) {   // [temporal] depthWarp: the nearest depth per 16 x 16 input px of a new frame (the source's own alpha)
        BindCS(ctx, { srcRead }, { s->wmax.uav.Get() });
        Indirect(SH_T_WMAX, A_LUMA);
    }
    Mark();

    // 3. pyramid (+ gradient packs); LUMA already wrote L1
    BindCS(ctx, { s->cur[1].srv.Get() }, { s->cur[2].uav.Get(), s->pack[1].uav.Get() });
    Indirect(SH_T_DOWN_L2, A_DOWN2);
    BindCS(ctx, { s->cur[2].srv.Get() }, { s->cur[3].uav.Get(), s->pack[2].uav.Get() });
    Indirect(SH_T_DOWN_L3, A_DOWN3);
    BindCS(ctx, { s->cur[3].srv.Get() }, { s->cur[4].uav.Get(), s->pack[3].uav.Get() });
    Indirect(SH_T_DOWN_L4, A_DOWN4);
    const bool fsrFlow = (r.shape & SHAPE_FSRFLOW) != 0;
    if (fsrFlow)
        for (int l = 5; l <= 7; ++l) {
            BindCS(ctx, { s->cur[l - 1].srv.Get() }, { s->cur[l].uav.Get() });
            Indirect(SH_T_DOWN_L5 + l - 5, A_DOWN5 + l - 5);
        }
    Mark();

    // 4. motion: coarse search, pyramidal Lucas-Kanade, robust global model, per-cell refinement
    if (fsrFlow) {   // FSR 3's: from the top level down, search, filter, and (above L1) upscale to the next level
        for (int l = 7; l >= 1; --l) {
            BindCS(ctx, { s->cur[l].srv.Get(), s->prev[l].srv.Get(), l < 7 ? s->ofT1[l - 1].srv.Get() : nullptr },
                   { s->ofT2[l - 1].uav.Get() });
            Indirect(SH_T_OFSEARCH_L1 + l - 1, A_OFS1 + l - 1);
            BindCS(ctx, { s->ofT2[l - 1].srv.Get() }, { l == 1 ? s->flow4.uav.Get() : s->ofT1[l - 1].uav.Get() });
            Indirect(SH_T_OFFILTER_L1 + l - 1, A_OFF1 + l - 1);
            if (l > 1) {
                BindCS(ctx, { s->ofT1[l - 1].srv.Get(), s->cur[l].srv.Get(), s->prev[l].srv.Get() }, { s->ofT1[l - 2].uav.Get() });
                Indirect(SH_T_OFSCALE_L2 + l - 2, A_OFU2 + l - 2);
            }
        }
    } else {
        BindCS(ctx, { s->cur[4].srv.Get(), s->prev[4].srv.Get(), s->flowPrev.srv.Get(), s->ctrl.srv.Get() }, { s->flow4.uav.Get() });
        Indirect((r.shape & SHAPE_HMODEL) ? SH_T_SEARCH_H : SH_T_SEARCH, A_SEARCH);   // (with the head poses' turn as a predictor)
    }
    Mark();
    BindCS(ctx, { s->pack[1].srv.Get(), s->pack[2].srv.Get(), s->pack[3].srv.Get(), s->prev[1].srv.Get(),
                  s->prev[2].srv.Get(), s->prev[3].srv.Get(), s->flow4.srv.Get(), s->ctrl.srv.Get() },
           { s->flowLoc.uav.Get() });
    Indirect((r.shape & SHAPE_LOCAL) ? SH_T_LK_T : SH_T_LK, A_LK);   // (the local search: LK at every cell, in tiles)
    Mark();
    // OUTER (outside the region, and around the content rectangle: this frame alone) needs nothing
    // the motion passes make, and the pyramid copy nothing the accumulation does; each shares nothing
    // with the pass before it either. So they go where the GPU can run them beside that pass: OUTER
    // beside the global fit (one group per eye), the copy beside the accumulation. A run timed pass by
    // pass keeps every pass after the one it depends on instead, so that each timestamp follows the
    // work it times (a timestamp need not wait for work that nothing after it depends on).
    const bool overlap = pq == nullptr;
    auto Outer = [&]() {
        if (!(r.shape & SHAPE_OUTER)) return;
        BindCS(ctx, { nullptr, src, s->ctrl.srv.Get() }, { out });
        Indirect(((r.shape & SHAPE_SHARPOUT) ? SH_T_OUTERSH_X0 : SH_T_OUTER_X0) + x, A_OUTER);
    };
    auto CopyPyramid = [&]() {   // this frame's pyramid becomes next frame's reference
        if (fsrFlow) {
            BindCS(ctx, { s->cur[1].srv.Get(), s->cur[2].srv.Get(), s->cur[3].srv.Get(), s->cur[4].srv.Get(), s->flow2.srv.Get(),
                          s->cur[5].srv.Get(), s->cur[6].srv.Get(), s->cur[7].srv.Get() },
                   { s->prev[1].uav.Get(), s->prev[2].uav.Get(), s->prev[3].uav.Get(), s->prev[4].uav.Get(), s->flowPrev.uav.Get(),
                     s->prev[5].uav.Get(), s->prev[6].uav.Get(), s->prev[7].uav.Get() });
            Indirect(SH_T_COPY_OF, A_COPY);
            return;
        }
        BindCS(ctx, { s->cur[1].srv.Get(), s->cur[2].srv.Get(), s->cur[3].srv.Get(), s->cur[4].srv.Get(), s->flow2.srv.Get() },
               { s->prev[1].uav.Get(), s->prev[2].uav.Get(), s->prev[3].uav.Get(), s->prev[4].uav.Get(), s->flowPrev.uav.Get() });
        Indirect(SH_T_COPY, A_COPY);
    };
    const bool depth = (r.shape & SHAPE_DEPTH) != 0, hmodel = (r.shape & SHAPE_HMODEL) != 0;
    ID3D11ShaderResourceView *const extra = g_debugExtra;   // test hook: one more view at t7 for REFINE and ACCUM
    const bool frames = (r.shape & SHAPE_FRAMES) != 0;
    if (frames) {
        // is the oldest kept frame still where the poses say? Then the fit, which also says whether the poses explain this
        // frame's motion, and takes the frame into the ring's list
        BindCS(ctx, { src, s->ring.srv.Get() }, { s->cams.uav.Get() });
        Indirect(SH_T_RINGCHK_X0 + x, A_GLOBAL);
        // ... and the same asked cell by cell, for REFINE (before this frame takes the oldest one's slot)
        BindCS(ctx, { s->pack[1].srv.Get(), src, s->ring.srv.Get(), s->cams.srv.Get() }, { s->slide.uav.Get() });
        Indirect(SH_T_RINGCELL, A_REFINE);
        BindCS(ctx, { s->flowLoc.srv.Get(), s->ctrl.srv.Get(), src }, { s->model.uav.Get(), s->cams.uav.Get(), s->dstats.uav.Get() });
        Indirect(SH_T_GLOBAL_DF, A_GLOBAL);
        BindCS(ctx, { src, s->cams.srv.Get() }, { s->ring.uav.Get() });   // the frame itself into its slot (LUMA's groups)
        Indirect(SH_T_RING_X0 + x, A_LUMA);
    } else {
        if (depth)   // (with the depth's counts for the log at u2)
            BindCS(ctx, { s->flowLoc.srv.Get(), s->ctrl.srv.Get(), src }, { s->model.uav.Get(), nullptr, s->dstats.uav.Get() });
        else
            BindCS(ctx, { s->flowLoc.srv.Get(), s->ctrl.srv.Get(), nullptr }, { s->model.uav.Get() });
        Indirect(depth ? SH_T_GLOBAL_D : (hmodel ? SH_T_GLOBAL_H : SH_T_GLOBAL), A_GLOBAL);
    }
    if (overlap) Outer();
    Mark();
    if (frames)   // (RINGCELL's answer at t7)
        BindCS(ctx, { s->flowLoc.srv.Get(), s->model.srv.Get(), s->flowPrev.srv.Get(), s->pack[1].srv.Get(), s->prev[1].srv.Get(),
                      s->ctrl.srv.Get(), src, s->slide.srv.Get() },
               { s->flow2.uav.Get() });
    else if (extra)
        BindCS(ctx, { s->flowLoc.srv.Get(), s->model.srv.Get(), s->flowPrev.srv.Get(), s->pack[1].srv.Get(), s->prev[1].srv.Get(),
                      s->ctrl.srv.Get(), depth ? src : nullptr, extra },
               { s->flow2.uav.Get() });
    else
        BindCS(ctx, { s->flowLoc.srv.Get(), s->model.srv.Get(), s->flowPrev.srv.Get(), s->pack[1].srv.Get(), s->prev[1].srv.Get(),
                      s->ctrl.srv.Get(), depth ? src : nullptr },
               { s->flow2.uav.Get() });
    if (frames) Indirect((r.shape & SHAPE_LOCAL) ? SH_T_REFINE_DF : SH_T_REFINE_G_DF, A_REFINE);
    else if (depth) Indirect((r.shape & SHAPE_LOCAL) ? SH_T_REFINE_D : SH_T_REFINE_G_D, A_REFINE);
    else if (hmodel) Indirect((r.shape & SHAPE_LOCAL) ? SH_T_REFINE_H : SH_T_REFINE_G_H, A_REFINE);
    else Indirect((r.shape & SHAPE_LOCAL) ? SH_T_REFINE : SH_T_REFINE_G, A_REFINE);
    if (warp) {   // [temporal] depthWarp: which of REFINE's cells the warp moves (those not moving along with the head)
        BindCS(ctx, { s->flow2.srv.Get(), s->model.srv.Get(), src }, { s->wmask.uav.Get() });
        Indirect(SH_T_WMASK, A_REFINE);
    }
    Mark();

    // 5. accumulate into whichever history is not current (the GPU knows which)
    if (overlap) CopyPyramid();   // (nothing after this reads the previous pyramid)
    if (frames) {   // the frames kept and their poses beside the histories (t6, t7)
        const int accShader = ((r.shape & SHAPE_SHARPHIST) ? SH_T_ACCUML3F_X0 : SH_T_ACCUMF_X0) + x;
        for (int from = 0; from < 2; ++from) {
            const int to = 1 - from;
            BindCS(ctx, { src, s->flow2.srv.Get(), s->hist[from].srv.Get(), s->ctrl.srv.Get(), s->model.srv.Get(),
                          s->dhist[from].srv.Get(), s->ring.srv.Get(), s->cams.srv.Get() },
                   { s->hist[to].uav.Get(), s->dhist[to].uav.Get() });
            Indirect(accShader, from == 0 ? A_ACC01 : A_ACC10);
        }
    } else if (extra) {   // (the test hook's view at t7; otherwise as below)
        const int accShader = depth ? ((r.shape & SHAPE_SHARPHIST) ? SH_T_ACCUML3D_X0 : SH_T_ACCUMD_X0) + x
                                    : ((r.shape & SHAPE_SHARPHIST) ? SH_T_ACCUML3_X0 : SH_T_ACCUM_X0) + x;
        for (int from = 0; from < 2; ++from) {
            const int to = 1 - from;
            BindCS(ctx, { src, s->flow2.srv.Get(), s->hist[from].srv.Get(), s->ctrl.srv.Get(), depth ? s->model.srv.Get() : nullptr,
                          depth ? s->dhist[from].srv.Get() : nullptr, nullptr, extra },
                   { s->hist[to].uav.Get(), depth ? s->dhist[to].uav.Get() : nullptr });
            Indirect(accShader, from == 0 ? A_ACC01 : A_ACC10);
        }
    } else if (depth) {   // the depth history goes with the colour history, the same way round
        const int accShader = ((r.shape & SHAPE_SHARPHIST) ? SH_T_ACCUML3D_X0 : SH_T_ACCUMD_X0) + x;
        BindCS(ctx, { src, s->flow2.srv.Get(), s->hist[0].srv.Get(), s->ctrl.srv.Get(), s->model.srv.Get(), s->dhist[0].srv.Get() },
               { s->hist[1].uav.Get(), s->dhist[1].uav.Get() });
        Indirect(accShader, A_ACC01);
        BindCS(ctx, { src, s->flow2.srv.Get(), s->hist[1].srv.Get(), s->ctrl.srv.Get(), s->model.srv.Get(), s->dhist[1].srv.Get() },
               { s->hist[0].uav.Get(), s->dhist[0].uav.Get() });
        Indirect(accShader, A_ACC10);
    } else {
        const int accShader = ((r.shape & SHAPE_SHARPHIST) ? SH_T_ACCUML3_X0 : SH_T_ACCUM_X0) + x;
        BindCS(ctx, { src, s->flow2.srv.Get(), s->hist[0].srv.Get(), s->ctrl.srv.Get() }, { s->hist[1].uav.Get() });
        Indirect(accShader, A_ACC01);
        BindCS(ctx, { src, s->flow2.srv.Get(), s->hist[1].srv.Get(), s->ctrl.srv.Get() }, { s->hist[0].uav.Get() });
        Indirect(accShader, A_ACC10);
    }
    Mark();

    // 6. output into this texture's proxy (RCAS or copy)
    const int outShader = ((r.shape & SHAPE_RCAS) ? SH_T_OUTRCAS_X0 : SH_T_OUTCOPY_X0) + x;
    BindCS(ctx, { s->hist[1].srv.Get(), src, s->ctrl.srv.Get() }, { out });
    Indirect(outShader, A_OUT1);
    BindCS(ctx, { s->hist[0].srv.Get(), src, s->ctrl.srv.Get() }, { out });
    Indirect(outShader, A_OUT0);
    if (!overlap) Outer();
    if (r.shape & SHAPE_MARGIN) {   // outside the content rectangle (the compositor does not sample it): repaints only
        BindCS(ctx, { nullptr, src }, { out });
        Indirect(SH_T_MARGIN_X0 + x, A_MARGIN);
    }
    if (r.shape & SHAPE_FXPOST) {   // FXAA after the upscale: over all of it, into the proxy (in its encoding)
        BindCS(ctx, { ts->fxSRV.Get() }, { ts->proxyUAV.Get() });
        Indirect(x == kFloat ? SH_T_FXPOST_X2 : SH_T_FXPOST_X0, A_FXPOST);
    }
    Mark();

    // 7. this frame's pyramid becomes next frame's reference
    if (!overlap) CopyPyramid();
    Mark();
    // 8. [temporal] depthWarp, if this run's refresh is warped (the args the CPU wrote, RunStream): the proxy's frame and the
    //    eye's movement since, then the proxy moved by it into the stream's warped picture (or copied there)
    if (warp) {
        const bool timed = pq && r.warpArgs[0] != 0;
        if (timed) ctx->End(pq->tw[0].Get());
        ID3D11Buffer *wa = s->wargs.buf.Get();
        BindCS(ctx, { s->wmax.srv.Get(), s->ctrl.srv.Get(), s->model.srv.Get() }, { link->linkUAV, s->warp.uav.Get(), s->state.uav.Get() });
        SetCS(ctx, ds->cs[SH_T_WPLAN].Get());
        ctx->DispatchIndirect(wa, 0);
        BindCS(ctx, { ts->proxyRaw.Get(), srcRead, s->flow2.srv.Get(), s->wmax.srv.Get(), s->ctrl.srv.Get(), s->warp.srv.Get(),
                      s->wmask.srv.Get() },
               { s->warpUAV.Get() });
        SetCS(ctx, ds->cs[SH_T_WARP].Get());
        ctx->DispatchIndirect(wa, 12);
        if (timed) ctx->End(pq->tw[1].Get());
        if (pq) pq->warp = timed;
    }
    if (pq) {
        ctx->CopyResource(pq->ctrl.Get(), s->ctrl.buf.Get());   // this run's decision (new frame or not)
        pq->busy = mark == kTPasses + 1;
    }
}

bool EnsureRecorder(DevState *ds)
{
    if (ds->rec) return true;
    if (ds->recFailed) return false;
    ds->recFailed = true;   // (until it works)
    D3D11_FEATURE_DATA_THREADING th = {};
    ds->dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof(th));
    Ref<ID3D11DeviceContext> dc;
    HRESULT hr = ds->dev->CreateDeferredContext(0, dc.Put());
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = kTParamsBytes;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    Ref<ID3D11Buffer> cb;
    if (SUCCEEDED(hr)) hr = ds->dev->CreateBuffer(&bd, nullptr, cb.Put());
    if (FAILED(hr)) {
        LOGI("temporal: command lists not available on this device (0x%08lx): the passes are issued one by one",
             (unsigned long)hr);
        return false;
    }
    ds->rec = dc;
    ds->tcbRec = cb;
    ds->recFailed = false;
    LOGI("temporal: each texture's passes are recorded once into a command list and replayed (%s)",
         th.DriverCommandLists ? "the driver runs command lists itself" : "command lists emulated by the D3D11 runtime");
    return true;
}

} // namespace

// the FXAA views a run binds (none without FXAA)
static ID3D11ShaderResourceView *FxSRV(const TexState *ts, const StreamRun &r)
{
    return (r.shape & (SHAPE_FXPRE | SHAPE_FXPOST)) ? ts->fxSRV.Get() : nullptr;
}
static ID3D11UnorderedAccessView *FxUAV(const TexState *ts, const StreamRun &r)
{
    return (r.shape & (SHAPE_FXPRE | SHAPE_FXPOST)) ? ts->fxUAV.Get() : nullptr;
}

bool StreamListReady(DevState *ds, StreamRun &r)
{
    ViewEntry *ve = r.ve;
    TexState *ts = ve->tex.Get();
    Stream *s = r.link->stream;
    RecordedRun &rec = ve->rec;
    ID3D11UnorderedAccessView *mem = r.probe ? r.probe->memUAV.Get() : nullptr;
    ID3D11UnorderedAccessView *box = r.probe ? r.probe->boxUAV.Get() : nullptr;
    ID3D11UnorderedAccessView *warpOut = (r.shape & SHAPE_WARP) ? s->warpUAV.Get() : nullptr;
    ID3D11ShaderResourceView *proxyRaw = (r.shape & SHAPE_WARP) ? ts->proxyRaw.Get() : nullptr;
    if (rec.list && rec.streamId == s->id && rec.src.Get() == ve->srcRead.Get() && rec.proxy.Get() == ts->proxyUAV.Get() &&
        rec.probeMem.Get() == mem && rec.probeBox.Get() == box && rec.link.Get() == r.link->linkUAV && rec.tw == r.tw &&
        rec.th == r.th && rec.n == r.n && rec.shape == r.shape && rec.fxSRV.Get() == FxSRV(ts, r) && rec.fxUAV.Get() == FxUAV(ts, r) &&
        rec.debugGen == g_debugGen && rec.warpOut.Get() == warpOut && rec.proxyRaw.Get() == proxyRaw)
        return true;
    rec = RecordedRun();
    if (!EnsureRecorder(ds)) return false;
    ID3D11DeviceContext *dc = ds->rec.Get();
    {
        CsCacheScope cache(dc, true);   // (a deferred context starts empty, and FinishCommandList(FALSE) empties it)
        SetCSConstants(dc, ds->tcbRec.Get());
        ID3D11SamplerState *samp = ds->samp.Get();
        dc->CSSetSamplers(0, 1, &samp);
        IssueStream(dc, ds, r, nullptr);
    }
    HRESULT hr = dc->FinishCommandList(FALSE, rec.list.Put());
    if (FAILED(hr)) {   // (out of memory, or the device is gone): no more recording on this device
        rec = RecordedRun();
        dc->ClearState();
        ds->rec.Reset();
        ds->recFailed = true;
        LOGE("temporal: recording stream #%d's passes failed (0x%08lx); issuing them one by one", s->id, (unsigned long)hr);
        return false;
    }
    rec.streamId = s->id;
    rec.src = ve->srcRead;
    rec.proxy = ts->proxyUAV;
    rec.probeMem = Ref<ID3D11UnorderedAccessView>(mem, true);
    rec.probeBox = Ref<ID3D11UnorderedAccessView>(box, true);
    rec.link = Ref<ID3D11UnorderedAccessView>(r.link->linkUAV, true);
    rec.tw = r.tw;
    rec.th = r.th;
    rec.n = r.n;
    rec.shape = r.shape;
    rec.fxSRV = Ref<ID3D11ShaderResourceView>(FxSRV(ts, r), true);
    rec.fxUAV = Ref<ID3D11UnorderedAccessView>(FxUAV(ts, r), true);
    rec.warpOut = Ref<ID3D11UnorderedAccessView>(warpOut, true);
    rec.proxyRaw = Ref<ID3D11ShaderResourceView>(proxyRaw, true);
    rec.debugGen = g_debugGen;
    InterlockedIncrement(&g_stats.listsRecorded);
    return true;
}

void RunStream(ID3D11DeviceContext *ctx, DevState *ds, StreamRun &r, bool replay, LONGLONG now)
{
    StreamLink *link = r.link;
    Stream *s = link->stream;
    TexState *ts = r.ve->tex.Get();
    if (r.shape & SHAPE_WARP) ctx->UpdateSubresource(s->wargs.buf.Get(), 0, nullptr, r.warpArgs, 0, 0);   // ([temporal] depthWarp)
    if (r.shape & SHAPE_FPI) ctx->UpdateSubresource(s->fpArgs.buf.Get(), 0, nullptr, r.fpArgs, 0, 0);    // ([temporal] shownOnly)
    // [temporal] poseSource read on the GPU: POSE makes the run's parameters (from SteamVR's table of frames) into the constant
    // buffer its passes read
    ID3D11Buffer *posed = r.gpuPose ? IssuePose(ctx, ds, r, replay ? ds->tcbRec.Get() : ds->poseCb.Get()) : nullptr;
    if (replay) {
        if (!posed) ctx->UpdateSubresource(ds->tcbRec.Get(), 0, nullptr, &r.p, 0, 0);
        ctx->ExecuteCommandList(r.ve->rec.list.Get(), TRUE);   // (restores the context's state after)
        InterlockedIncrement(&g_stats.listsReplayed);
    } else {
        if (posed) {
            SetCSConstants(ctx, posed);
        } else {
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx->Map(ds->tcb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
            memcpy(m.pData, &r.p, sizeof(r.p));
            ctx->Unmap(ds->tcb.Get(), 0);
            SetCSConstants(ctx, ds->tcb.Get());
        }
        // per-pass timestamps, inside the timed batch this run is part of (none: not timed). A sample
        // of runs, at most 20 a second: each timed run adds a timestamp per pass group and a readback
        // to SteamVR's frame, and the averages need no more.
        PassQueries *pq = nullptr;
        if (ds->activeBatch >= 0 && ds->passWant && ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE &&
            now - ds->passTimedQpc >= g_qpf.QuadPart / 20) {
            pq = AcquirePassQueries(ds, ctx);
            if (pq) ds->passTimedQpc = now;
        }
        if (pq) {
            pq->batch = ds->activeBatch;
            pq->batchSerial = ds->q[ds->activeBatch].serial;
            pq->batchRead = false;
            pq->freq = 0;
        }
        IssueStream(ctx, ds, r, pq);
    }
    if (r.probe) r.probe->primed |= r.sliceMask;

    if (s->runs == 0)
        LOGI("temporal: stream #%d first run (texture #%llu, slices %u..%u)", s->id, (unsigned long long)ts->serial,
             link->first, link->first + r.n - 1);
    s->needReset = false;
    s->resetGen = g_resetGen;
    link->written = true;
    link->outGen = g_outGen;
    s->lastTexSerial = ts->serial;
    s->lastRunQpc = now;
    if (r.warpArgs[0]) s->warpRunQpc = now;
    s->runs++;
    s->runsInterval++;
    InterlockedIncrement(&g_stats.temporalRuns);
    InterlockedIncrement(&g_stats.upscales);
}

// ---- content check for the spatial path ------------------------------------------------------

bool CreateGateResources(DevState *ds)
{
    Buf fp, args;
    if (!CreateRaw(ds->dev.Get(), fp, 16, false, false) || !CreateRaw(ds->dev.Get(), args, 48, false, true)) return false;
    ds->gateFp = fp.buf;
    ds->gateFpUAV = fp.uav;
    ds->gateArgs = args.buf;
    ds->gateArgsUAV = args.uav;
    return true;
}

bool EnsureGate(DevState *ds, ContentGate &g)
{
    if (g.uav) return true;
    Buf b;
    if (!CreateRaw(ds->dev.Get(), b, 32, false, false)) return false;
    g.buf = b.buf.Detach();
    g.uav = b.uav.Detach();
    return true;
}

void ReleaseGate(ContentGate &g)
{
    DeferRelease(g.uav);
    DeferRelease(g.buf);
    g.uav = nullptr;
    g.buf = nullptr;
}

bool RunContentGate(ID3D11DeviceContext *ctx, DevState *ds, TexState *ts, ID3D11ShaderResourceView *src, UINT first,
                    UINT count, int xform, ContentGate &g, bool force, UINT gx, UINT gy, UINT gz, UINT gx2, UINT gy2,
                    UINT gx3, UINT gy3)
{
    if (!ds->gateFpUAV || !EnsureGate(ds, g)) return false;
    const UINT w = ts->src.Width, h = ts->src.Height;
    ContentProbe *probe = EnsureProbe(ds, ts);
    const uint32_t sliceMask = ((1u << count) - 1u) << first;
    TParams p = {};
    p.size01[0] = w; p.size01[1] = h;
    p.srcRect[2] = w; p.srcRect[3] = h;
    p.misc[0] = first;
    p.misc[1] = force ? TF_FORCE : 0u;
    if (probe) p.misc[1] |= (probe->primed & sliceMask) == sliceMask ? TF_PROBE : TF_PRIME;
    p.misc[2] = count;
    p.strides[0] = gx; p.strides[1] = gy; p.strides[2] = gz;
    p.size23[0] = gx2; p.size23[1] = gy2;
    p.size4out[0] = gx3; p.size4out[1] = gy3;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(ds->tcb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    memcpy(m.pData, &p, sizeof(p));
    ctx->Unmap(ds->tcb.Get(), 0);
    SetCSConstants(ctx, ds->tcb.Get());
    SetCS(ctx, ds->cs[SH_T_FPS_X0 + xform].Get());   // (its deciding group leaves the fingerprint sums at zero)
    BindCS(ctx, { src }, { ds->gateFpUAV.Get(), probe ? probe->memUAV.Get() : nullptr, probe ? probe->boxUAV.Get() : nullptr,
                           g.uav, ds->gateArgsUAV.Get() });
    ctx->Dispatch((w + 63) / 64, (h + 63) / 64, count);   // (the shader counts these groups)
    if (probe) probe->primed |= sliceMask;
    BindCS(ctx, {}, {});   // the args buffer must not stay bound as a UAV
    g.outGen = g_outGen;
    return true;
}

void TemporalSweep()
{
    if (!TryAcquireSRWLockExclusive(&g_streamLock)) return;
    auto &v = Streams();
    for (size_t i = 0; i < v.size();) {
        Stream *s = v[i];
        if (s->RefCount() == 1) {   // only the list still references it: its textures are gone
            LOGI("temporal: stream #%d released (%llu runs)", s->id, (unsigned long long)s->runs);
            v.erase(v.begin() + i);
            s->Release();
        } else {
            ++i;
        }
    }
    ReleaseSRWLockExclusive(&g_streamLock);
}

int TemporalDescribe(StreamDesc *out, int max)
{
    int n = 0;
    AcquireSRWLockShared(&g_streamLock);
    for (Stream *s : Streams()) {
        if (n >= max) break;
        // new app frames as counted on the GPU (CPU runs count every draw of every texture)
        out[n++] = { (uint32_t)s->id, s->w, s->h, s->outW, s->outH, (uint32_t)s->textures, (uint64_t)s->gpuNew };
    }
    ReleaseSRWLockShared(&g_streamLock);
    return n;
}

void TemporalResetAll(const char *why)
{
    InterlockedIncrement(&g_resetGen);
    if (!Streams().empty()) LOGI("temporal: history reset (%s)", why);
}

void StreamPause(StreamLink *link)
{
    // the eye is on the spatial path for now: start over when it comes back, and repaint
    if (link->stream) link->stream->needReset = true;
    link->written = false;
}

// ---- content rectangles ----------------------------------------------------------------------

ContentProbe::ContentProbe() {}

ContentProbe::~ContentProbe()
{
    DeferRelease(memUAV.Detach());
    DeferRelease(boxUAV.Detach());
    DeferRelease(mem.Detach());
    DeferRelease(box.Detach());
    DeferRelease(staging.Detach());
}

LinkGeo ContentGeo(const TexState *ts)
{
    LinkGeo g;
    const UINT tw = ts->src.Width, th = ts->src.Height;
    const ContentProbe *p = ts->probe.Get();
    if (!p || !p->sub || !g_cfg.detectContent) {
        g.cw = tw;
        g.ch = th;
        g.outW = ts->plan.outW;
        g.outH = ts->plan.outH;
        return g;
    }
    g.full = false;
    g.sx = p->rx;
    g.sy = p->ry;
    g.cw = p->rw;
    g.ch = p->rh;
    g.ox = (UINT)std::min(floor(g.sx * ts->plan.scaleX + 0.5), (double)ts->plan.outW - 1);
    g.oy = (UINT)std::min(floor(g.sy * ts->plan.scaleY + 0.5), (double)ts->plan.outH - 1);
    g.outW = (UINT)std::max(1.0, std::min(floor(g.cw * ts->plan.scaleX + 0.5), (double)(ts->plan.outW - g.ox)));
    g.outH = (UINT)std::max(1.0, std::min(floor(g.ch * ts->plan.scaleY + 0.5), (double)(ts->plan.outH - g.oy)));
    return g;
}

// Render thread (immediate context), holding g_workLock: reads the windows that ended and starts
// new ones, every probeWindowMs per texture.
void PollProbes(ID3D11DeviceContext *ctx, ID3D11Device *dev)
{
    auto &v = Probes();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int ms = now.QuadPart < g_probeFastUntil ? std::min(g_cfg.probeWindowMs, 100) : g_cfg.probeWindowMs;
    const LONGLONG window = (LONGLONG)ms * g_qpf.QuadPart / 1000;
    for (size_t i = 0; i < v.size();) {
        ContentProbe *p = v[i];
        if (p->dead) {
            v.erase(v.begin() + i);
            p->Release();
            continue;
        }
        ++i;
        if (p->dev != dev) continue;   // copies and maps must stay on the probe's own device
        if (p->pending) {
            D3D11_MAPPED_SUBRESOURCE m;
            HRESULT hr = ctx->Map(p->staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
            if (SUCCEEDED(hr)) {
                uint32_t b[4];
                memcpy(b, m.pData, sizeof(b));
                ctx->Unmap(p->staging.Get(), 0);
                ProbeWindow(p, b, now.QuadPart);
            }
            p->pending = false;
        }
        // every texture's windows end in the same call: an eye's textures judge the same span of
        // time, so they see a change of the picture in the same window
        if (now.QuadPart / window != p->windowSlot) {
            ctx->CopyResource(p->staging.Get(), p->box.Get());
            const UINT ones[4] = { ~0u, ~0u, ~0u, ~0u };
            ctx->ClearUnorderedAccessViewUint(p->boxUAV.Get(), ones);
            p->pending = true;
            p->windowSlot = now.QuadPart / window;
        }
    }
}

void ContentHint(const char *who)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const bool was = now.QuadPart < g_probeFastUntil;
    // the app sends this as it starts the change and again when SteamVR took it; the game follows
    // within a frame or a few
    g_probeFastUntil = now.QuadPart + 5 * g_qpf.QuadPart;
    if (!was)
        LOGI("content: %s is changing the game's resolution; looking for the new picture size every %d ms for a few seconds", who,
             std::min(g_cfg.probeWindowMs, 100));
}

// ---- eye pools -------------------------------------------------------------------------------

int NotePool(const OutSig &sig, TexState *ts, StreamLink *link, LONGLONG now)
{
    const bool eye = sig.valid && (sig.vx != 0 || sig.vy != 0 || sig.vw < (int)sig.rtW || sig.vh < (int)sig.rtH);
    if (!eye) {
        if (link) link->pool = -1;
        return -1;
    }
    int pi = -1;
    for (int i = 0; i < g_poolN && pi < 0; ++i)
        if (g_pools[i].sig == sig) pi = i;
    if (pi < 0) {
        if (g_poolN < 4) pi = g_poolN++;
        else {
            pi = 0;
            for (int i = 1; i < g_poolN; ++i)
                if (g_pools[i].lastQpc < g_pools[pi].lastQpc) pi = i;
        }
        g_pools[pi] = Pool();
        g_pools[pi].sig = sig;
        g_pools[pi].epoch = ++g_poolEpochs;
    }
    Pool &P = g_pools[pi];
    P.lastQpc = now;
    if (ContentProbe *p = ts->probe.Get()) {
        p->pool = pi;
        p->poolEpoch = P.epoch;
        p->drawQpc = now;
    }
    const int k = (P.head + P.n) % 16;
    if (P.n < 16) P.n++;
    else P.head = (P.head + 1) % 16;
    P.d[k] = { ts->serial, link && link->stream ? link->stream->id : 0, ts->src.Format, ts->src.Width, ts->src.Height, now };
    if (link) link->pool = pi;
    return pi;
}

bool PoolMixed(const StreamLink *link, const TexState *ts, LONGLONG now)
{
    if (!link || link->pool < 0 || link->pool >= g_poolN) return false;
    Pool &P = g_pools[link->pool];
    if (P.holdUntil > now) {
        InterlockedIncrement(&g_pausedDraws);
        return true;
    }
    const bool mixed = PoolInterleaved(P, ts->src.Format, ts->src.Width, ts->src.Height, now);
    if (!mixed) {
        P.mixedSince = 0;
        return false;
    }
    InterlockedIncrement(&g_pausedDraws);
    // A new episode, also when the last one ended without a draw finding the eye unmixed (say the
    // mode changed to FSR 1 meanwhile): an old start must not count towards the 10 s below.
    const bool fresh = P.mixedSince == 0 || now - P.mixedSeen > g_qpf.QuadPart;
    P.mixedSeen = now;
    if (fresh) {
        P.mixedSince = now;
        LOGI("temporal: the textures drawn into the eye viewport (%d,%d %dx%d) are on different histories; FSR 1 for all "
             "of them until they share one", P.sig.vx, P.sig.vy, P.sig.vw, P.sig.vh);
    } else if (now - P.mixedSince > 10 * g_qpf.QuadPart) {
        // Not resolving (say the game renders each of them at a different size): stop holding the
        // histories for a while, then try again.
        P.holdUntil = now + 30 * g_qpf.QuadPart;
        P.mixedSince = 0;
        LOGI("temporal: the eye viewport (%d,%d %dx%d) still has textures of different picture sizes after 10 s; FSR 1 there "
             "for 30 s, then trying again (restarting the game after a resolution change avoids this)",
             P.sig.vx, P.sig.vy, P.sig.vw, P.sig.vh);
    }
    return true;
}

bool PoolEyeTexture(int pool, const TexState *ts, LONGLONG now)
{
    // several textures like this one drawn in turn into the same eye viewport
    if (pool < 0 || pool >= g_poolN) return false;
    const Pool &P = g_pools[pool];
    for (int i = 0; i < P.n; ++i) {
        const PoolDraw &d = P.d[(P.head + i) % 16];
        if (d.serial != ts->serial && now - d.qpc <= g_qpf.QuadPart && d.fmt == ts->src.Format &&
            SameShape(d.texW, d.texH, ts->src.Width, ts->src.Height))
            return true;
    }
    return false;
}

bool PoolHasUpscaledLike(const OutSig &sig, DXGI_FORMAT fmt, UINT w, UINT h, LONGLONG now, uint64_t notSerial, LONGLONG since)
{
    const bool eye = sig.valid && (sig.vx != 0 || sig.vy != 0 || sig.vw < (int)sig.rtW || sig.vh < (int)sig.rtH);
    if (!eye) return false;
    for (int i = 0; i < g_poolN; ++i) {
        const Pool &P = g_pools[i];
        if (!(P.sig == sig)) continue;
        for (int k = 0; k < P.n; ++k) {
            const PoolDraw &d = P.d[(P.head + k) % 16];
            if (now - d.qpc <= g_qpf.QuadPart && d.qpc > since && d.serial != notSerial && d.fmt == fmt &&
                SameShape(d.texW, d.texH, w, h))
                return true;
        }
    }
    return false;
}

void PoolStatus(int *pools, int *mixed)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int n = 0, mx = 0;
    for (int i = 0; i < g_poolN; ++i) {
        const Pool &P = g_pools[i];
        if (now.QuadPart - P.lastQpc > 2 * g_qpf.QuadPart) continue;
        ++n;
        const PoolDraw &last = P.d[(P.head + P.n - 1) % 16];
        // a moment on the spatial path while an eye's textures move to a new history together is
        // not worth reporting; one that lasts is
        if (P.holdUntil > now.QuadPart || (P.n > 0 && P.mixedSince != 0 && now.QuadPart - P.mixedSince > g_qpf.QuadPart &&
                                           now.QuadPart - P.mixedSeen <= g_qpf.QuadPart &&
                                           PoolInterleaved(P, last.fmt, last.texW, last.texH, now.QuadPart)))
            ++mx;
    }
    *pools = n;
    *mixed = mx;
}

// Reads each stream's GPU counters (new app frames, checks, forced repaints) without waiting: a
// copy is requested now and picked up on a later call. Render thread, immediate context.
namespace {

// [temporal] depthWarp: what the CPU takes from the warp buffer read back (TemporalPollCounters): the nearest depth WPLAN
// found in the area at its last run, if it ran since the last read (for the CPU's plans)
void WarpReadBack(Stream *s, const uint32_t *v)
{
    bool ran = false;
    float a = 0.0f;
    for (UINT z = 0; z < s->slices && z < 2; ++z) {
        const uint32_t b = z * 32;   // (WARP_STRIDE in words)
        for (int k = 0; k < 8; ++k) ran = ran || !s->haveWarp || v[b + 4 + k] != s->warpRd[b + 4 + k];
        float e;
        memcpy(&e, &v[b + 14], 4);
        a = std::max(a, e);
    }
    if (ran && s->haveWarp) {
        s->nearAlpha = std::min(std::max(a, 0.02f), 1.0f);
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        s->nearQpc = q.QuadPart;
    }
    memcpy(s->warpRd, v, sizeof(s->warpRd));
    s->haveWarp = true;
}

} // namespace

void TemporalPollCounters(ID3D11DeviceContext *ctx, ID3D11Device *dev)
{
    AcquireSRWLockShared(&g_streamLock);
    for (Stream *s : Streams()) {
        if (s->dev != dev) continue;   // copies and maps must stay on the stream's own device
        if (s->stagingPending) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(s->staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
                ReadCounters((const uint32_t *)m.pData, s->gpuNew, s->gpuCalls, s->gpuForced, s->gpuEarly, s->gpuHold);
                if (s->gpuHold[2] & 0xffffu) CompositorNoteHoldRanOut();   // (for [temporal] shownOnly's verdict in the log)
                ctx->Unmap(s->staging.Get(), 0);
                s->stagingPending = false;
                s->haveCounters = true;
                // Every run counts itself on the GPU (DECIDE), and the copy holds all runs issued
                // before it. Runs missing there were replayed from command lists the driver did not
                // execute again (DXVK does that unless d3d11.dcSingleUseMode = False).
                const uint32_t lost = (uint32_t)s->runsCopied - s->gpuCalls;
                if (lost >= 4 && lost < 0x80000000u && g_cfg.commandLists && !InterlockedExchange(&g_listsOff, 1))
                    LOGE("temporal: %u of %llu runs of stream #%d replayed from command lists did not run: replaying them is off "
                         "(the passes are issued one by one)", lost, (unsigned long long)s->runsCopied, s->id);
            }
        }
        if (!s->stagingPending) {
            ctx->CopyResource(s->staging.Get(), s->state.buf.Get());
            s->stagingPending = true;
            s->runsCopied = s->runs;
        }
        if (s->dstats.buf && s->dstatsStaging) {   // [temporal] depth=alpha: the depth's counts
            D3D11_MAPPED_SUBRESOURCE m;
            if (s->dstatsPending && SUCCEEDED(ctx->Map(s->dstatsStaging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
                memcpy(s->dst, m.pData, sizeof(s->dst));
                ctx->Unmap(s->dstatsStaging.Get(), 0);
                s->dstatsPending = false;
                // the frames since the last read: with depth, without; a line when that changes
                uint32_t with = 0, without = 0;
                for (int z = 0; z < 2; ++z) {
                    with += s->dst[z * 72 + 2] - s->dstSeen[z * 4 + 2];
                    without += s->dst[z * 72 + 3] - s->dstSeen[z * 4 + 3];
                    for (int k = 0; k < 4; ++k) s->dstSeen[z * 4 + k] = s->dst[z * 72 + k];
                }
                if (s->haveDstats && with + without > 0) {
                    const int state = with >= without ? 1 : 0;
                    if (state != s->depthState)
                        LOGI("temporal: stream #%d: %s", s->id,
                             state ? "depth in the alpha (depth=alpha works)"
                                   : "no depth in the alpha (alpha 255 over almost all the area: as without depth=alpha)");
                    s->depthState = state;
                }
                s->haveDstats = true;
            }
            if (!s->dstatsPending) {
                ctx->CopyResource(s->dstatsStaging.Get(), s->dstats.buf.Get());
                s->dstatsPending = true;
            }
        }
        if (s->frames && s->camStaging) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (s->camPending && SUCCEEDED(ctx->Map(s->camStaging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
                memcpy(s->cam, m.pData, sizeof(s->cam));
                ctx->Unmap(s->camStaging.Get(), 0);
                s->camPending = false;
                s->haveCam = true;
            }
            if (!s->camPending) {
                const D3D11_BOX box = { kCamsStats, 0, 0, kCamsStats + 64, 1, 1 };
                ctx->CopySubresourceRegion(s->camStaging.Get(), 0, 0, 0, 0, s->cams.buf.Get(), 0, &box);
                s->camPending = true;
            }
        }
        if (s->warpOk && s->warpStaging) {   // [temporal] depthWarp: its buffer (the nearest depth, the counts)
            D3D11_MAPPED_SUBRESOURCE m;
            if (s->warpPending && SUCCEEDED(ctx->Map(s->warpStaging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
                uint32_t v[64];
                memcpy(v, m.pData, sizeof(v));
                ctx->Unmap(s->warpStaging.Get(), 0);
                s->warpPending = false;
                WarpReadBack(s, v);
            }
            if (!s->warpPending) {
                ctx->CopyResource(s->warpStaging.Get(), s->warp.buf.Get());
                s->warpPending = true;
            }
        }
    }
    ReleaseSRWLockShared(&g_streamLock);
}

void TemporalPollPoses(DevState *ds, ID3D11DeviceContext *ctx)
{
    if (!ds || !ds->poseOk || !ds->poseStatsStaging) return;
    if (ds->poseStatsPending) {   // (POSE's counts, cumulative: CompositorNoteGpu takes what changed since this device's last)
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(ds->poseStatsStaging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
            uint32_t v[kPoseStatsBytes / 4];
            memcpy(v, m.pData, sizeof(v));
            ctx->Unmap(ds->poseStatsStaging.Get(), 0);
            ds->poseStatsPending = false;
            static_assert(sizeof(v) == sizeof(ds->poseStatsPrev), "POSE's counts: 44 words");
            ds->poseTableOkEpoch = CompositorGpuEpoch();
            ds->poseTableOk = CompositorNoteGpu(v, ds->poseStatsPrev);
        }
    }
    if (!ds->poseStatsPending) {
        ctx->CopyResource(ds->poseStatsStaging.Get(), ds->poseStats.Get());
        ds->poseStatsPending = true;
    }
}

void TemporalLogStats(ID3D11DeviceContext *ctx, ID3D11Device *dev, double seconds)
{
    TemporalPollCounters(ctx, dev);
    AcquireSRWLockShared(&g_streamLock);
    for (Stream *s : Streams()) {
        if (s->dev != dev || !s->haveCounters) continue;
        const uint32_t nf = s->gpuNew, calls = s->gpuCalls, forced = s->gpuForced;
        if (s->haveBaseline) {
            // ([temporal] poseSource read on the GPU: frames whose pixels were in their texture before SteamVR's table listed
            // them, which POSE could give no pose; see TF_OLDER in temporal.hlsl)
            char early[400] = "";
            int en = 0;
            if (s->gpuEarly != s->baseEarly)
                en = snprintf(early, sizeof(early), " early=%u (new frames a refresh before SteamVR's table listed them: processed "
                                                    "without the compositor's poses)", s->gpuEarly - s->baseEarly);
            // (DECIDE's TF_HOLD: new pixels in a texture SteamVR doesn't show yet wait for its table)
            if (s->gpuHold[0] != s->baseHold[0] || s->gpuHold[2] != s->baseHold[2])
                snprintf(early + en, sizeof(early) - en, " held=%u runs (new frames in a texture SteamVR doesn't show yet, kept "
                         "back for its table: %u then processed with it, %u when the wait ran out%s)",
                         s->gpuHold[0] - s->baseHold[0], (s->gpuHold[1] - s->baseHold[1]) & 0xffffu,
                         (s->gpuHold[2] - s->baseHold[2]) & 0xffffu,
                         (s->gpuHold[2] >= 2 && s->gpuHold[2] * 8 > s->gpuHold[1]) ? "; that was too often: nothing is held any more" : "");
            LOGI("stats:   temporal stream #%d %ux%u x%u -> %ux%u: textures=%ld draws=%llu new app frames=%u (%.1f/s) "
                 "repeats=%u forced=%u%s",
                 s->id, s->w, s->h, s->slices, s->outW, s->outH, (long)s->textures, (unsigned long long)s->runsInterval,
                 nf - s->baseNew, seconds > 0 ? (nf - s->baseNew) / seconds : 0.0, (calls - s->baseCalls) - (nf - s->baseNew),
                 forced - s->baseForced, early);
        }
        s->baseNew = nf;
        s->baseCalls = calls;
        s->baseForced = forced;
        s->baseEarly = s->gpuEarly;
        memcpy(s->baseHold, s->gpuHold, sizeof(s->baseHold));
        s->haveBaseline = true;
        s->runsInterval = 0;
        if (s->frames && s->haveCam) {
            // [temporal] frames, since the last line: how many frames were kept beside each new one, why they were dropped,
            // and which timing of SteamVR's poses fits the picture's own motion (see RingAdvance in temporal.hlsl)
            uint32_t d[16];
            for (int i = 0; i < 16; ++i) d[i] = s->cam[i] - s->camBase[i];
            if (s->haveCamBase && d[0]) {
                const double t = d[12] ? 1.0 / (256.0 * d[12]) : 0.0;
                LOGI("stats:   frames (stream #%d): %.1f of %u kept beside each of %u new frames; dropped %u times (the fit %u, "
                     "a slide %u), %u frames without poses, %u without depth. Poses against the picture's motion, px a frame over "
                     "%u frames moving %.2f: as they come %.3f, if a frame late %.3f, if a frame early %.3f",
                     s->id, (double)d[1] / d[0], s->frames - 1, d[0], d[2] + d[3], d[2], d[3], d[4], d[15], d[12], d[13] * t,
                     d[5] * t, d[6] * t, d[7] * t);
            }
            memcpy(s->camBase, s->cam, sizeof(s->camBase));
            s->haveCamBase = true;
        }
        if (s->haveDstats) {
            // [temporal] depth=alpha, since the last line: how much of the area had depth (of the fit's points), in how
            // many frames, and how far it was there (the median, and the nearest tenth)
            uint32_t d[72] = {};
            for (int z = 0; z < 2; ++z)
                for (int k = 0; k < 72; ++k) d[k] += s->dst[z * 72 + k] - s->dstBase[z * 72 + k];
            if (s->haveDstatsBase && d[2] + d[3] > 0) {
                uint32_t nd = 0;
                for (int k = 8; k < 72; ++k) nd += d[k];
                double med = 0, near10 = 0;
                if (nd) {   // (from the nearest: the bins of the largest alpha first)
                    uint32_t cum = 0;
                    for (int k = 71; k >= 8; --k) {
                        const uint32_t before = cum;
                        cum += d[k];
                        const double a = ((k - 8) * 4 + 2) / 255.0, dist = g_cfg.depthScale / a;
                        if (before < nd / 10 + 1 && cum >= nd / 10 + 1) near10 = dist;
                        if (before < nd / 2 + 1 && cum >= nd / 2 + 1) med = dist;
                    }
                }
                LOGI("stats:   depth (stream #%d): %.0f%% of the area had depth (the fit's points); %u frames with depth, %u "
                     "without; there: median %.2f m, the nearest tenth under %.2f m (depthScale %.3f)",
                     s->id, d[0] ? 100.0 * d[1] / d[0] : 0.0, d[2], d[3], med, near10, g_cfg.depthScale);
            }
            memcpy(s->dstBase, s->dst, sizeof(s->dstBase));
            s->haveDstatsBase = true;
        }
        if (s->warpOk && s->haveWarp) {
            // [temporal] depthWarp, since the last line: the refreshes the CPU planned warped and why not the others; what the
            // GPU then did with the planned ones (warped, or copied and why); the corrections; the eye's movement since the
            // frames were rendered (at a frame's first showing that is SteamVR's re-prediction: about 0)
            const Stream::WarpCpu &c = s->wc;
            if (s->haveWarpBase && c.plans) {
                uint32_t g[8] = {}, sum16 = 0, ahead = 0, held = 0;
                float big = 0.0f;
                for (UINT z = 0; z < s->slices && z < 2; ++z) {
                    const uint32_t b = z * 32;   // (WARP_STRIDE in words)
                    for (int k = 0; k < 8; ++k) g[k] += s->warpRd[b + 4 + k] - s->warpBase[b + 4 + k];
                    ahead += s->warpRd[b + 16] - s->warpBase[b + 16];
                    held += s->warpRd[b + 19] - s->warpBase[b + 19];   // (warpClamp: Warp + 76)
                    sum16 += s->warpRd[b + 13] - s->warpBase[b + 13];
                    float mx;
                    memcpy(&mx, &s->warpRd[b + 12], 4);
                    big = std::max(big, mx);
                }
                char moved[160];   // (for the plans left to the GPU, the movement is in the compositor poses' GPU line)
                if (c.nFirst + c.nAgain)
                    snprintf(moved, sizeof(moved), "%.1f mm at first showings, %.1f mm shown again, %.1f mm at most",
                             c.nFirst ? c.movedFirst / c.nFirst * 1000.0 : 0.0, c.nAgain ? c.movedAgain / c.nAgain * 1000.0 : 0.0,
                             c.movedMax * 1000.0);
                else
                    snprintf(moved, sizeof(moved), "%s", c.gpu ? "in the compositor poses' GPU line" : "not known");
                LOGI("stats:   depthWarp (stream #%d): %u refreshes; planned warped %u (%u of them left to the GPU, which reads the "
                     "table of frames; the CPU's estimate up to %.1f px); not: %u less than warpMin, %u far more than warpMax, %u no "
                     "poses read, %u another frame than the newest, %u the plane SteamVR's warp uses not known, %u moved more than "
                     "5 cm, %u the table on the GPU not read right lately, %u other. The GPU warped %u (mean %.2f px; the largest so "
                     "far %.1f; %u of them while the stream had the next frame already, %u with the nearest points held at warpMax), copied "
                     "%u (%u another frame in the proxy, "
                     "%u a frame without depth, %u less than warpMin, %u more than warpMax, %u no movement, %u moved over 25 cm) and "
                     "wrote nothing for %u (another texture, the one shown not known). The eye's movement since the frame: %s; "
                     "nearest alpha %.3f",
                     s->id, c.plans, c.warped, c.gpu, c.corrMax, c.why[6], c.why[7], c.why[2], c.why[3], c.why[4], c.why[5], c.why[9],
                     c.why[1], g[0], g[0] ? sum16 / 16.0 / g[0] : 0.0, big, ahead, held, g[1] + g[2] + g[4] + g[5] + g[6] + g[7], g[1], g[2],
                     g[6], g[7], g[4], g[5], g[3], moved, s->nearAlpha);
            }
            memcpy(s->warpBase, s->warpRd, sizeof(s->warpBase));
            s->haveWarpBase = true;
            s->wc = Stream::WarpCpu();
        }
    }
    ReleaseSRWLockShared(&g_streamLock);
}

} // namespace vu

// ---------------------------------------------------------------------------------------------
// Test hook: blocking read of a stream's GPU-side counters. Never called in normal operation.
// out[0..15] = state words, out[16] = stream id, out[17] = linked textures, out[18] = CPU runs,
// out[19..22] = region x, y, w, h, out[23..24] = output size. out must hold 32 words.
extern "C" __declspec(dllexport) int VrUpscaleDebugStream(int index, uint32_t *out)
{
    auto &v = vu::Streams();   // test-only: the harness drives one thread
    if (index < 0 || index >= (int)v.size()) return (int)v.size();
    vu::Stream *s = v[index];
    vu::Ref<ID3D11Device> dev;
    s->state.buf->GetDevice(dev.Put());
    vu::Ref<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(ctx.Put());
    ctx->CopyResource(s->debugStaging.Get(), s->state.buf.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(s->debugStaging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        memcpy(out, m.pData, 64);   // (the state's first 16 words)
        memcpy(&out[26], (const uint8_t *)m.pData + 64, 4);   // (out[26]: new frames in runs whose table entry was older)
        // (TF_HOLD: out[27] runs that held new pixels back, out[28] the held frames' ends (low 16 bits processed once shown
        // or listed, high: the wait ran out))
        memcpy(&out[27], (const uint8_t *)m.pData + 68, 4);
        memcpy(&out[28], (const uint8_t *)m.pData + 76, 4);
        ctx->Unmap(s->debugStaging.Get(), 0);
    }
    out[16] = (uint32_t)s->id;
    out[17] = (uint32_t)s->textures;
    out[18] = (uint32_t)s->runs;
    out[19] = s->rx; out[20] = s->ry; out[21] = s->rw; out[22] = s->rh;   // the region (CPU side, this frame)
    out[23] = s->outW; out[24] = s->outH;
    out[25] = (uint32_t)(s->side + 1);   // 0 unknown, 1 left, 2 right
    return (int)v.size();
}

// Test hook: blocking read of a stream's [temporal] frames counts (slice 0's 16 values of CAM_STATS: see RingAdvance
// in temporal.hlsl). Returns the number of streams (0: no such stream), or -1 when this one keeps no frames or the
// read failed. Never called in normal operation.
extern "C" __declspec(dllexport) int VrUpscaleDebugFrames(int index, uint32_t *out)
{
    auto &v = vu::Streams();
    if (index < 0 || index >= (int)v.size()) return 0;
    vu::Stream *s = v[index];
    if (!s->frames || !s->cams.buf) return -1;
    vu::Ref<ID3D11Device> dev;
    s->cams.buf->GetDevice(dev.Put());
    vu::Ref<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(ctx.Put());
    vu::Ref<ID3D11Buffer> st;   // (one of its own: the periodic read's may be in flight)
    if (!vu::CreateStaging(dev.Get(), st, 64)) return -1;
    const D3D11_BOX box = { vu::kCamsStats, 0, 0, vu::kCamsStats + 64, 1, 1 };
    ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, s->cams.buf.Get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return -1;
    memcpy(out, m.pData, 64);
    ctx->Unmap(st.Get(), 0);
    return (int)v.size();
}

// Test hook: blocking read of a stream's [temporal] depthWarp state: out[0..31] its warp buffer's slice 0 (see temporal.hlsl's
// depthWarp section: the decision and the movement used first, then the counts, the largest correction and their sum, the
// area's largest alpha and the correction at the last run), out[32] the last plan (1 warped), out[33] the CPU's estimate of
// the correction then (output px, float bits), out[34] the nearest alpha it goes by (float bits), out[35] the stream's eye
// (side + 1). out must hold 64 words. Returns the number of streams (0: no such stream), or -1 when this one has no warp or
// the read failed. Never called in normal operation.
extern "C" __declspec(dllexport) int VrUpscaleDebugWarp(int index, uint32_t *out)
{
    auto &v = vu::Streams();
    if (index < 0 || index >= (int)v.size()) return 0;
    vu::Stream *s = v[index];
    if (!s->warpOk || !s->warp.buf) return -1;
    vu::Ref<ID3D11Device> dev;
    s->warp.buf->GetDevice(dev.Put());
    vu::Ref<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(ctx.Put());
    vu::Ref<ID3D11Buffer> st;
    if (!vu::CreateStaging(dev.Get(), st, vu::kWarpBytes)) return -1;
    ctx->CopyResource(st.Get(), s->warp.buf.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return -1;
    memcpy(out, m.pData, 32 * 4);
    ctx->Unmap(st.Get(), 0);
    out[32] = s->planWarp ? 1u : 0u;
    memcpy(&out[33], &s->planCorr, 4);
    memcpy(&out[34], &s->nearAlpha, 4);
    out[35] = (uint32_t)(s->side + 1);
    return (int)v.size();
}

// Test hook: blocking read of a stream's current flow field (L2 grid, RGBA16F: dx, dy in input px,
// residual, valid). Writes up to maxFloats floats as [slice][y][x][4]; returns the float count needed.
// out2[0..1] = grid width/height. Never called in normal operation.
extern "C" __declspec(dllexport) int VrUpscaleDebugFlow(int index, float *out, int maxFloats, int *dims)
{
    auto &v = vu::Streams();
    if (index < 0 || index >= (int)v.size()) return 0;
    vu::Stream *s = v[index];
    const UINT gw = s->lw[2], gh = s->lh[2], n = s->slices;
    if (dims) { dims[0] = (int)gw; dims[1] = (int)gh; dims[2] = (int)n; }
    const int need = (int)(gw * gh * n * 4);
    if (!out || maxFloats < need) return need;
    vu::Ref<ID3D11Device> dev;
    s->flow2.tex->GetDevice(dev.Put());
    vu::Ref<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(ctx.Put());
    D3D11_TEXTURE2D_DESC d;
    s->flow2.tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    vu::Ref<ID3D11Texture2D> st;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, st.Put()))) return -1;
    ctx->CopyResource(st.Get(), s->flow2.tex.Get());
    for (UINT z = 0; z < n; ++z) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(st.Get(), z, D3D11_MAP_READ, 0, &m))) return -1;
        for (UINT y = 0; y < gh; ++y) {
            const uint16_t *row = (const uint16_t *)((const uint8_t *)m.pData + (size_t)y * m.RowPitch);
            for (UINT x = 0; x < gw * 4; ++x) {
                uint16_t hbits = row[x];
                uint32_t sign = (hbits & 0x8000u) << 16, e = (hbits >> 10) & 0x1f, mant = hbits & 0x3ff, f;
                if (e == 0) f = sign;
                else if (e == 31) f = sign | 0x7f800000u | (mant << 13);
                else f = sign | ((e - 15 + 127) << 23) | (mant << 13);
                memcpy(&out[((size_t)z * gh + y) * gw * 4 + x], &f, 4);
            }
        }
        ctx->Unmap(st.Get(), z);
    }
    return need;
}

// Test hook: force a uniform flow (input px, cur -> prev) for every stream; enable = 0 restores
// normal motion estimation. Used to measure the accumulation with perfect registration.
extern "C" __declspec(dllexport) void VrUpscaleDebugForceFlow(float dx, float dy, int enable)
{
    vu::g_debugFlow[0] = dx;
    vu::g_debugFlow[1] = dy;
    vu::g_debugFlow[2] = enable ? 1.0f : 0.0f;
}

// Test hook: one more view for REFINE and ACCUM to read, at t7 (nullptr: none again), for variants of those
// passes that VrUpscaleDebugShader put in: the harness's ground truth (each pixel's true motion, say). The
// view must be on the compositor's device; it is held until replaced.
extern "C" __declspec(dllexport) void VrUpscaleDebugExtra(ID3D11ShaderResourceView *view)
{
    if (view) view->AddRef();
    ID3D11ShaderResourceView *old = vu::g_debugExtra;
    vu::g_debugExtra = view;
    InterlockedIncrement(&vu::g_debugGen);
    if (old) vu::DeferRelease(old);
}

// Test hook: a texture's content rectangle. out[0..3] = x, y, w, h; out[4] = part of the texture;
// out[5] = changes of the rectangle; out[6] = observation windows with changes; out[7] = probe exists.
// Returns 0 if the texture has no upscaler state. Never called in normal operation.
extern "C" __declspec(dllexport) int VrUpscaleDebugContent(ID3D11Texture2D *tex, uint32_t *out)
{
    memset(out, 0, 8 * sizeof(uint32_t));
    IUnknown *unk = nullptr;
    UINT sz = sizeof(unk);
    if (!tex || FAILED(tex->GetPrivateData(vu::kGuidTexState, &sz, &unk)) || !unk) return 0;
    vu::TexState *ts = static_cast<vu::TexState *>(unk);
    if (vu::ContentProbe *p = ts->probe.Get()) {
        out[0] = p->rx; out[1] = p->ry; out[2] = p->rw; out[3] = p->rh;
        out[4] = p->sub ? 1u : 0u;
        out[5] = (uint32_t)p->gen;
        out[6] = (uint32_t)p->active;
        out[7] = 1;
    }
    unk->Release();
    return 1;
}

// Test hook: draws that went to the spatial path because their eye's textures were on different
// histories (or the eye was held there), since the DLL loaded.
extern "C" __declspec(dllexport) int VrUpscaleDebugPaused()
{
    return (int)vu::g_pausedDraws;
}

// Test hook: eye pools seen in the last 2 s, and how many of them are on the spatial path because
// their textures are on different histories (for more than a second, as the app is told).
extern "C" __declspec(dllexport) int VrUpscaleDebugPools(int *mixed)
{
    int n = 0, mx = 0;
    vu::PoolStatus(&n, &mx);
    if (mixed) *mixed = mx;
    return n;
}
