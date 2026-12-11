// Types shared between the spatial path (upscaler.cpp) and the temporal path (temporal.cpp).
#pragma once

#include "common.h"
#include "permutations.h"

#include <initializer_list>

struct VuGazeInfo;   // control_shared.h
struct VuCapture;
struct VuGazeSample;

namespace vu {

constexpr UINT kSharedMask = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                             D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
constexpr int kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
constexpr UINT kCsSrvSlots = 8;   // compute slots our passes touch (saved and restored)
constexpr UINT kCsUavSlots = 8;

enum Xform { kRaw = 0, kSrgb = 1, kFloat = 2 };
const char *XformName(int x);

extern LARGE_INTEGER g_qpf;
extern SRWLOCK g_cfgLock;            // exclusive: reload/hotkeys; shared: readers off the render thread
extern const GUID kGuidOurs;         // marks textures we created

// Release on the render thread later, never inside D3D's own object teardown.
void DeferRelease(IUnknown *p);

class RefObj : public IUnknown {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **pp) override
    {
        if (!pp) return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown))) {
            *pp = static_cast<IUnknown *>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    LONG RefCount() const { return refs_; }
protected:
    virtual ~RefObj() = default;
private:
    volatile LONG refs_ = 1;
};

struct Plan {
    UINT outW = 0, outH = 0;
    double scaleX = 1, scaleY = 1;   // output / input (the same for any part of the texture)
    int xform = kRaw;
    DXGI_FORMAT readFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT proxyFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT uavFmt = DXGI_FORMAT_UNKNOWN;
};

class Stream;   // temporal.cpp

// Where a stream's picture is: the content rectangle in the source texture (sx, sy, cw x ch) and
// in the proxy (ox, oy, outW x outH). The whole texture unless the game renders into part of it.
struct LinkGeo {
    UINT sx = 0, sy = 0, cw = 0, ch = 0;
    UINT ox = 0, oy = 0, outW = 0, outH = 0;
    bool full = true;
};

// A texture's slice range bound to a temporal history. Owns one reference to the stream.
struct StreamLink {
    UINT first = 0, count = 0;
    Stream *stream = nullptr;
    LinkGeo geo;              // the stream's content rectangle in this texture
    LONG geoGen = -1;         // ContentProbe::gen it was taken from
    int pool = -1;            // eye pool (where the compositor draws it), -1 = none known
    LONG freedSeen = 0;       // g_streamsFreed when this range last tried for a history
    bool written = false;     // the proxy slices hold temporal output at least once
    ID3D11Buffer *linkBuf = nullptr;               // GPU: which frame this proxy range shows
    ID3D11UnorderedAccessView *linkUAV = nullptr;
    LONGLONG spatialQpc = 0;  // dedupe when this range falls back to the spatial path
    LONGLONG retryQpc = 0;    // last attempt to get a stream for a fallback range
    LONG outGen = -1;         // g_outGen when the proxy range was last written (settings change -> repaint)
};

// Which part of a texture the game renders into. SteamVR keeps an app's larger eye textures after
// the resolution is lowered, and the game then renders into a corner of them; a slider drag can
// leave one eye with textures of several sizes holding the same picture. Found by watching which
// pixels change (FP pass, temporal.hlsl): one sample per 8x8 block is compared with the last one
// seen, and the changed samples' bounding box is read back every probeWindowMs.
// Lives in a list on the render thread (guarded by g_workLock); its texture's TexState holds a
// reference and marks it dead when the texture goes.
class ContentProbe final : public RefObj {
public:
    ContentProbe();
    ID3D11Device *dev = nullptr;              // key only
    UINT texW = 0, texH = 0, slices = 0;
    Ref<ID3D11Buffer> mem, box, staging;
    Ref<ID3D11UnorderedAccessView> memUAV, boxUAV;
    uint32_t primed = 0;                      // slices whose block memory holds samples
    volatile LONG dead = 0;
    bool pending = false;                     // a copy of the box waits in staging
    LONGLONG windowSlot = -1;                 // windows end together for every texture (now / window length)
    struct Box { UINT x0, y0, x1, y1; };      // pixels, exclusive; x1 == 0: nothing changed
    Box ring[8] = {};
    int ringN = 0, ringHead = 0, active = 0;  // windows kept, next slot, windows with changes so far
    Box cand = {};
    int candN = 0;
    Box newest = {};                          // the latest window with changes, and when it ended
    LONGLONG newestQpc = 0;
    // the eye pool the texture was last drawn into (NotePool): a pool's textures hold the same
    // picture, so they take a new rectangle together (no window where the eye is on two histories)
    int pool = -1;
    uint32_t poolEpoch = 0;
    LONGLONG drawQpc = 0;
    // accepted content rectangle (the whole texture until something else is established)
    UINT rx = 0, ry = 0, rw = 0, rh = 0;
    bool sub = false;                         // rx..rh is less than the whole texture
    LONG gen = 0;                             // bumped when rx..rh change
    LONGLONG acceptQpc = 0;                   // when rx..rh were accepted (0: never, the default)
protected:
    ~ContentProbe() override;
};

// Spatial path: which content a proxy range shows, kept on the GPU (see SDECIDE in temporal.hlsl).
struct ContentGate {
    ID3D11Buffer *buf = nullptr;
    ID3D11UnorderedAccessView *uav = nullptr;
    LONG outGen = -1;         // g_outGen when last written
};

class TexState final : public RefObj {
public:
    TexState();
    LONG gen = 0;
    uint64_t serial = 0;      // unique per TexState, never reused (unlike addresses)
    bool failed = false;
    D3D11_TEXTURE2D_DESC src = {};
    Plan plan;
    Ref<ID3D11Texture2D> proxy;
    Ref<ID3D11UnorderedAccessView> proxyUAV;
    LONGLONG lastQpc = 0;     // spatial path dedupe
    uint64_t upscales = 0;
    StreamLink links[2];
    int nlinks = 0;
    ContentGate gates[3];     // spatial path: [0] the whole texture, [1 + i] links[i]'s slices
    Ref<ContentProbe> probe;  // created on first use
    struct Area { UINT x = 0, y = 0, w = 0, h = 0; bool valid = false; };
    Area area[2];             // spatial path: where the area is in each of (up to) two slices, in the picture
    // [upscale] fxaa (EnsureFxaa): before the upscale, the source after FXAA, which the upscale reads
    // instead; after it, what the upscale writes, which FXAA then writes into the proxy
    Ref<ID3D11Texture2D> fx;
    Ref<ID3D11ShaderResourceView> fxSRV;
    Ref<ID3D11UnorderedAccessView> fxUAV;
    int fxMode = 0;           // what fx is for (kFxaaBefore / kFxaaAfter; 0: none)
    int fxFailed = 0;         // the mode whose texture could not be made (not tried again)
    Ref<ID3D11ShaderResourceView> proxyRaw;   // [temporal] depthWarp: the proxy read as its UAV writes it (all slices)
protected:
    ~TexState() override;
};

// The temporal passes of one view, recorded once into a command list and replayed for every run
// after (temporal.cpp: StreamListReady), with what they were recorded for: the stream (by id, never
// reused) and the views the passes bind (held, so their addresses cannot be reused either), the
// texture's size, and which passes and shader variants were recorded (shape).
struct RecordedRun {
    Ref<ID3D11CommandList> list;
    int streamId = 0;
    Ref<ID3D11ShaderResourceView> src;
    Ref<ID3D11UnorderedAccessView> proxy, probeMem, probeBox, link, fxUAV;
    Ref<ID3D11ShaderResourceView> fxSRV;
    Ref<ID3D11UnorderedAccessView> warpOut;   // [temporal] depthWarp: the stream's warped picture
    Ref<ID3D11ShaderResourceView> proxyRaw;
    UINT tw = 0, th = 0, n = 0;
    uint32_t shape = 0;
    LONG debugGen = 0;        // g_debugGen when it was recorded (the test hooks swap shaders and views)
};

class ViewEntry final : public RefObj {
public:
    ViewEntry();
    LONG gen = 0;
    int ctlToken = -1;                       // row in the app's texture list
    UINT first = 0, count = 1;               // slices the compositor's view covers
    Ref<TexState> tex;
    Ref<ID3D11ShaderResourceView> srcRead;   // all slices of the source, typed for reading
    Ref<ID3D11ShaderResourceView> proxySRV;  // same desc as the compositor's view, on the proxy
    Ref<ID3D11ShaderResourceView> warpSRV;   // [temporal] depthWarp: the same desc on the stream's warped picture ...
    ID3D11Texture2D *warpFor = nullptr;      // ... that one (key only)
    RecordedRun rec;                         // render thread only (g_workLock)
protected:
    ~ViewEntry() override;
};

// GPU time of one batch of upscale work (the app's GPU figure): a disjoint query and two
// timestamps. The temporal runs in the batch take their per-pass timestamps inside it.
struct QuerySet {
    Ref<ID3D11Query> dj, t0, t1;
    bool busy = false;
    uint32_t serial = 0;      // bumped for every batch it times (PassQueries refer to it)
};

// Per-pass timestamps of one temporal run, inside its batch's disjoint query, and a copy of the
// run's decision (Ctrl: first, new frame, ...) to tell a new frame's update from a check of a frame
// already processed (the compositor draws each texture of the app's swapchain every frame).
constexpr int kTPasses = 9;
struct PassQueries {
    Ref<ID3D11Query> t[kTPasses + 1];
    Ref<ID3D11Query> tw[2];   // [temporal] depthWarp: round WPLAN and WARP, when the run warped (warp)
    bool warp = false;
    Ref<ID3D11Buffer> ctrl;   // staging
    bool busy = false;
    int batch = -1;           // the QuerySet (index in DevState::q) of the batch the run was in
    uint32_t batchSerial = 0;
    bool batchRead = false;   // that batch's disjoint query has been read:
    UINT64 freq = 0;          // its timestamp frequency, 0 if the clock was disjoint
};

struct DevState {
    Ref<ID3D11Device> dev;
    Ref<ID3D11ComputeShader> cs[SH_COUNT];
    Ref<ID3D11Buffer> cb;          // spatial-path parameters
    Ref<ID3D11Buffer> tcb;         // temporal-path parameters
    // Recording the temporal passes into command lists: the deferred context they are recorded on,
    // and the parameters the lists read (updated before each replay). Made on first use.
    Ref<ID3D11DeviceContext> rec;
    Ref<ID3D11Buffer> tcbRec;
    bool recFailed = false;        // not available on this device: passes issued call by call
    uint32_t batchSeq = 0;         // batches of work on the immediate context (a sample is timed)
    Ref<ID3D11SamplerState> samp;  // linear clamp
    QuerySet q[8];
    double gpuMsSum = 0, gpuMsMax = 0;
    int gpuSamples = 0;
    double gpuEma = -1;            // for the app's status (not reset by the stats line)
    DWORD gpuEmaTick = 0;
    PassQueries pq[8];
    LONGLONG passTimedQpc = 0;     // when a run's passes were last timed (at most 20 runs a second are)
    uint32_t passPick = 0;         // ... which of a timed batch's runs is timed: each in turn (RunJobs)
    bool passWant = false;         // ... the run being issued is that one
    int activeBatch = -1;          // the QuerySet timing the batch being recorded now (-1: none)
    // content check of the spatial path: fingerprint and the indirect args it leaves (used at once)
    Ref<ID3D11Buffer> gateFp, gateArgs;
    Ref<ID3D11UnorderedAccessView> gateFpUAV, gateArgsUAV;
    double passMs[kTPasses] = {};    // sums over new frames' updates since the last stats line / debug read
    int passRuns = 0;                // those updates
    double checkMs = 0;              // runs that found a frame already processed: their whole time
    int checkRuns = 0;
    double warpMs = 0;               // [temporal] depthWarp: WPLAN and WARP of the timed runs that warped
    int warpRuns = 0;
    // [temporal] poseSource read on the GPU (POSE in temporal.hlsl; made on first use): a copy of SteamVR's table of frames,
    // a run's parameters as the CPU made them and as POSE makes them (raw), the constant buffer the passes then read when
    // they are issued one by one (replayed: the command lists' own), and POSE's counts for the log (read back now and then)
    Ref<ID3D11Buffer> poseTable, poseIn, poseImg, poseCb, poseStats, poseStatsStaging;
    Ref<ID3D11ShaderResourceView> poseTableSRV, poseInSRV;
    Ref<ID3D11UnorderedAccessView> poseImgUAV, poseStatsUAV;
    bool poseOk = false, poseFailed = false, poseStatsPending = false;
    bool poseTableCopied = false;  // ... in the batch of work being issued (RunJobs: one copy serves all its runs)
    // ... this device's counts as last read (each device's buffer counts from zero: what changed is taken against its own),
    // and whether they said the table was read right lately, in which of the reader's terms (CompositorGpuEpoch)
    uint32_t poseStatsPrev[44] = {};
    bool poseTableOk = false;
    LONG poseTableOkEpoch = 0;
    bool ok = false;
    struct FmtOk { DXGI_FORMAT f; bool ok; };
    std::vector<FmtOk> uavFmts;
};

bool UavStoreSupported(DevState *ds, DXGI_FORMAT f);
// [upscale] fxaa: makes (or drops) ts's FXAA texture for this mode. Returns the mode FXAA runs in for
// the texture: mode, or kFxaaOff if it is off or its texture could not be made.
int EnsureFxaa(DevState *ds, TexState *ts, int mode);

// Sets compute SRV slots 0..7 and UAV slots 0..7 (unlisted slots become null). The UAVs are set
// first, so a texture written by the previous pass can be bound for reading by this one.
void BindCS(ID3D11DeviceContext *ctx, std::initializer_list<ID3D11ShaderResourceView *> srvs,
            std::initializer_list<ID3D11UnorderedAccessView *> uavs);
void SetCS(ID3D11DeviceContext *ctx, ID3D11ComputeShader *shader);
void SetCSConstants(ID3D11DeviceContext *ctx, ID3D11Buffer *cb);   // slot 0
// The compute bindings our passes last made on one context, so that BindCS, SetCS and
// SetCSConstants skip what is bound already (consecutive passes share many views, and every one of
// these calls costs SteamVR's thread CPU time). Active for its scope (a nested scope saves and
// restores the outer one); used under g_workLock. cleared: the context's compute stage is known to
// be empty (a deferred context that was just reset); otherwise the first binding of each is made in full.
struct CsCache {
    ID3D11DeviceContext *ctx = nullptr;
    ID3D11ComputeShader *shader = nullptr;
    ID3D11Buffer *cb = nullptr;
    ID3D11ShaderResourceView *srv[kCsSrvSlots] = {};
    ID3D11UnorderedAccessView *uav[kCsUavSlots] = {};
    UINT nsrv = 0, nuav = 0;   // slots that may hold something other than null
};
void CsCacheBegin(ID3D11DeviceContext *ctx, bool cleared, CsCache &outer);   // outer: saved, for CsCacheEnd
void CsCacheEnd(const CsCache &outer);
class CsCacheScope {
public:
    CsCacheScope(ID3D11DeviceContext *ctx, bool cleared);
    ~CsCacheScope();
    CsCacheScope(const CsCacheScope &) = delete;
    CsCacheScope &operator=(const CsCacheScope &) = delete;
private:
    CsCache saved_;
};

// ---- temporal.cpp ---------------------------------------------------------------------------

struct TParams {   // cbuffer TParams in temporal.hlsl
    uint32_t size01[4];
    uint32_t size23[4];
    uint32_t size4out[4];
    float scaleInfo[4];
    uint32_t rcasCon[4];
    float tune0[4];
    float tune1[4];
    uint32_t misc[4];
    float debugFlow[4];
    float tune2[4];
    uint32_t region[4];      // output region with history: x0, y0, w, h
    uint32_t lkCells[4];     // L3 cells: first x, y, count x, y (strided)
    uint32_t refCells[4];    // L2 cells: first x, y, count x, y
    uint32_t searchBox[4];   // L4 pixels: x0, y0, w, h
    uint32_t strides[4];     // LK cell step, global-fit step (in LK cells), 0, 0
    uint32_t srcRect[4];     // content origin in the source x, y | source texture w, h
    uint32_t dstRect[4];     // content origin in the proxy x, y | proxy w, h
    uint32_t marks[4];       // gaze ring x, y | calibration cross x, y (content output px; ~0u = none)
    float tune3[4];          // localCheck (bits), localAgree (input px), localAperture, 0
    uint32_t work[4];        // L4 pixels the pyramid is built over (x0, y0, x1, y1): the region and a margin
    uint32_t sharp[4];       // the sharpening area: w, h (centred on the region, at least its size), 0, 0
    float poseInfo[4];       // the head model: [0] 1 = the head's turn since the last frame is known (poseR0/1);
                             // [temporal] frames: [1] the depth scale (alpha = scale / m), [2] frames kept, [3] how far
                             // (input px) the oldest kept frame's picture may lie from where the poses put it (framesFit)
    float poseR0[12];        // slice 0's turn: rows (xyz) of the rotation from this frame's view directions to the last's;
                             // w (frames only, else 0): the eye's movement since then over the depth scale
    float poseR1[12];        // slice 1's
    float proj0[4];          // slice 0's projection (tangents l, r, raw top, raw bottom, as SteamVR reports them)
    float proj1[4];          // slice 1's
    float eyePose0[12];      // frames: slice 0's eye in the tracking space for the frame being processed (rows: world
    float eyePose1[12];      // from eye, the position in w); slice 1's
    // [temporal] depthWarp (see temporal.hlsl)
    float warpInfo[4];       // warpMin, warpMax (output px), 0, depthScale
    uint32_t warpFlags[4];   // [0]: 1 << z slice z's movement given (warpDelta); [1..3] 0
    float warpDelta[8];      // per slice: the eye's movement since the game rendered the frame on show (that frame's eye space,
                             // m), and the inverse depth (1/m) SteamVR's own warp puts every point at (0: far)
    float warpStep[8];       // per slice: the eye's movement from the frame before to this one (in the frame before's eye space)
                             // over depthScale, as PoseR*.w has it with frames, and 1 if known (WMASK; 0: not known)
    // [temporal] poseSource read on the GPU (POSE in temporal.hlsl, which reads these as raw bytes; zero otherwise): what the
    // CPU read at the draw besides SteamVR's table of frames
    float compCur[12];       // g_matCurrent0: world from the eye SteamVR warps to (rows of 4, the position in the fourth)
    uint32_t compInfo[4];    // [0] flags (CI_* in temporal.cpp), [1] g_nTargetVsyncId, [2] g_nSceneTextureIndexFallback, [3] the
                             // pixel-shader slots the run's texture is bound at (bits 0..2)
    float compPlane[4];      // the inverse depth (1/m) SteamVR's warp puts every point at, depthScale (m), the eye, 0
};
static_assert(sizeof(TParams) == 752, "cbuffer layout must match temporal.hlsl");
// (POSE's byte offsets: TPO_* in temporal.hlsl)
static_assert(offsetof(TParams, poseInfo) == 336 && offsetof(TParams, poseR0) == 352 && offsetof(TParams, poseR1) == 400 &&
              offsetof(TParams, proj0) == 448 && offsetof(TParams, eyePose0) == 480 && offsetof(TParams, warpFlags) == 592 &&
              offsetof(TParams, warpDelta) == 608 && offsetof(TParams, warpStep) == 640 && offsetof(TParams, compCur) == 672 &&
              offsetof(TParams, compInfo) == 720 && offsetof(TParams, compPlane) == 736, "must match TPO_* in temporal.hlsl");

class ContentProbe;
// One temporal run: its parameters and what it binds, worked out on the CPU (PrepareStream), then
// issued call by call or by replaying the view's recorded command list (RunStream).
struct StreamRun {
    StreamLink *link = nullptr;
    ViewEntry *ve = nullptr;
    ContentProbe *probe = nullptr;
    uint32_t sliceMask = 0;
    UINT tw = 0, th = 0, n = 0;
    uint32_t shape = 0;        // which passes and shader variants it issues (SHAPE_* in temporal.cpp)
    TParams p;
    uint32_t warpArgs[6] = {}; // [temporal] depthWarp: WPLAN's and WARP's dispatch (zero: this refresh isn't warped)
    bool gpuPose = false;      // [temporal] poseSource: SteamVR's table of frames is read on the GPU before the passes (POSE)
    uint32_t fpArgs[3] = {};   // [temporal] shownOnly: FP's dispatch size (SHAPE_FPI: POSE zeroes it for a texture not shown)
};

// Identifies where a draw renders to (render target description + viewport). Used only to
// decide whether a new texture continues an existing eye history; robust to swap-chain rotation.
struct OutSig {
    UINT rtW = 0, rtH = 0;
    DXGI_FORMAT rtFmt = DXGI_FORMAT_UNKNOWN;
    int vx = 0, vy = 0, vw = 0, vh = 0;
    bool valid = false;
    bool operator==(const OutSig &o) const
    {
        return valid && o.valid && rtW == o.rtW && rtH == o.rtH && rtFmt == o.rtFmt && vx == o.vx && vy == o.vy &&
               vw == o.vw && vh == o.vh;
    }
};

OutSig CaptureOutSig(ID3D11DeviceContext *ctx);
StreamLink *FindLink(TexState *ts, UINT first, UINT count);
// Finds or creates the link (and history) for this view's slices. Returns nullptr if no link
// could be made; a link whose stream is null means "spatial path for this slice range".
StreamLink *ResolveStream(DevState *ds, ID3D11DeviceContext *ctx, ViewEntry *ve, LONGLONG now);
void ReleaseLink(StreamLink &l);
bool StreamWantsRun(StreamLink *link, TexState *ts, LONGLONG now, LONGLONG dedupeTicks);
void StreamTouch(StreamLink *link, TexState *ts, LONGLONG now);
struct CompPose;
// cp: what the compositor's shader read at the draw this run is for ([temporal] poseSource; null: nothing); warp: the
// refresh it is for is warped ([temporal] depthWarp, StreamWarpPlan): its draws in the headset sample the stream's warped
// picture, which the run then makes; slots: the pixel-shader slots its texture is bound at in the headset (bits; 0 not known)
void PrepareStream(DevState *ds, StreamLink *link, ViewEntry *ve, LONGLONG now, StreamRun &r, const CompPose *cp, bool warp,
                   uint32_t slots);
// [temporal] depthWarp: whether the refresh drawn now shows link's texture warped in the headset, planned at its first
// draw in the headset (where cp, the compositor's poses for it, was read) and kept for its other draws; and the view such
// a draw then samples (nullptr: the proxy's). Caller holds g_workLock.
bool StreamWarpPlan(DevState *ds, StreamLink *link, TexState *ts, LONGLONG now, const CompPose *cp);
ID3D11ShaderResourceView *StreamWarpView(DevState *ds, StreamLink *link, ViewEntry *ve);
bool StreamWarpReady(const StreamLink *link, LONGLONG now);   // its warp was issued within the refresh drawn now
// True if r can be replayed from its view's command list: recorded now if it has none for r's
// stream, views and shape. False when command lists are not available (then issue it call by call).
bool StreamListReady(DevState *ds, StreamRun &r);
// replay: from the command list (the context's state is left as it was); otherwise call by call,
// on the context's compute stage as saved by the caller.
void RunStream(ID3D11DeviceContext *ctx, DevState *ds, StreamRun &r, bool replay, LONGLONG now);
void ReleaseStreamRef(Stream *s);
void TemporalSweep();
void TemporalResetAll(const char *why);
// Per-pass GPU times of the temporal runs (always collected when gpuTiming is on): names of the
// timed pass groups, and collection of finished query sets into ds->passMs once their batch's
// disjoint query was read (wait = block until every pending set is readable; tests only).
// PollQueries reads the batch queries (wait likewise).
void PollQueries(DevState *ds, ID3D11DeviceContext *ctx, bool wait = false);
extern const char *const kTPassNames[kTPasses];
extern const UINT kTParamsBytes;   // size of the temporal passes' constant buffer
// Set when replayed command lists turned out not to run on the GPU (TemporalPollCounters): every
// run is issued call by call from then on.
extern volatile LONG g_listsOff;
// Bumped by every settings change: proxies are repainted even if their source did not change.
extern volatile LONG g_outGen;
// Test hooks (never used in normal operation). VrUpscaleDebugShader replaces a compute shader with bytecode
// the harness compiled (a variant of a pass that is not in the DLL: an oracle, an experiment);
// VrUpscaleDebugExtra gives REFINE and ACCUM one more view to read, at t7. Each bumps g_debugGen, which
// recorded command lists are checked against.
extern volatile LONG g_debugGen;
extern ID3D11ShaderResourceView *g_debugExtra;
bool CreateGateResources(DevState *ds);
bool EnsureGate(DevState *ds, ContentGate &g);
void ReleaseGate(ContentGate &g);
// Fingerprints the source slices and compares them with what the gate's proxy shows. Leaves the
// indirect args (2 entries of gx, gy, gz, one of gx2, gy2, gz and one of gx3, gy3, gz; zeros when
// unchanged) in ds->gateArgs. Binds the temporal constant buffer. False: could not run (dispatch
// directly instead).
bool RunContentGate(ID3D11DeviceContext *ctx, DevState *ds, TexState *ts, ID3D11ShaderResourceView *src, UINT first,
                    UINT count, int xform, ContentGate &g, bool force, UINT gx, UINT gy, UINT gz, UINT gx2, UINT gy2,
                    UINT gx3, UINT gy3);
// The spatial path's area (FSR 1 inside, a cheap upscale outside): the size and placement rules of
// a stream's region (temporal.cpp's PlanRegion / PlaceRegion), for the slices first.. of a texture
// in its picture. side: the eye when the texture is not an array of both (-1 unknown). Fills the
// gaze markers as well. False: no area (it is everything, or more than two slices).
struct SpatialArea {
    UINT band = 0;
    UINT content[4] = {};               // the picture in the proxy: x0, y0, x1, y1
    UINT region[2][4] = {};             // per slice: x, y, w, h (proxy px)
    UINT sharp[2][4] = {};              // per slice: the sharpening area, centred on the region (holds it)
    bool sharpBeyond = false;           // ... which reaches past the region
    uint32_t marks[2][4] = { { ~0u, ~0u, ~0u, ~0u }, { ~0u, ~0u, ~0u, ~0u } };
};
// What the spatial path writes of a texture's proxy (output px: x, y, w, h): the game's picture
// and a band around it when it renders into part of the texture, else all of it (also for a few
// seconds after the app's notice of a resolution change, while the picture may grow).
void SpatialSpan(const TexState *ts, LONGLONG now, uint32_t span[4]);
bool PlaceSpatialArea(TexState *ts, UINT first, UINT count, int side, SpatialArea &a);

// Content rectangles: reads finished observation windows and starts new ones (render tick).
void PollProbes(ID3D11DeviceContext *ctx, ID3D11Device *dev);
// The vrupscale app changed the game's render resolution (SteamVR's resolution) just now: for a few
// seconds, observation windows are short and only the latest ones count, so the new picture size
// is found within a fraction of a second instead of seconds. Caller holds g_workLock.
void ContentHint(const char *who);
// The texture's content rectangle as the temporal path uses it (whole texture if unknown).
LinkGeo ContentGeo(const TexState *ts);
// Eye pools: textures the compositor draws into the same eye viewport. Called at each draw with
// what it renders to; returns the pool (-1 when the viewport does not identify an eye).
int NotePool(const OutSig &sig, TexState *ts, StreamLink *link, LONGLONG now);
// True if the textures of link's eye pool are not all on one history right now: then every one
// of them is upscaled spatially, so the eye does not alternate between temporal and spatial.
bool PoolMixed(const StreamLink *link, const TexState *ts, LONGLONG now);
// Eye textures in the app's list: is ts one of a pool of at least two similar textures?
bool PoolEyeTexture(int pool, const TexState *ts, LONGLONG now);
void PoolStatus(int *pools, int *mixed);   // for the app: eye pools seen lately, and how many are mixed
// Was another upscaled texture (not notSerial) of this kind drawn into that eye viewport in the last
// second, and after since?
bool PoolHasUpscaledLike(const OutSig &sig, DXGI_FORMAT fmt, UINT w, UINT h, LONGLONG now, uint64_t notSerial, LONGLONG since);
void StreamPause(StreamLink *link);       // link's eye is on the spatial path for now
void PollPassQueries(DevState *ds, ID3D11DeviceContext *ctx, bool wait);
void TemporalLogStats(ID3D11DeviceContext *ctx, ID3D11Device *dev, double seconds);
void TemporalPollCounters(ID3D11DeviceContext *ctx, ID3D11Device *dev);   // every ~0.5 s from the render tick
void TemporalPollPoses(DevState *ds, ID3D11DeviceContext *ctx);           // ... and POSE's counts (to CompositorNoteGpu)
struct StreamDesc { uint32_t id, w, h, outW, outH, textures; uint64_t runs; };
int TemporalDescribe(StreamDesc *out, int max);

// ---- upscaler.cpp ---------------------------------------------------------------------------
// Installs a new configuration: live values take effect at once; anything that changes which
// textures are upscaled or how large (factor, size rules) re-plans them.
void ApplyConfig(const Config &nc, const char *source);

// Eye tracking (gaze.cpp). side: 0 left eye, 1 right, -1 not known. Points are in the eye's
// picture, 0..1 from the top left.
void GazeTick();                                     // render thread: new samples, calibration
bool GazeStartCalibration(const char *by);           // false (and a message in the status) if it can't run
bool GazePoint(int side, float *u, float *v);        // calibrated gaze; false = no live tracking
void GazeTarget(int side, float *u, float *v);       // straight ahead (the calibration cross)
bool GazeCalibrating();
bool GazeShowRing();                                 // draw the gaze ring (Show gaze, or just calibrated)
void GazeFillStatus(VuGazeInfo &g);
void GazeShutdown();
float GpuMsRecent();                 // recent GPU ms per batch of upscale work, < 0 if not measured
extern volatile LONG g_jobBatches;   // batches of upscale work issued on an immediate context (timed ones)
void ControlTickFromWorker();        // the app channel when the render thread is not ticking

// ---- capture.cpp (pictures of what the user sees, for the app's translation) ----------------
// Called for every draw that samples an upscaled eye texture, after that draw's upscale work has
// been issued or queued, on the context the draw is on (a copy on a deferred context runs when its
// command list does). side: QJob::side; entry: the slot of SteamVR's table of frames the texture is
// bound at for the shader (the frame it holds), -1 not known. Caller holds g_workLock.
void CaptureAtDraw(ID3D11DeviceContext *ctx, TexState *ts, int side, LONGLONG now, int entry);
// render tick (ctx: the immediate context): a capture that got one eye only goes out; a capture whose
// poses are read back from the GPU goes out once they are; cleanup when off
void CaptureTick(ID3D11DeviceContext *ctx, LONGLONG now);

// ---- compositor.cpp (the compositor's own record of each frame it shows: [temporal] poseSource) -------------------
// What SteamVR's distortion shader reads at an eye draw: the frame it shows, the pose and projection the game rendered it
// with, the pose it warps to; and (StreamNoteCompPose) the frame before it in this eye.
struct CompPose {
    bool valid = false;
    uint32_t frameId = 0;
    int eye = -1;                 // g_nEye
    int entry = -1;               // which of the shader's table entries (g_SceneTextureData)
    bool rotationOnly = true;     // g_bSceneRotationOnlyReprojection; else it reprojects at NDC z reprojectZ
    float reprojectZ = 0;
    bool planeKnown = false;      // the inverse depth (1/m, along the display's axis) SteamVR's warp puts every point at:
    float planeW = 0;             // ~0 turning only (far); from cb1's g_matInvFoveProj and the z it uses
    bool planeCb1 = false;        // cb1 read (from its writes, or back from the GPU): planeCoef holds g_matInvFoveProj's
    float planeCoef[4] = {};      // [10] [11] [14] [15], which take an NDC z to the plane's depth (again at a late latch)
    bool planeAsked = false;      // cb1 is written by nothing the hooks see and its read back from the GPU is under way
    float render[12] = {};        // world from the rendered eye (rows of 4, the position in the fourth place): matRendered0
    float current[12] = {};       // world from the eye it warps to: g_matCurrent0
    float proj[4] = {};           // tangents l, r, raw top, raw bottom (from matProj), as SteamVR reports them
    bool prevValid = false;       // the newest older frame this stream's draws of this eye showed
    uint32_t prevId = 0;
    float prev[12] = {};
    // SteamVR's table of frames (cb2) copied from a buffer nothing is seen writing (the headset, 2026-12-03): not read here
    // (valid stays false), but on the GPU before the run's passes (POSE, CompositorGpuTable). Then everything above but the
    // table's part is filled (eye, current, the plane), and what the shader picks its entry by:
    bool gpuTable = false;
    uint32_t target = 0, fallback = 0;   // g_nTargetVsyncId, g_nSceneTextureIndexFallback
    // Late latching. SteamVR records its frame into a command list and may write cb3 (g_matCurrent0, the target vsync, the
    // fallback) once more before it executes the list: the headset's pose latched late. What the draw will be executed
    // with is then not what was read at its recording. So the draw notes where cb3's bytes are written on the CPU (the
    // buffer itself, or the one it is copied from on the GPU; a key only), where in it, and that buffer's writes so far;
    // and a run takes cb3 again when its command list is executed, if it was written since (CompositorLatch). For that, the
    // CPU's table is kept whole: every entry's part for this eye as read and checked at the draw, and the index, so that
    // the entry the shader shows can be taken again with the latched target and fallback.
    struct Cand {
        bool ok = false;              // matRendered0 rigid with its inverse, matProj an OpenVR projection that is the app's
        uint32_t frameId = 0, predicted = 0;   // nFrameId, nPredictedVsyncId
        float render[12] = {};
        float proj[4] = {};
    } cand[3];
    uint32_t index = 0;               // g_nSceneTextureIndex (the CPU's table)
    const void *cb3Src = nullptr;
    uint32_t cb3Off = 0, cb3Seq = 0;
    bool recorded = false;            // the draw was recorded on a deferred context: its command list is executed later
    bool latched = false;             // CompositorLatch took cb3 as written after the recording
};
bool CompositorReaderWanted();    // the settings want it (headModel=pose, poseSource not app)
// At an eye draw (side: its viewport's eye, -1 not known; ctx1: the same context's ID3D11DeviceContext1, may be null).
// False when nothing was read here; out.gpuTable then says the table is to be read on the GPU.
bool CompositorPoseAtDraw(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, int side, CompPose &out);
// The buffer SteamVR copies its table of frames from, and where in it the table starts (held: *src is AddRef'd); false if
// there is none on this device
bool CompositorGpuTable(ID3D11Device *dev, ID3D11Buffer **src, UINT *off);
// Translation's captures where the table is read on the GPU (the draw's CompPose::gpuTable): the draw's own cb2 and cb3 as
// its shader reads them, copied on ctx into dst (cb2 at 0, cb3 at kCapCb3At; dst at least kCapTableBytes): recorded into
// the draw's command list where it is one, so done when the draw is. Only reading: copies of SteamVR's buffers into ours.
// False if they aren't bound as the reader knows them.
constexpr UINT kCapCb3At = 2816, kCapTableBytes = 3216;
bool CompositorCopyDrawTable(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, ID3D11Buffer *dst);
// ... and what such a copy says, read back: the frame of entry `entry` (the slot of the texture the picture was taken of;
// < 0: the entry the shader shows, the index or cb3's fallback) and the pose of eye `eye` it was rendered with, checked
// as at a draw (rigid, its inverse, an OpenVR projection that is the app's, the eye it is turned to within 25 cm)
bool CompositorTableEntry(const uint8_t *bytes, int entry, int eye, uint32_t *frameId, float pose[12]);
// When the command list a draw was recorded into is executed (the runs' work, on the immediate context right before it): cb3
// as it is then, if it was written on the immediate context since the draw was recorded (late latching; see CompPose).
// Changes cp's current, target, fallback and reprojectZ, and with the CPU's table the entry taken (frame, render pose,
// projection: the caller notes the frame again, StreamNoteCompPose). True if cp changed.
bool CompositorLatch(CompPose &cp);
bool CompositorLatchSeen();       // cb3 was latched late lately: what a draw reads of it at its recording isn't final
// POSE's counts of one device (cumulative from zero as its buffer was made; PStats in temporal.hlsl: 40 words) against that
// device's last read (prev, updated): what changed goes into the log's sums. True if they say the table was read right
// lately (a warp can be planned on it: temporal.cpp's PoseTableOk).
bool CompositorNoteGpu(const uint32_t *stats, uint32_t *prev);
// [temporal] shownOnly's verdict in the log: a stream's DECIDE held a new frame until its wait ran out (TF_HOLD: a frame in
// a texture SteamVR doesn't show for three runs and more, or a table and slots that aren't what they are taken for)
void CompositorNoteHoldRanOut();
LONG CompositorGpuEpoch();        // moves on whenever the reader lets go of everything (a device's verdict from before is void)
// temporal.cpp: an eye draw of link's stream whose table is read on the GPU (as StreamNoteCompPose; clears cp.gpuTable when
// it is the draw's other texture)
void StreamNoteGpuTable(StreamLink *link, CompPose &cp, LONGLONG now);
void CompositorNoteNewFrame();    // (for the stats line)
// (a run's poses came from: 0 nowhere, 1 the app, 2 the compositor; eye: the run is of an eye's stream)
void CompositorNoteRun(int src, bool switched, bool eye);
// The compositor's own poses have served every eye's run lately (posed from the compositor within 1.5 s, nothing posed
// from the app or without poses for 2 s): the app need not ask SteamVR for its records (control.cpp: VuPoseShare::paused)
bool CompositorPosesServe(LONGLONG now);
void CompositorTick();            // render thread: the settings (watching on / off)
// render tick (ctx: the immediate context): cb1 read back from the GPU where no hooked call writes it (a copy into a staging
// buffer of ours, read a refresh or two later without waiting), for the plane SteamVR's warp uses
void CompositorCb1Tick(ID3D11DeviceContext *ctx, LONGLONG now);
void CompositorLogStats(double seconds);
// temporal.cpp: cp's frame into link's stream's record of its eyes' frames; fills cp.prev* (the frame before it)
void StreamNoteCompPose(StreamLink *link, CompPose &cp, LONGLONG now);
// temporal.cpp: a run at a draw that doesn't tell the eye (SteamVR's VR View) waits for the eye's own draw, where the
// compositor's record is read: while the stream's eye draws are read (one read within 250 ms) and its proxy has a picture
bool StreamCompWaits(StreamLink *link, LONGLONG now);
void CompositorNoteWait();        // (for the stats line: a run put off so)

// ---- control.cpp (channel to the vrupscale app) -------------------------------------------
void ControlPublishCapture(const VuCapture &c);
uint32_t ControlCaptureAck();
bool ControlPoseTurn(int eye, float r[9]);   // [temporal] headModel=pose: an eye's turn between the last two game frames
bool ControlPoseFrame(int eye, float rel[12], float pose[12]);   // [temporal] frames: with its movement, and its pose now
bool ControlRelayedGaze(VuGazeSample *s, int32_t *seq);   // the gaze the app hands on: VRCFaceTracking's, SteamVR's (gaze.cpp)
void ControlWantAppGaze(bool want);                       // the DLL looks for it now (the app then asks SteamVR)
void ControlInit(bool realCompositor);
void ControlTick();                  // caller holds g_workLock
void ControlNoteCommandLists();
int ControlCommandLists();
int ControlNoteTexture(const D3D11_TEXTURE2D_DESC &td, bool upscaled, UINT outW, UINT outH, const char *reason);
void ControlTouchTexture(int token);
void ControlNoteTextureUse(int token, bool eye, UINT contentW, UINT contentH, UINT contentOutW, UINT contentOutH);
// The settings file, re-read while the app writes it (see control.cpp): what was read from it last,
// every state applied since, and a changed file merged against those.
void ControlFileRead(const Config &file);
void ControlNoteState(const Config &c);
int ControlMergeFile(Config &file, const Config &cur, char *kept, size_t keptSize);

} // namespace vu
