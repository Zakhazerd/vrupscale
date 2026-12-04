// vrupscale temporal upscaler (TAAU without engine motion vectors).
//
// The compositor only ever sees colour, so motion is estimated here: a luma pyramid, a coarse
// block search at 1/16 resolution, pyramidal Lucas-Kanade down to 1/2 resolution, then a robust
// global (affine) model refined per cell, producing a flow field on a 1/4-resolution grid. Natural head micro-motion moves
// the scene by fractions of a pixel every frame; with accurate registration those offsets act as
// the sampling jitter a game would add on purpose, so successive frames fill in detail between
// the input pixels.
//
// Passes (TPASS), in dispatch order for one eye stream:
//   FP      1/64 input  sparse frame fingerprint (one sample per 8x8 block); then its last group
//                       DECIDEs: new frame? -> indirect-dispatch args for everything below
//   LUMA    input res   perceptual luma, straight to the L1 level of the pyramid
//   DOWN    L2..L4      2x2 pyramid, plus (I, dI/dx, dI/dy) packs for L1..L3
//   SEARCH  L4          integer block search (+ last frame's flow as predictor)
//   LK      L3 grid     pyramidal Lucas-Kanade L3 -> L2 -> L1 (local flow + texture strength)
//   GLOBAL  1 group     robust affine fit of the local flow (head rotation is ~affine)
//   ([temporal] frames, round GLOBAL: RINGCHK, RINGCELL before it, RING after it; see FRAMES)
//   REFINE  L2 grid     global model unless a local candidate fits clearly better; confidence
//   ACCUM   region      Lanczos reconstruction + reprojected Catmull-Rom history, YCoCg clip
//   OUT     region      RCAS (or copy) -> the compositor-visible proxy, fading to OUTER at the edge
//   OUTER   output res  outside the region: Catmull-Rom (or bilinear) from this frame alone, and
//                       RCAS over that inside the sharpening area (SHARPEN)
//   MARGIN  proxy res   outside the content rectangle (repaints only; see below)
//   COPY    L1..L4      cur pyramid -> prev pyramid
//   FXAA    texture     [upscale] fxaa: before the upscale (after FP) the source -> a copy the
//                       passes after read; after it (last) a copy of the proxy -> the proxy
// Every pass after FP is launched with DispatchIndirect; for a repeated frame (the compositor
// re-sampling the same app frame, or drawing the app's other swapchain textures) the arguments are
// zero and nothing runs. The spatial path uses FP too, deciding with SDECIDE, so it also upscales
// a texture only when its content changed. History is ping-ponged
// between two textures whose roles are tracked on the GPU, so the CPU never needs a readback.
//
// Foveation: history, accumulation and motion estimation cover only Region, a centred rectangle
// of the output (the part of the eye image seen through the sharp centre of the lens). The rest
// is upscaled spatially, which costs a fraction as much; a band inside the region's edge blends
// the two so there is no seam. Region = the whole output turns this off.
//
// Sharpening area (the Sharpness area setting): RCAS sharpens the region's output; the sharpening
// area, centred on the region and at least as large, may reach further. Then (TF_SHARPOUT) OUTER
// sharpens its spatial upscale there too, fading out across a band inside the area's edge, and
// OUT's band blends into that sharpened upscale instead of the plain one.
//
// Content rectangle: after SteamVR's resolution is lowered, the game keeps its larger eye textures
// and renders into a corner of them (the compositor samples only that part). A stream then works
// on that rectangle (SrcRect: its origin in the texture; DstRect: its origin in the proxy), so
// textures of different sizes that hold the same picture share one history. The rest of the proxy
// (MARGIN) is never sampled; it is painted spatially when the proxy is repainted (and with every
// frame for a few seconds after the app changed the game's resolution: TF_MARGIN), except for a band
// along the content's edge (Strides.z) that OUTER refreshes with every frame, in case the picture
// reaches a little further than the rectangle that was measured. FP watches the
// whole texture so the rectangle can be found (and its change noticed): each 8x8 block's sample is
// compared with the one seen last time, and the changed samples' bounding box is accumulated.
//
// Colour is processed in a perceptual space (see XFORM), exactly like the FSR 1 path.

#define TP_LUMA   0
#define TP_DOWN   2
#define TP_SEARCH 3
#define TP_LK     4
#define TP_ACCUM  5
#define TP_OUT    6
#define TP_COPY   7
#define TP_GLOBAL 8
#define TP_REFINE 9
#define TP_OUTER  10
#define TP_FP     11
#define TP_MARGIN 13
#define TP_FXAA   14
#define TP_OFSEARCH 15   // [temporal] opticalFlow=fsr3: FSR 3's block search at one level (OF* below)
#define TP_OFFILTER 16
#define TP_OFSCALE  17
#define TP_RING     18   // [temporal] frames: this frame into the ring of the last frames
#define TP_RINGCHK  19   // ... and before it: is the oldest kept frame still where the poses say?
#define TP_RINGCELL 20   // ... and the same asked of every 8 x 8 input pixels (for REFINE)
#define TP_WMAX     21   // [temporal] depthWarp: the nearest depth in each 16 x 16 input pixels (new frames)
#define TP_WPLAN    23   // ... at a refresh: the proxy's frame, the eye's movement since, warp or not
#define TP_WARP     24   // ... the proxy moved by it into the texture the compositor samples this refresh
#define TP_WMASK    25   // ... and at new frames: which of REFINE's cells move with the world
#define TP_POSE     26   // [temporal] poseSource: SteamVR's table of frames read on the GPU, into the run's parameters

#ifndef TPASS
#define TPASS TP_LUMA
#endif
#ifndef XFORM        // 0 raw (already encoded), 1 linear from an sRGB view, 2 linear HDR float
#define XFORM 0
#endif
#ifndef LEVEL        // DOWN: destination pyramid level 2..7 (LUMA writes L1; 5..7 for FSR 3's flow only);
#define LEVEL 2      // OF*: the pyramid level searched (1..7)
#endif
#ifndef OFCOPY       // COPY: 1 = levels 5..7 too (FSR 3's flow)
#define OFCOPY 0
#endif
#ifndef SHARPEN      // OUT: 1 = RCAS, 0 = plain copy; OUTER: 1 = RCAS inside the sharpening area
#define SHARPEN 1
#endif
#ifndef LOCAL        // REFINE: 1 = search local motion where the global model fails (localTrust > 0)
#define LOCAL 1
#endif
#ifndef FPMODE       // FP: what its last group decides: 1 = DECIDE (temporal), 2 = SDECIDE (spatial)
#define FPMODE 1
#endif
#ifndef FXSTAGE      // FXAA: 0 = before the upscale (the source), 1 = after it (the proxy)
#define FXSTAGE 0
#endif
#ifndef LKTILE       // LK: 1 = each level's packs through groupshared memory (cell step 1: the local search is on)
#define LKTILE 0
#endif
#ifndef SHARPHIST    // ACCUM: 1 = Lanczos-3 history resampling ([temporal] sharpHistory), 0 = Catmull-Rom (its own
#define SHARPHIST 0  // variant: the other's registers would cost the default occupancy)
#endif
#ifndef DEPTH        // GLOBAL, REFINE, ACCUM: 1 = [temporal] depth=alpha (the source's alpha is each pixel's inverse depth)
#define DEPTH 0
#endif
#ifndef HMODEL       // SEARCH, GLOBAL, REFINE, ACCUM: 1 = the head model of [temporal] headModel=turn / pose (and of depth=alpha):
#define HMODEL 0     // SteamVR's head turn (when known), then a fit that knows how a turn moves a wide picture
#endif
#ifndef FRAMES       // GLOBAL, REFINE, ACCUM (with DEPTH): 1 = [temporal] frames: the last input frames are kept (RING) with
#define FRAMES 0     // their eye poses (GLOBAL's RingAdvance), and what follows the head is put together from them in place
#endif               // of the history (ACCUM), where the poses explain where the picture is (RINGCHK, RINGCELL, REFINE)
#ifndef ORACLE       // REFINE, ACCUM, test builds only: none of these variants is in shaders.bin. The harness compiles them
#define ORACLE 0     // and hands them to the DLL (VrUpscaleDebugShader) with the scene's ground truth (Oracle, at t7), to
#endif               // measure what each part of the pipeline costs. Bits: 1 each output pixel's true motion in place of the
                     // estimated one; 2 whether its point was seen last frame, in place of the motion's confidence;
                     // 4 (ACCUM) the frame was rendered with the camera shifted by DebugFlow.xy input px (jitter), which
                     // the output is not; 8 (ACCUM) history is neither clipped to the frame's colours nor dropped for
                     // lying outside them

#define A_GPU 1
#define A_HLSL 1
#include "ffx_a.h"

cbuffer TParams : register(b0)
{
    uint4  Size01;     // L0 (input) w,h | L1 w,h
    uint4  Size23;     // L2 w,h | L3 w,h
    uint4  Size4Out;   // L4 w,h | output W,H
    float4 ScaleInfo;  // out/in x,y | in/out x,y
    uint4  RcasCon;    // FsrRcasCon()
    float4 Tune0;      // maxWeight, clipGamma, residualTol, sampleSigma
    float4 Tune1;      // minNewWeight, lkEps, searchLambda, clipReject
    uint4  Misc;       // first source slice, flags, slice count, blend band (output px, 0 = none)
    float4 DebugFlow;  // test hook: (dx, dy, enable, 0) forces a uniform flow
    float4 Tune2;      // localTrust, localGate, localRatio, sharpHistory (1 = Lanczos-3: the SHARPHIST variant of ACCUM)
    uint4  Region;     // output pixels with history: x0, y0, w, h (the rest is spatial)
    uint4  LkCells;    // L3 grid (8 px) cells with a Lucas-Kanade estimate: first x, y, count x, y
    uint4  RefCells;   // L2 grid (4 px) cells the refinement covers: first x, y, count x, y
    uint4  SearchBox;  // L4 pixels the block search covers: x0, y0, w, h
    uint4  Strides;    // LK cell step (L3 cells), global-fit step (LK cells), OUTER band around the content (proxy px), work margin (input px)
    uint4  SrcRect;    // content origin in the source texture x, y | source texture w, h
    uint4  DstRect;    // content origin in the proxy x, y | proxy w, h
    uint4  Marks;      // gaze ring x, y | calibration cross x, y (content output px; 0xffffffff = none)
    float4 Tune3;      // localCheck (bits: 1 determined, 2 neighbours, 4 last frame), localAgree (L0 px), localAperture, 0
    uint4  Work;       // L4 pixels the pyramid is built over: x0, y0, x1, y1 (the region and Strides.w around it)
    uint4  Sharp;      // the sharpening area: w, h (output px, centred on the region, at least its size), 0, 0
    float4 PoseInfo;   // HMODEL: x 1 = the head's turn since the last frame is known (from SteamVR's poses, PoseR*);
                       // FRAMES: y the depth's scale (alpha = y / distance in m), z frames kept, w how far (input px) the
                       // oldest kept frame's picture may lie from where the poses put it ([temporal] framesFit)
    float4 PoseR0[3];  // ... slice 0's: the rows of the rotation taking this frame's view directions to the last frame's;
                       // w (FRAMES, else 0): the eye's movement since the last frame (in the last frame's eye space) / PoseInfo.y
    float4 PoseR1[3];  // ... slice 1's
    float4 Proj0;      // slice 0's projection as SteamVR reports it: tangents left, right, raw top, raw bottom (the
    float4 Proj1;      // picture's top edge is at raw bottom); slice 1's
    float4 EyePose0[3]; // FRAMES: slice 0's eye in the tracking space for this frame (rows: world from eye, the position in w)
    float4 EyePose1[3]; // ... slice 1's
    // [temporal] depthWarp (WPLAN, WARP; zero otherwise)
    float4 WarpInfo;    // x warpMin, y warpMax (output px), z warpClamp (1: over warpMax, the nearest points held at it), w depthScale (m)
    uint4  WarpFlags;   // x: 1 << z slice z's movement given (WarpDelta); y..w 0
    float4 WarpDelta[2]; // per slice: xyz the eye's movement since the game rendered the frame on show (that frame's eye
                        // space, m: SteamVR's own poses for the draw); w the inverse depth (1/m) SteamVR's own warp puts every
                        // point at (0: far, turning only)
    float4 WarpStep[2]; // (WMASK) per slice: xyz the eye's movement from the frame before to this one (in the frame before's
                        // eye space) over the depth's scale, as PoseR*.w has it with frames; w 1 if known, else 0
    // [temporal] poseSource, read on the GPU (POSE, which reads them as raw bytes; zero otherwise): what the CPU read at the
    // draw besides SteamVR's table of frames
    float4 CompCur[3];  // g_matCurrent0: the eye SteamVR warps to (rows: world from eye, the position in w)
    uint4  CompInfo;    // x flags (CI_* in POSE), y g_nTargetVsyncId, z g_nSceneTextureIndexFallback, w the pixel-shader slots
                        // the run's texture is bound at (bits 0..2: SteamVR's g_tScene[k] holds the frame of entry k)
    float4 CompPlane;   // x the inverse depth (1/m) SteamVR's warp puts every point at, y depthScale (m), z the eye (0, 1), w 0
};

// [temporal] frames: Cams, per slice CAM_STRIDE bytes: the newest slot (uint), how far the oldest kept frame's
// picture lies from where the poses put it (x, y: float, input px; RINGCHK), 4 bytes unused, then 16 slots of 64
// bytes: the frame's eye pose (3 rows as EyePose*) and (1 = usable, 0, the part of the picture kept: its first pixel
// x | y << 16, one past its last likewise). The frame itself is in Ring, slice * PoseInfo.z + slot, that part of it
// only, from the ring's texel (0, 0) on: the ring is as large as the work area can be (the region and workMargin round
// it), not as the picture (a reader takes input px p of a slot at p less the slot's first pixel).
// Then 64 bytes of counts for the log (CAM_STATS, see RingAdvance).
#define CAM_STRIDE 1104u
#define CAM_SLOT(z, k) ((z) * CAM_STRIDE + 16u + (k) * 64u)
#define CAM_STATS(z) ((z) * CAM_STRIDE + 1040u)

// The motion passes read the pyramid only in and around the region, so LUMA, DOWN and COPY work
// there alone: the region (input px) and a margin (Strides.w, [temporal] workMargin) that covers
// their windows, the block search's reach and a frame's motion.

// The region's position can change from frame to frame (it follows the gaze). DECIDE keeps, on
// the GPU, where the history it holds was made, and tells the later passes through Ctrl:
//   Ctrl 8: origin of the history before this frame (ACCUM reads history from there)
//   Ctrl 12: origin of the region the passes of this frame use (Region.xy for a new frame; for a
//            repeated frame that is only repainted, where the history already is)
// (x | y << 16, output pixels)
uint  PackOrg(uint2 o) { return o.x | (o.y << 16); }
uint2 UnpackOrg(uint v) { return uint2(v & 0xffffu, v >> 16); }

#define TF_TINT  1u
#define TF_FORCE 2u
#define TF_RESET 4u
#define TF_PROBE 8u    // FP: compare with the block memory, record changed samples
#define TF_PRIME 16u   // FP: fill the block memory only
#define TF_BILINEAR 32u   // OUT / OUTER / MARGIN: the spatial upscale outside the region is bilinear
#define TF_MARGIN 64u     // DECIDE: MARGIN runs with every new frame, not only on repaints (after a resolution change)
#define TF_SHARPOUT 128u  // OUT / OUTER: the sharpening area reaches past the region (RcasCon set)
#define TF_OLDER 256u     // DECIDE: (set by POSE alone) SteamVR's table lists an older frame for this run's texture than the
                          // newest the stream's runs have had. A new frame found in such a run came before the table listed
                          // it: counted (State 64), and POSE gives the run no poses of another source
#define TF_HOLD  512u     // DECIDE: new pixels in this run's texture wait (see Decide). Set by POSE (the texture isn't the one
                          // SteamVR shows at this refresh, and the table lists no frame for it that the stream hasn't had)
                          // or by the CPU where it reads the table itself (the texture isn't the one shown: its poses are
                          // those of the frames shown)

SamplerState LinearClamp : register(s0);

uint2 LevelSize(uint l)
{
    if (l == 0) return Size01.xy;
    if (l == 1) return Size01.zw;
    if (l == 2) return Size23.xy;
    if (l == 3) return Size23.zw;
    if (l == 4) return Size4Out.xy;
    uint2 s = Size4Out.xy;   // L5..L7 (FSR 3's optical flow): each half the one before, rounded up
    [unroll] for (uint i = 5; i <= 7; ++i)
        if (i <= l) s = (s + 1u) >> 1;
    return s;
}

// The part of pyramid level l (1..7) that is built: [WorkLo, WorkHi)
uint2 WorkLo(uint l) { return l <= 4u ? Work.xy << (4u - l) : Work.xy >> (l - 4u); }
uint2 WorkHi(uint l) { return min(l <= 4u ? Work.zw << (4u - l) : (Work.zw + (1u << (l - 4u)) - 1u) >> (l - 4u), LevelSize(l)); }
// [temporal] opticalFlow=fsr3: the 8x8-pixel blocks of level l that the work area covers, [lo, hi)
int2 OfCellLo(uint l) { return int2(WorkLo(l) >> 3); }
int2 OfCellHi(uint l) { return int2((WorkHi(l) + 7u) >> 3); }

// OUTER covers the content's output rectangle grown by the band (Strides.z) on every side, in
// 16x16 tiles, except the tiles wholly inside the region (OUT writes those): a list of tiles
// without the hole, the same in DECIDE (how many) and OUTER (which).
struct OuterTiles { uint tx, ty, hx0, hx1, hy0, hy1; };

OuterTiles GetOuterTiles(uint2 org)
{
    OuterTiles t;
    uint2 grid = Size4Out.zw + 2u * Strides.z;
    t.tx = (grid.x + 15u) / 16u;
    t.ty = (grid.y + 15u) / 16u;
    uint2 lo = org + Strides.z, hi = lo + Region.zw;     // the region, in grid pixels
    uint2 h0 = (lo + 15u) / 16u, h1 = max(hi / 16u, h0);
    t.hx0 = h0.x; t.hx1 = h1.x; t.hy0 = h0.y; t.hy1 = h1.y;
    return t;
}

uint OuterCount(OuterTiles t) { return t.tx * t.ty - (t.hx1 - t.hx0) * (t.hy1 - t.hy0); }

uint2 OuterTile(OuterTiles t, uint i)
{
    uint top = t.hy0 * t.tx;
    if (i < top) return uint2(i % t.tx, i / t.tx);
    i -= top;
    uint w = t.tx - (t.hx1 - t.hx0), mid = (t.hy1 - t.hy0) * w;   // rows beside the hole
    if (i < mid) {
        uint c = i % w;
        return uint2(c < t.hx0 ? c : c + (t.hx1 - t.hx0), t.hy0 + i / w);
    }
    i -= mid;
    return uint2(i % t.tx, t.hy1 + i / t.tx);
}

float3 SrgbEncode3(float3 x)
{
    x = saturate(x);
    return (x <= 0.0031308) ? (x * 12.92) : (1.055 * pow(x, 1.0 / 2.4) - 0.055);
}

float3 InX(float3 c)
{
#if XFORM == 1
    return SrgbEncode3(c);
#elif XFORM == 2
    c = max(c, 0.0);
    return sqrt(c / (1.0 + c));
#else
    return c;
#endif
}

float3 OutX(float3 c)
{
#if XFORM == 2
    c = clamp(c, 0.0, 0.9999);
    float3 c2 = c * c;
    return c2 / (1.0 - c2);
#else
    return c;
#endif
}

// InX's inverse: perceptual back to the source's own encoding (FXAA before the upscale writes its
// copy of the source so, and the passes after read the copy as they would the source)
float3 InvX(float3 c)
{
#if XFORM == 1
    c = saturate(c);
    return (c <= 0.04045) ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
#elif XFORM == 2
    return OutX(c);
#else
    return c;
#endif
}

float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

// [temporal] depth=alpha: an alpha of 1 (255) is no depth there. The avatar shader writes at most 254; 255 is VRChat's own
// alpha (opaque things write 1): no depth texture that frame, the lens mask, the shader toggled off, another avatar. Such
// pixels get no depth-based motion: as without depth=alpha. GLOBAL counts them (Model + 52: the share of its points with
// depth; + 56: 1 if this frame has depth at all, 0 if under DEPTH_MIN percent of them do, and then the frame is taken
// as without depth everywhere).
#define NO_DEPTH (254.5 / 255.0)
bool HasDepth(float a) { return a < NO_DEPTH; }
#ifndef DEPTH_MIN
#define DEPTH_MIN 5
#endif
#ifndef DEPTH_LIMIT   // ... and if over DEPTH_LIMIT percent of those with depth are at the avatar shader's limit (254: the
#define DEPTH_LIMIT 95 // camera's depth texture missing, see GLOBAL)
#endif

#if HMODEL
// The head model. A turn of the head moves a picture made through a wide projection by more at its
// edges than at its centre, and up or down as well as sideways away from its centre lines: to first
// order, an affine motion plus two quadratic terms (g, h) that no affine fit has. When the app sends
// SteamVR's head poses, the turn between the poses the game rendered with is known exactly
// (PoseMotion), and the fit only adds what the poses don't hold: turning with the stick, the poses
// arriving a frame late, moving sideways (with depth: w times tx, ty, tz).
//
// Coordinates: c in L0 px of the content (pixel centres at integers); X, Y from -1 to 1 across it.

// Where the point seen at c was last frame by the head's turn alone, minus c; 0 when not known. With
// [temporal] frames the poses' movement counts too: w is the point's inverse depth (the alpha; 0: far away), and
// the rows' fourth places hold the eye's movement over the depth's scale (0 without frames: the turn alone).
float2 PoseMotion(float2 c, float w, uint z)
{
    if (PoseInfo.x == 0.0) return 0.0;
    const float4 pj = z == 0 ? Proj0 : Proj1;
    const float4 r0 = z == 0 ? PoseR0[0] : PoseR1[0];
    const float4 r1 = z == 0 ? PoseR0[1] : PoseR1[1];
    const float4 r2 = z == 0 ? PoseR0[2] : PoseR1[2];
    const float2 sz = float2(Size01.xy);
    const float2 t = (c + 0.5) / sz;
    const float3 d = float3(pj.x + t.x * (pj.y - pj.x), pj.w - t.y * (pj.w - pj.z), -1.0);   // camera: -z ahead, y up
    const float3 p = float3(dot(r0.xyz, d), dot(r1.xyz, d), dot(r2.xyz, d)) + float3(r0.w, r1.w, r2.w) * w;
    const float2 tp = p.xy / max(-p.z, 1e-3);
    const float2 cp = float2((tp.x - pj.x) / (pj.y - pj.x), (pj.w - tp.y) / (pj.w - pj.z)) * sz - 0.5;
    return cp - c;
}

// The fitted part at normalised (X, Y) and inverse depth w, from Model (per slice, 64 B):
// a0 a1 a2 a3 | a4 a5 weight inliers | tx ty tz | g h
float2 FittedModel(ByteAddressBuffer mb, float X, float Y, float w, uint z)
{
    const uint base = z * 64;
    const float4 m0 = asfloat(mb.Load4(base));
    const float2 m1 = asfloat(mb.Load2(base + 16));
    const float3 t = asfloat(mb.Load3(base + 32));
    const float2 q = asfloat(mb.Load2(base + 44));
    const float A = float(Size01.y) / float(Size01.x);
    return float2(m0.x + m0.y * X + m0.z * Y + q.x * X * X + q.y * X * Y,
                  m0.w + m1.x * X + m1.y * Y + A * (q.x * X * Y + q.y * Y * Y)) + w * (t.xy + t.z * float2(X, A * Y));
}

// The whole head model at c (L0 px) with inverse depth w (0 without depth)
float2 HeadModel(ByteAddressBuffer mb, float2 c, float w, uint z)
{
    const float2 half0 = 0.5 * float2(Size01.xy);
    const float2 n = (c - half0) / half0;
    return FittedModel(mb, n.x, n.y, w, z) + PoseMotion(c, w, z);
}
#endif

// =============================================================================================
#if TPASS == TP_LUMA

Texture2DArray<float4>    Src : register(t0);
RWTexture2DArray<float>   CurL1 : register(u0);

#define LT 18                      // 16x16 input pixels plus a 1-pixel apron for the L1 filter
groupshared float sL[LT * LT];

// A group converts 16x16 input pixels (plus apron) to luma in shared memory and filters them
// straight down to its 8x8 L1 pixels: the full-resolution luma never goes to memory.
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint z = gid.z;
    uint2 tile = WorkLo(1) / 8u + gid.xy;            // 8x8 L1 pixels from 16x16 input pixels
    int2 base = int2(tile) * 16 - 1;
    int2 inMax = int2(Size01.xy) - 1;
    for (uint k = gi; k < LT * LT; k += 64) {
        int2 pc = clamp(base + int2(k % LT, k / LT), 0, inMax);
        sL[k] = Luma(saturate(InX(Src.Load(int4(min(pc + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).rgb)));
    }
    GroupMemoryBarrierWithGroupSync();
    // 4x4 binomial ([1 3 3 1] / 8 per axis), as in DOWN: L1 pixel x reads input 2x-1 .. 2x+2
    uint2 o = tile * 8 + gt.xy;
    if (all(o < Size01.zw)) {
        const float kw[4] = { 0.125, 0.375, 0.375, 0.125 };
        int2 s0 = int2(gt.xy) * 2;
        float acc = 0;
        [unroll] for (int y = 0; y < 4; ++y)
            [unroll] for (int x = 0; x < 4; ++x) acc += kw[y] * kw[x] * sL[(s0.y + y) * LT + s0.x + x];
        CurL1[uint3(o, z)] = acc;
    }
}

// =============================================================================================
#elif TPASS == TP_FP

// Frame fingerprint from one pixel per 8x8 block (at a fixed pseudo-random spot in each block):
// cheap enough to run every time the compositor draws a texture, and any real new frame (head
// motion moves the whole image; animation moves whole regions) changes it. The group that finishes
// last (a counter in Fp) then decides, in the same dispatch: DECIDE (temporal) or SDECIDE (spatial).
Texture2DArray<float4>               Src : register(t0);
globallycoherent RWByteAddressBuffer Fp : register(u0);         // fingerprint x, y; groups done
RWByteAddressBuffer                  ProbeMem : register(u1);   // last sample of each 8x8 block (per slice), bit 31 set
RWByteAddressBuffer                  ProbeBox : register(u2);   // changed samples: min x, min y, ~max x, ~max y (min only)

#if FPMODE == 1
// ---- DECIDE: new frame? Indirect-dispatch args for the passes after FP, and where the region is.
RWByteAddressBuffer State : register(u3);
RWByteAddressBuffer Args : register(u4);
RWByteAddressBuffer Ctrl : register(u5);
RWByteAddressBuffer Link : register(u6);   // this texture's proxy: fingerprint it shows (x, y), valid

// State (bytes): 0 cur history, 4 valid, 8 ring count, 12 ring head, 16..47 ring (4 x uint2),
//                48 new frames, 52 calls, 56 forced outputs, 60 origin of the history (packed),
//                64 new frames in runs whose table entry was an older frame's (TF_OLDER; [temporal] poseSource on the GPU)
//                TF_HOLD: 68 runs that held new pixels back, 72 how many since the last frame processed, 76 the held
//                frames' ends (low 16 bits: processed once their texture was shown or listed; high: the wait ran out),
//                80 the last held pixels' fingerprint (2)
#define RING 4
#define HOLD_RUNS 3u
// Indirect-argument entries (12 bytes each); must match temporal.cpp
#define A_DOWN2  0
#define A_DOWN3  1
#define A_DOWN4  2
#define A_SEARCH 3
#define A_LK     4
#define A_ACC01  5
#define A_ACC10  6
#define A_OUT1   7
#define A_OUT0   8
#define A_COPY   9
#define A_GLOBAL 10
#define A_REFINE 11
#define A_OUTER  12
#define A_LUMA   13
#define A_MARGIN 14
#define A_FXPRE  15
#define A_FXPOST 16
#define A_DOWN5  17   // .. A_DOWN7 19 (FSR 3's flow, as the rest below)
#define A_OFS1   20   // OFSEARCH at level 1 .. 7 (26)
#define A_OFF1   27   // OFFILTER at level 1 .. 7 (33)
#define A_OFU2   34   // OFSCALE from level 2 .. 7 (39)

void SetArgs(uint e, uint3 g) { Args.Store3(e * 12, g); }
uint3 G8(uint2 s)  { return uint3((s + 7) / 8, Misc.z); }
uint3 G16(uint2 s) { return uint3((s + 15) / 16, Misc.z); }

void Decide(uint2 fp)
{
    uint cur = State.Load(0);
    uint valid = State.Load(4);
    uint count = State.Load(8);
    uint head = State.Load(12);
    if (Misc.y & TF_RESET) { valid = 0; count = 0; head = 0; cur = 0; }

    bool seen = false;
    [unroll] for (uint i = 0; i < RING; ++i) {
        uint2 e = State.Load2(16 + i * 8);
        if (i < count && e.x == fp.x && e.y == fp.y) seen = true;
    }
    bool isNew = !seen;
    bool first = valid == 0;
    // TF_HOLD: SteamVR binds an eye's last three textures at every draw and shows one. New pixels in another are a frame it
    // shows from a later refresh on: the game's work can be done just before the compositor learns of it. Processed now, the
    // frame would get no pose from the table (or, with the CPU's table, the pose of the frame on show), and frames would drop
    // what it keeps. So it waits: its fingerprint isn't noted, and the run of the refresh that shows the texture, or lists
    // its frame, finds it new. Only pixels that changed in a texture whose proxy was painted before (after a reset every
    // texture's are new to the stream: those are old frames, processed as ever). At most HOLD_RUNS runs since the last frame
    // processed; a frame is never left out, only late. And nothing is held any more once the wait ran out twice and for
    // more than one frame in eight: then the table or the slots aren't what they are taken for, and a texture held while
    // SteamVR shows it shows its old proxy meanwhile.
    uint row = State.Load(72), ends = State.Load(76);
    if (Misc.y & TF_RESET) row = 0u;
    const uint2 heldFp = State.Load2(80);
    const uint3 lk0 = Link.Load3(0);
    const bool changed = lk0.z != 0u && (lk0.x != fp.x || lk0.y != fp.y);
    const bool holdOff = (ends >> 16) >= 2u && (ends >> 16) * 8u > (ends & 0xffffu);
    const bool wantHold = isNew && !first && changed && (Misc.y & TF_HOLD) != 0u && (Misc.y & (TF_FORCE | TF_RESET)) == 0u && !holdOff;
    if (wantHold && row < HOLD_RUNS) {
        State.Store2(80, fp);
        State.Store(68, State.Load(68) + 1u);
        ++row;
        isNew = false;
    } else if (isNew) {
        if (wantHold) {            // the wait ran out: processed as it is
            if ((ends >> 16) != 0xffffu) ends += 0x10000u;
        } else if (row != 0u && heldFp.x == fp.x && heldFp.y == fp.y) {   // the held frame, its texture shown or its frame listed now
            if ((ends & 0xffffu) != 0xffffu) ends += 1u;
        }
        row = 0u;
    }
    State.Store(72, row);
    State.Store(76, ends);
    if (isNew) {
        State.Store2(16 + head * 8, fp);
        head = (head + 1) % RING;
        count = min(count + 1, RING);
    }

    uint3 z0 = uint3(0, 0, 0);
    uint want = PackOrg(Region.xy);
    uint held = first ? want : State.Load(60);    // no history yet: nothing to carry over
    uint use = isNew ? want : held;
    SetArgs(A_LUMA,   isNew ? G8(WorkHi(1) - WorkLo(1)) : z0);   // a group: 8x8 L1 pixels
    SetArgs(A_DOWN2,  isNew ? G8(WorkHi(2) - WorkLo(2)) : z0);
    SetArgs(A_DOWN3,  isNew ? G8(WorkHi(3) - WorkLo(3)) : z0);
    SetArgs(A_DOWN4,  isNew ? G8(WorkHi(4) - WorkLo(4)) : z0);
    SetArgs(A_SEARCH, isNew ? G8(SearchBox.zw) : z0);
    SetArgs(A_LK,     isNew ? G8(LkCells.zw) : z0);
    SetArgs(A_ACC01,  (isNew && cur == 0) ? G16(Region.zw) : z0);
    SetArgs(A_ACC10,  (isNew && cur != 0) ? G16(Region.zw) : z0);
    uint ncur = isNew ? (1 - cur) : cur;
    // The history always holds the stream's newest frame. Repaint this texture's proxy when this
    // frame is new, when the proxy was never written, or when the texture now holds the newest
    // frame but its proxy shows something else (a rotating pool re-filled with an identical frame).
    // An older frame shown again (e.g. by motion smoothing) keeps the proxy it already has.
    uint2 newest = State.Load2(16 + ((head + RING - 1) % RING) * 8);
    uint3 lk = Link.Load3(0);
    bool stale = lk.z == 0 || lk.x != fp.x || lk.y != fp.y;
    bool writeOut = isNew || (Misc.y & TF_FORCE) != 0 || (stale && count > 0 && newest.x == fp.x && newest.y == fp.y);
    if (writeOut) Link.Store3(0, uint3(fp, 1u));
    SetArgs(A_OUT1,   (writeOut && ncur == 1) ? G16(Region.zw) : z0);
    SetArgs(A_OUT0,   (writeOut && ncur == 0) ? G16(Region.zw) : z0);
    OuterTiles ot = GetOuterTiles(UnpackOrg(use));
    uint on = OuterCount(ot);
    SetArgs(A_OUTER,  (writeOut && on > 0u) ? uint3(ot.tx, (on + ot.tx - 1u) / ot.tx, Misc.z) : z0);
    SetArgs(A_MARGIN, ((Misc.y & TF_FORCE) != 0 || ((Misc.y & TF_MARGIN) != 0 && writeOut)) ? G16(DstRect.zw) : z0);
    SetArgs(A_COPY,   isNew ? G8(WorkHi(1) - WorkLo(1)) : z0);
    SetArgs(A_GLOBAL, isNew ? uint3(1, 1, Misc.z) : z0);
    SetArgs(A_REFINE, isNew ? G8(RefCells.zw) : z0);
    // FXAA (when the run binds it): whenever the proxy is written, over the whole texture
    SetArgs(A_FXPRE,  writeOut ? G8(SrcRect.zw) : z0);
    SetArgs(A_FXPOST, writeOut ? G8(DstRect.zw) : z0);
    // FSR 3's flow (when the run issues it): the levels above L4, and per level the search (16x16
    // pixels a group), the filter (16x4 blocks) and the upscale to the level below (4x4 of its blocks)
    [unroll] for (uint l = 1; l <= 7; ++l) {
        const uint2 lo = WorkLo(l), hi = WorkHi(l);
        const int2 clo = OfCellLo(l), chi = OfCellHi(l);
        if (l >= 5) SetArgs(A_DOWN5 + l - 5, isNew ? G8(hi - lo) : z0);
        SetArgs(A_OFS1 + l - 1, isNew ? uint3(((hi + 15u) >> 4) - (lo >> 4), Misc.z) : z0);
        SetArgs(A_OFF1 + l - 1, isNew ? uint3((uint(chi.x - clo.x) + 15u) / 16u, (uint(chi.y - clo.y) + 3u) / 4u, Misc.z) : z0);
        if (l >= 2) {
            const uint2 nlo = uint2(OfCellLo(l - 1)) & ~3u, nhi = uint2(OfCellHi(l - 1));
            SetArgs(A_OFU2 + l - 2, isNew ? uint3((nhi - nlo + 3u) / 4u, Misc.z) : z0);
        }
    }

    State.Store(0, ncur);
    State.Store(4, isNew ? 1u : valid);
    State.Store(8, count);
    State.Store(12, head);
    State.Store(48, State.Load(48) + (isNew ? 1u : 0u));
    State.Store(52, State.Load(52) + 1u);
    State.Store(56, State.Load(56) + ((!isNew && writeOut) ? 1u : 0u));
    State.Store(60, use);
    if (isNew && (Misc.y & TF_OLDER) != 0) State.Store(64, State.Load(64) + 1u);
    Ctrl.Store4(0, uint4(first ? 1u : 0u, isNew ? 1u : 0u, held, use));
}
#else
// ---- SDECIDE (spatial path): upscale only if this texture range's content changed since its proxy
// was written (or a setting changed: TF_FORCE). Strides.xyz = the group counts of the pass over the
// area (EASU, with RCAS: entry 0; entry 1 is unused), Size23.xy those of the pass outside it (OUTER:
// entry 2), Size4Out.xy those of FXAA before or after the upscale (entry 3; 0: no FXAA).
RWByteAddressBuffer Gate : register(u3);   // 0: fingerprint the proxy shows (x, y), 8: valid, 12: updates, 16: checks
RWByteAddressBuffer Args : register(u4);   // the indirect-dispatch entries

void Decide(uint2 fp)
{
    uint2 shown = Gate.Load2(0);
    bool isNew = (Misc.y & TF_FORCE) != 0 || Gate.Load(8) == 0 || shown.x != fp.x || shown.y != fp.y;
    uint3 g = isNew ? Strides.xyz : uint3(0, 0, 0);
    Args.Store3(0, g);
    Args.Store3(24, isNew ? uint3(Size23.xy, Strides.z) : uint3(0, 0, 0));
    Args.Store3(36, isNew ? uint3(Size4Out.xy, Strides.z) : uint3(0, 0, 0));
    Gate.Store2(0, fp);
    Gate.Store(8, 1u);
    Gate.Store(12, Gate.Load(12) + (isNew ? 1u : 0u));
    Gate.Store(16, Gate.Load(16) + 1u);
}
#endif

groupshared uint2 gsH[64];
groupshared uint gsBox[4];

uint Mix(uint x)
{
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint z = gid.z;
    uint2 blk = gid.xy * 8 + gt.xy;
    uint2 tex = SrcRect.zw;                       // the whole texture, not just the content
    uint h1 = 0, h2 = 0;
    bool changed = false;
    uint2 p = uint2(0, 0);
    if (gi < 4) gsBox[gi] = 0xFFFFFFFFu;
    if (all(blk * 8 < tex)) {
        uint r = Mix(blk.x * 0x9E3779B1u + blk.y * 0x85EBCA77u + 0x632BE5ABu);
        p = min(blk * 8 + uint2(r & 7u, (r >> 3) & 7u), tex - 1);
        float3 c = saturate(InX(Src.Load(int4(p, z + Misc.x, 0)).rgb));
        // Order-independent: any changed sample changes h1 (odd multiplier).
        uint3 q = (uint3)(c * 1023.0 + 0.5);
        uint key = (q.r << 20) | (q.g << 10) | q.b;
        uint pos = Mix(p.x * 0x9E3779B1u + p.y * 0x85EBCA77u + z * 0xC2B2AE3Du + 1u);
        h1 = (key + 1u) * (pos | 1u);
        h2 = Mix(key ^ pos);
        if (Misc.y & (TF_PROBE | TF_PRIME)) {
            uint bw = (tex.x + 7u) / 8u, bh = (tex.y + 7u) / 8u;
            uint addr = (((z + Misc.x) * bh + blk.y) * bw + blk.x) * 4u;
            uint v = key | 0x80000000u;
            if (ProbeMem.Load(addr) != v) {
                ProbeMem.Store(addr, v);
                changed = (Misc.y & TF_PRIME) == 0;
            }
        }
    }
    gsH[gi] = uint2(h1, h2);
    GroupMemoryBarrierWithGroupSync();
    if (changed) {
        uint d;
        InterlockedMin(gsBox[0], p.x, d);
        InterlockedMin(gsBox[1], p.y, d);
        InterlockedMin(gsBox[2], ~p.x, d);
        InterlockedMin(gsBox[3], ~p.y, d);
    }
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) gsH[gi] += gsH[gi + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) {
        uint dummy;
        Fp.InterlockedAdd(0, gsH[0].x, dummy);
        Fp.InterlockedAdd(4, gsH[0].y, dummy);
        if (gsBox[0] != 0xFFFFFFFFu) {
            ProbeBox.InterlockedMin(0, gsBox[0], dummy);
            ProbeBox.InterlockedMin(4, gsBox[1], dummy);
            ProbeBox.InterlockedMin(8, gsBox[2], dummy);
            ProbeBox.InterlockedMin(12, gsBox[3], dummy);
        }
        // The group that counts itself done last finds every group's share in Fp (each added its
        // share before counting itself): it decides, and leaves Fp at zero for the next run (no
        // other group touches it after counting itself), so that needs no clear.
        DeviceMemoryBarrier();
        uint done;
        Fp.InterlockedAdd(8, 1u, done);
        const uint groups = ((tex.x + 63u) / 64u) * ((tex.y + 63u) / 64u) * Misc.z;   // (the dispatch's size)
        if (done == groups - 1u) {
            DeviceMemoryBarrier();
            uint fx, fy;
            Fp.InterlockedAdd(0, 0u, fx);
            Fp.InterlockedAdd(4, 0u, fy);
            Decide(uint2(fx, fy));
            Fp.Store3(0, uint3(0, 0, 0));
        }
    }
}

// =============================================================================================
#elif TPASS == TP_DOWN

Texture2DArray<float>    Fine : register(t0);
RWTexture2DArray<float>  Coarse : register(u0);
#if LEVEL >= 2 && LEVEL <= 4
RWTexture2DArray<float4> Pack : register(u1);   // (I, dI/dx, dI/dy) of the fine level
#endif

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 cs = WorkHi(LEVEL);
    int2 fs = int2(LevelSize(LEVEL - 1));
    id.xy += WorkLo(LEVEL);
    if (any(id.xy >= cs)) return;
    int2 b = int2(id.xy) * 2;
    float v[4][4];
#if LEVEL >= 5   // (FSR 3's flow: the fine level exists only over its work area)
    const int2 flo = int2(WorkLo(LEVEL - 1)), fhi = int2(WorkHi(LEVEL - 1)) - 1;
#else
    const int2 flo = 0, fhi = fs - 1;
#endif
    [unroll] for (int y = 0; y < 4; ++y)
        [unroll] for (int x = 0; x < 4; ++x)
            v[y][x] = Fine.Load(int4(clamp(b + int2(x - 1, y - 1), flo, fhi), id.z, 0));
    // 4x4 binomial ([1 3 3 1] / 8 per axis): far less aliasing than a 2x2 box, so the coarse
    // levels stay faithful to the motion of fine texture.
    const float k[4] = { 0.125, 0.375, 0.375, 0.125 };
    float acc = 0;
    [unroll] for (int y2 = 0; y2 < 4; ++y2)
        [unroll] for (int x2 = 0; x2 < 4; ++x2) acc += k[y2] * k[x2] * v[y2][x2];
    Coarse[id] = acc;
#if LEVEL >= 2 && LEVEL <= 4
    [unroll] for (int py = 1; py <= 2; ++py)
        [unroll] for (int px = 1; px <= 2; ++px) {
            int2 p = b + int2(px - 1, py - 1);
            if (all(p < fs))
                Pack[uint3(p, id.z)] = float4(v[py][px], 0.5 * (v[py][px + 1] - v[py][px - 1]),
                                              0.5 * (v[py + 1][px] - v[py - 1][px]), 0.0);
        }
#endif
}

// =============================================================================================
#elif TPASS == TP_SEARCH

Texture2DArray<float>   Cur4 : register(t0);
Texture2DArray<float>   Prev4 : register(t1);
Texture2DArray<float4>  FlowPrev : register(t2);   // last frame's final flow (L2 grid, L0 px)
ByteAddressBuffer       Ctrl : register(t3);
RWTexture2DArray<float2> Flow4 : register(u0);     // integer flow in L4 px

#define SR 3                         // search radius (L4 px) = +-48 input px
#define WR 2                         // 5x5 window
#define CT (8 + 2 * WR)
#define PT (8 + 2 * WR + 2 * SR)
groupshared float sCur[CT * CT];
groupshared float sPrev[PT * PT];

float Sad(int2 p, int2 d, uint z, int2 sz)
{
    float s = 0;
    [unroll] for (int oy = -WR; oy <= WR; ++oy)
        [unroll] for (int ox = -WR; ox <= WR; ++ox) {
            int2 q = p + int2(ox, oy);
            s += abs(Cur4.Load(int4(clamp(q, 0, sz - 1), z, 0)) - Prev4.Load(int4(clamp(q + d, 0, sz - 1), z, 0)));
        }
    return s;
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    int2 sz = int2(Size4Out.xy);
    int2 base = int2(SearchBox.xy) + int2(gid.xy) * 8;
    uint z = gid.z;
    for (uint k = gi; k < CT * CT; k += 64) {
        int2 p = base - WR + int2(k % CT, k / CT);
        sCur[k] = Cur4.Load(int4(clamp(p, 0, sz - 1), z, 0));
    }
    for (uint k2 = gi; k2 < PT * PT; k2 += 64) {
        int2 p = base - WR - SR + int2(k2 % PT, k2 / PT);
        sPrev[k2] = Prev4.Load(int4(clamp(p, 0, sz - 1), z, 0));
    }
    GroupMemoryBarrierWithGroupSync();

    int2 p = base + int2(gt.xy);
    if (any(p >= sz) || any(p >= int2(SearchBox.xy + SearchBox.zw))) return;
    if (Ctrl.Load(0) != 0) { Flow4[uint3(p, z)] = 0; return; }

    // Temporal predictor: where this block moved last frame (motion is coherent over time).
    float2 c0 = (float2(p) + 0.5) * 16.0 - 0.5;
    float2 uv2 = ((c0 + 0.5) * 0.25) / float2(Size23.xy);
    float2 fp = FlowPrev.SampleLevel(LinearClamp, float3(uv2, z), 0).xy / 16.0;
    int2 pred = int2(round(clamp(fp, -8.0, 8.0)));                 // finite and bounded, whatever the texture holds
#if HMODEL
    // SteamVR's head turn since the last frame, when known: a second predictor, right from the first
    // frame of a fast turn (when last frame's motion is still the old one)
    const int2 predP = int2(round(clamp(PoseMotion(c0, 0.0, z) / 16.0, -24.0, 24.0)));
#endif

    const float lambda = Tune1.z;
    float best = 1e9;
    int2 bestD = 0;
    [loop] for (int dy = -SR; dy <= SR; ++dy)
        [loop] for (int dx = -SR; dx <= SR; ++dx) {
            float sad = 0;
            [unroll] for (int oy = -WR; oy <= WR; ++oy)
                [unroll] for (int ox = -WR; ox <= WR; ++ox) {
                    int2 ci = int2(gt.xy) + WR + int2(ox, oy);
                    int2 pi = ci + SR + int2(dx, dy);
                    sad += abs(sCur[ci.y * CT + ci.x] - sPrev[pi.y * PT + pi.x]);
                }
            int2 d = int2(dx, dy);
            float cost = sad * (1.0 / 25.0) + lambda * min(abs(d.x) + abs(d.y), abs(d.x - pred.x) + abs(d.y - pred.y));
#if HMODEL
            cost = min(cost, sad * (1.0 / 25.0) + lambda * (abs(d.x - predP.x) + abs(d.y - predP.y)));
#endif
            if (cost < best) { best = cost; bestD = d; }
        }
    if (any(abs(pred) > SR - 1)) {
        [loop] for (int py = -1; py <= 1; ++py)
            [loop] for (int px = -1; px <= 1; ++px) {
                int2 d = pred + int2(px, py);
                float cost = Sad(p, d, z, sz) * (1.0 / 25.0) +
                             lambda * min(abs(d.x) + abs(d.y), abs(px) + abs(py));
                if (cost < best) { best = cost; bestD = d; }
            }
    }
#if HMODEL
    if (any(abs(predP) > SR - 1) && any(predP != pred)) {
        [loop] for (int py = -1; py <= 1; ++py)
            [loop] for (int px = -1; px <= 1; ++px) {
                int2 d = predP + int2(px, py);
                float cost = Sad(p, d, z, sz) * (1.0 / 25.0) + lambda * (abs(px) + abs(py));
                if (cost < best) { best = cost; bestD = d; }
            }
    }
#endif
    Flow4[uint3(p, z)] = float2(bestD);
}

// =============================================================================================
#elif TPASS == TP_LK

Texture2DArray<float4>  Pack1 : register(t0);
Texture2DArray<float4>  Pack2 : register(t1);
Texture2DArray<float4>  Pack3 : register(t2);
Texture2DArray<float>   Prev1 : register(t3);
Texture2DArray<float>   Prev2 : register(t4);
Texture2DArray<float>   Prev3 : register(t5);
Texture2DArray<float2>  Flow4 : register(t6);
ByteAddressBuffer       Ctrl : register(t7);
RWTexture2DArray<float4> FlowLoc : register(u0);   // local flow (L0 px), texture weight, 0 -- L3 grid (8 px)

#define LKR 3                          // 7x7 window

#if LKTILE
// The group's 8x8 cells are neighbours (LK cell step 1, with the local search): the windows of a
// level overlap, so each level's packs (I, dI/dx, dI/dy) for all of them are loaded once into
// groupshared memory, as half floats (which is how they are stored), instead of once per window
// tap, iteration and cell.
#define LKT 35                         // the widest tile, L1's: windows 4 px apart, 7 wide
groupshared uint2 sPk[LKT * LKT];
static int2 gTOrg;                     // the level's pixel at sPk[0]
static int gTW;                        // the tile's width

void LoadTile(Texture2DArray<float4> pack, int2 sz, int2 org, int w, uint z, uint gi)
{
    GroupMemoryBarrierWithGroupSync();   // (the previous level's reads are done)
    gTOrg = org;
    gTW = w;
    for (uint k = gi; k < uint(w * w); k += 64) {
        const float3 v = pack.Load(int4(clamp(org + int2(k % w, k / w), 0, sz - 1), z, 0)).xyz;
        sPk[k] = uint2(f32tof16(v.x) | (f32tof16(v.y) << 16), f32tof16(v.z));
    }
    GroupMemoryBarrierWithGroupSync();
}

// the pack at x (= tap, clamped to the level)
float3 PackAt(Texture2DArray<float4> pack, int2 x, int2 tap, uint z)
{
    const int2 t = tap - gTOrg;
    const uint2 h = sPk[t.y * gTW + t.x];
    return float3(f16tof32(h.x), f16tof32(h.x >> 16), f16tof32(h.y));
}
#else
float3 PackAt(Texture2DArray<float4> pack, int2 x, int2 tap, uint z) { return pack.Load(int4(x, z, 0)).xyz; }
#endif

// Inverse-compositional Lucas-Kanade at one level: find d with Prev(x + d) ~= Cur(x).
// G returns the structure tensor (xx, xy, yy) of the window.
float2 LkLevel(Texture2DArray<float4> pack, Texture2DArray<float> prev, int2 sz, float2 c, float2 d, uint z,
               uint iters, out float3 G)
{
    int2 ctr = int2(floor(c + 0.5));
    float2 inv = 1.0 / float2(sz);
    G = 0;
    [loop] for (uint it = 0; it < iters; ++it) {
        G = 0;
        float2 b = 0;
        [loop] for (int oy = -LKR; oy <= LKR; ++oy)
            [unroll] for (int ox = -LKR; ox <= LKR; ++ox) {
                int2 x = clamp(ctr + int2(ox, oy), 0, sz - 1);
                float3 pk = PackAt(pack, x, ctr + int2(ox, oy), z);
                float P = prev.SampleLevel(LinearClamp, float3((float2(x) + d + 0.5) * inv, z), 0);
                float e = pk.x - P;
                G += float3(pk.y * pk.y, pk.y * pk.z, pk.z * pk.z);
                b += pk.yz * e;
            }
        float3 Gr = G;
        Gr.xz += Tune1.y;
        float det = Gr.x * Gr.z - Gr.y * Gr.y;
        float2 delta = float2(Gr.z * b.x - Gr.y * b.y, Gr.x * b.y - Gr.y * b.x) / max(det, 1e-12);
        float m = length(delta);
        if (m > 1.0) delta /= m;
        d += delta;
    }
    return d;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
#if LKTILE
    // (every thread loads its share of each level's tile, so none may leave early)
    uint2 cell = LkCells.xy + id.xy;
    const bool inRange = all(id.xy < LkCells.zw) && all(cell < Size23.zw);
    const bool first = Ctrl.Load(0) != 0;
    const bool active = inRange && !first;
    const int2 cb = int2(LkCells.xy + gid.xy * 8u);               // the group's first cell
#else
    if (any(id.xy >= LkCells.zw)) return;
    // Cells inside the region only, and when nothing but the global fit reads them, only every
    // Strides.x-th: thousands of samples already pin six affine parameters down.
    uint2 cell = LkCells.xy + id.xy * Strides.x;
    if (any(cell >= Size23.zw)) return;
    const bool active = Ctrl.Load(0) == 0;
#endif
    uint3 o = uint3(cell, id.z);

    // One estimate per 8x8 input pixels: the 7x7 L1 windows (14 px) still overlap, and the global
    // fit and the per-cell refinement need no denser sampling.
    float2 c0 = (float2(cell) + 0.5) * 8.0 - 0.5;                // L0 coords of this grid point
    float2 d = 0;
    float3 G = 0;
    if (active) {
        float2 c4 = (c0 + 0.5) * (1.0 / 16.0) - 0.5;
        int2 p4 = clamp(int2(floor(c4 + 0.5)), 0, int2(Size4Out.xy) - 1);
        d = Flow4.Load(int4(p4, id.z, 0)) * 2.0;                  // L4 px -> L3 px
    }
    // window centres: L3 the cell, L2 2 * cell + 1, L1 4 * cell + 2 (the tiles: the group's, +-3)
#if LKTILE
    LoadTile(Pack3, int2(Size23.zw), cb - 3, 14, id.z, gi);
#endif
    if (active) d = LkLevel(Pack3, Prev3, int2(Size23.zw), (c0 + 0.5) * 0.125 - 0.5, d, id.z, 2, G);
#if LKTILE
    LoadTile(Pack2, int2(Size23.xy), 2 * cb - 2, 21, id.z, gi);
#endif
    if (active) d = LkLevel(Pack2, Prev2, int2(Size23.xy), (c0 + 0.5) * 0.25 - 0.5, d * 2.0, id.z, 2, G);
#if LKTILE
    LoadTile(Pack1, int2(Size01.zw), 4 * cb - 1, 35, id.z, gi);
#endif
    if (active) d = LkLevel(Pack1, Prev1, int2(Size01.zw), (c0 + 0.5) * 0.5 - 0.5, d * 2.0, id.z, 3, G);
#if LKTILE
    if (!inRange) return;
#endif
    if (!active) { FlowLoc[o] = 0; return; }   // (the first frame: no previous one)
    // How well this window constrains motion: the smaller eigenvalue of the structure tensor,
    // as a mean squared gradient (luma / L1 px) over the window.
    float tr = 0.5 * (G.x + G.z), dd = 0.5 * (G.x - G.z);
    float lmin = (tr - sqrt(dd * dd + G.y * G.y)) / float((2 * LKR + 1) * (2 * LKR + 1));
    FlowLoc[o] = float4(d * 2.0, lmin, 0);                        // L1 px -> L0 px
}

// =============================================================================================
#elif TPASS == TP_GLOBAL

// Robust affine fit of the local flow field (one group per eye): head rotation moves the whole
// image almost affinely, and thousands of noisy local estimates pin that motion down far more
// precisely than any single window can. IRLS with Tukey weights rejects moving objects,
// parallax and aliased patches.
Texture2DArray<float4> FlowLoc : register(t0);
ByteAddressBuffer      Ctrl : register(t1);
RWByteAddressBuffer    Model : register(u0);   // per slice, 64 B: a0..a5, weight, inliers; with HMODEL tx, ty, tz at 32, g, h at 44
#if DEPTH && !HMODEL
#error depth=alpha comes with the head model (HMODEL)
#endif

#if HMODEL
// The head model (see HeadModel): the poses' turn (when known) taken off each cell's flow, then fitted:
// for the x and the y component an affine part each, a0 + a1 X + a2 Y (+ tx w with depth) and
// a3 + a4 X + a5 Y (+ ty w), and shared by both, the turn's quadratic terms g, h (+ tz with depth: moving
// forward). The two components share their normal matrix B (basis b = 1, X, Y (, w)) and are joined only
// by the shared terms, so the system is solved by blocks: B by Cholesky, then the small Schur complement
// for the shared terms, then back. The sums are monomials of X, Y (and w), so few are needed.
#if DEPTH
// [temporal] depth=alpha: the source's alpha holds each pixel's inverse depth w (anything proportional to
// 1/distance). Moving sideways, up or forward, the head moves each point by w times (tx, ty), plus w times
// tz away from the centre, so near things no longer pull the turn off.
Texture2DArray<float4> Src : register(t2);
// The depth's statistics for the log, per slice DSTATS_STRIDE bytes of counts that only grow (the DLL reads them now and
// then): the fit's points, those with depth, frames with depth, frames without, 4 unused, then 64 bins of the points'
// alpha (4 levels each: bin = alpha * 255 / 4)
RWByteAddressBuffer DStats : register(u2);
#define DSTATS_STRIDE 288u
groupshared uint gsHist[64];
groupshared float gNoD;   // 1: this frame has (almost) no depth: taken as without depth
#define GT 128
#define NB 4
#define NS 3
#define NV 10   // float4 sums

float SrcDepth(float2 c0, uint z)
{
    int2 p = clamp(int2(floor(c0 + 0.5)), 0, int2(Size01.xy) - 1);
    return Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).a;
}
#else
#define GT 256
#define NB 3
#define NS 2
#define NV 6
#endif

groupshared float4 gs4[NV][GT];
groupshared float gp[2 * NB + NS];   // ax (NB) | ay (NB) | s (NS)

#if FRAMES
RWByteAddressBuffer Cams : register(u1);

// [temporal] frames: this frame takes the next slot of the ring's list (RING then copies the frame itself there),
// with its eye pose. The frames kept before it stay usable only while the poses explain how the picture moved.
// Two signs that they don't: `fit`, the most the fit added to the poses' motion for this frame where the fit is
// surest (more than a pixel: the stick turned or moved the world, or the poses are late); and RINGCHK's measure of
// how far the oldest kept frame's picture now lies from where the poses put it (more than PoseInfo.w: a slow slide
// that adds up, as on a moving platform). Then the frames kept are in another space, and are dropped.
//
// For the log (CAM_STATS, counts that only grow; the DLL reads them now and then): frames, the frames kept beside
// each (summed), drops by the fit, drops by the slide, frames without poses; and the poses' timing. SteamVR's poses
// reach the DLL by way of the app, and nothing says which frame one belongs to: so the poses' motion at the picture's
// centre is compared with the picture's own (the poses' plus the fit, `fitC` at the centre) three ways: this frame's
// with this frame's, this frame's with the last frame's (right if the poses come a frame late), the last frame's
// with this frame's (a frame early). Summed in 1/256 px; the smallest sum names the timing.
void RingAdvance(uint z, bool fresh, float fit, float2 fitC, float mw, bool noDepth)
{
    const uint n = clamp(uint(PoseInfo.z), 1u, 16u);
    const bool known = PoseInfo.x != 0.0;
    const float2 slide = asfloat(Cams.Load2(z * CAM_STRIDE + 4));
    const bool dFit = fit > 1.0, dSlide = length(slide) > PoseInfo.w;
    if (fresh || !known || dFit || dSlide || noDepth)   // (no depth: this frame can't be placed, nor the kept ones in it)
        for (uint k = 0; k < 16; ++k) Cams.Store(CAM_SLOT(z, k) + 48, 0u);
    const uint slot = (Cams.Load(z * CAM_STRIDE) + 1u) % n;
    {
        const uint st = CAM_STATS(z);
        if (fresh) {
            Cams.Store(st + 56, 0u);
        } else {
            uint keptN = 0;
            for (uint k2 = 0; k2 < n; ++k2)
                if (k2 != slot && Cams.Load(CAM_SLOT(z, k2) + 48) != 0u) ++keptN;
            Cams.Store4(st, Cams.Load4(st) + uint4(1u, keptN, (known && dFit) ? 1u : 0u, (known && !dFit && dSlide) ? 1u : 0u));
            const float2 pm = PoseMotion(0.5 * float2(Size01.xy) - 0.5, mw, z);
            const float2 total = pm + fitC;
            const float4 last = asfloat(Cams.Load4(st + 32));   // the last frame's: the poses' motion, the picture's
            uint4 c1 = Cams.Load4(st + 16);
            uint2 c2 = Cams.Load2(st + 48);
            if (!known) c1.x += 1u;
            if (known && Cams.Load(st + 56) != 0u) {
                // (each at most 4 px: one wild frame, the first after a pause say, must not decide a ten-second mean)
                c1.yzw += uint3(min(float3(length(fitC), length(pm - last.zw), length(last.xy - total)), 4.0) * 256.0 + 0.5);
                c2 += uint2(1u, uint(min(length(total), 64.0) * 256.0 + 0.5));
            }
            Cams.Store4(st + 16, c1);
            Cams.Store2(st + 48, c2);
            Cams.Store4(st + 32, asuint(float4(pm, total)));
            Cams.Store(st + 56, known ? 1u : 0u);
            if (noDepth) Cams.Store(st + 60, Cams.Load(st + 60) + 1u);   // (frames without depth)
        }
    }
    Cams.Store(z * CAM_STRIDE, slot);
    const uint at = CAM_SLOT(z, slot);
    Cams.Store4(at, asuint(z == 0 ? EyePose0[0] : EyePose1[0]));
    Cams.Store4(at + 16, asuint(z == 0 ? EyePose0[1] : EyePose1[1]));
    Cams.Store4(at + 32, asuint(z == 0 ? EyePose0[2] : EyePose1[2]));
    // the part RING copies: LUMA's groups (16 x 16 input pixels each) over the work area
    const uint2 lo = (WorkLo(1) / 8u) * 16u, hi = min(lo + ((WorkHi(1) - WorkLo(1) + 7u) / 8u) * 16u, Size01.xy);
    Cams.Store4(at + 48, uint4(known && !noDepth ? 1u : 0u, 0u, PackOrg(lo), PackOrg(hi)));
}
#endif

// B x = r (in place: r becomes x), given B's Cholesky factor L (lower triangle, row-major NB x NB)
void CholSolve(float L[NB * NB], inout float r[NB])
{
    [unroll] for (uint i = 0; i < NB; ++i) {
        [unroll] for (uint k = 0; k < i; ++k) r[i] -= L[i * NB + k] * r[k];
        r[i] /= L[i * NB + i];
    }
    [unroll] for (uint j = 0; j < NB; ++j) {
        const uint i2 = NB - 1 - j;
        [unroll] for (uint k2 = i2 + 1; k2 < NB; ++k2) r[i2] -= L[k2 * NB + i2] * r[k2];
        r[i2] /= L[i2 * NB + i2];
    }
}

[numthreads(GT, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    uint z = gid.z;
    uint base = z * 64;
    if (Ctrl.Load(0) != 0) {
#if DEPTH
        if (gi < 16) Model.Store(base + gi * 4, gi == 14 ? asuint(1.0) : 0u);   // (+ 56: depth as each pixel has it)
#else
        if (gi < 16) Model.Store(base + gi * 4, 0u);
#endif
#if FRAMES
        if (gi == 0) RingAdvance(z, true, 0.0, 0.0, 0.0, false);   // (the first frame: nothing kept before it)
#endif
        return;
    }
    uint gStep = max(Strides.y, 1u);
    uint stride = max(Strides.x, 1u) * gStep;
    uint cellsX = (LkCells.z + gStep - 1) / gStep, cellsY = (LkCells.w + gStep - 1) / gStep;
    uint total = cellsX * cellsY;
    uint perThread = (total + GT - 1) / GT;
    float2 half0 = 0.5 * float2(Size01.xy);
    const float A = half0.y / half0.x, A2 = A * A;
    float2 prevLo = float2(UnpackOrg(Ctrl.Load(8))) * ScaleInfo.zw, prevHi = prevLo + float2(Region.zw) * ScaleInfo.zw;
    prevLo -= float(Strides.w) - 48.0;
    prevHi += float(Strides.w) - 48.0;
    if (gi < 2 * NB + NS) gp[gi] = 0.0;
#if DEPTH
    if (gi < 64) gsHist[gi] = 0u;
    if (gi == 0) gNoD = 0.0;
#endif
    GroupMemoryBarrierWithGroupSync();
    const uint2 cStart = cellsX ? uint2(gi % cellsX, gi / cellsX) : uint2(0, 0);
    const uint2 cStep = cellsX ? uint2(GT % cellsX, GT / cellsX) : uint2(0, 0);

    [loop] for (uint it = 0; it < 4; ++it) {
        float4 acc[NV];
        [unroll] for (uint k0 = 0; k0 < NV; ++k0) acc[k0] = 0.0;
        const float a0 = gp[0], a1 = gp[1], a2 = gp[2], a3 = gp[NB], a4 = gp[NB + 1], a5 = gp[NB + 2];
        const float g = gp[2 * NB], h = gp[2 * NB + 1];
#if DEPTH
        const float tx = gp[3], ty = gp[NB + 3], tz = gp[2 * NB + 2];
#endif
        uint2 ce = cStart;
        [loop] for (uint j0 = 0; j0 < perThread; j0 += 4) {
            float4 fv[4];
            float dv[4];
            uint2 cv[4];
            [unroll] for (uint k4 = 0; k4 < 4; ++k4) {
                cv[k4] = LkCells.xy + ce * stride;
                const bool has = gi + (j0 + k4) * GT < total;
                fv[k4] = has ? FlowLoc.Load(int4(cv[k4], z, 0)) : 0.0;
#if DEPTH
                dv[k4] = has ? SrcDepth((float2(cv[k4]) + 0.5) * 8.0 - 0.5, z) : 0.0;
                if (!HasDepth(dv[k4])) dv[k4] = -1.0;   // (no depth there: -1)
#else
                dv[k4] = 0.0;
#endif
                ce += cStep;
                if (ce.x >= cellsX) { ce.x -= cellsX; ce.y += 1u; }
            }
            [unroll] for (uint m4 = 0; m4 < 4; ++m4) {
                const uint i = gi + (j0 + m4) * GT;
                const uint2 cxy = cv[m4];
                const float2 c0 = (float2(cxy) + 0.5) * 8.0 - 0.5;
                const float X = (c0.x - half0.x) / half0.x, Y = (c0.y - half0.y) / half0.y;
                const bool inside = i < total && all(cxy < Size23.zw) && all(c0 >= 12.0) && all(c0 <= float2(Size01.xy) - 13.0) &&
                                    all(c0 >= prevLo) && all(c0 <= prevHi);
#if DEPTH
                // its inverse depth: 0 where it has none (or this frame has none), as without depth
                const float w = (dv[m4] < 0.0 || gNoD != 0.0) ? 0.0 : dv[m4];
                if (it == 0 && inside && dv[m4] >= 0.0) {   // (the log's histogram of the points' depth)
                    uint was;
                    InterlockedAdd(gsHist[min(uint(dv[m4] * 255.0 / 4.0), 63u)], 1u, was);
                }
                const float2 f = fv[m4].xy - (inside ? PoseMotion(c0, w, z) : 0.0);   // what the poses' motion leaves
#else
                const float2 f = fv[m4].xy - (inside ? PoseMotion(c0, dv[m4], z) : 0.0);   // what the poses' motion leaves
#endif
                const float XX = X * X, XY = X * Y, YY = Y * Y;
                float e = inside ? saturate(fv[m4].z * (1.0 / 2e-4)) : 0.0;   // texture weight (mean sq. gradient)
                if (it > 0) {
                    float2 mdl = float2(a0 + a1 * X + a2 * Y + g * XX + h * XY, a3 + a4 * X + a5 * Y + A * (g * XY + h * YY));
#if DEPTH
                    mdl += w * (float2(tx, ty) + tz * float2(X, A * Y));
#endif
                    const float clipC = it == 1 ? 2.0 : (it == 2 ? 1.0 : 0.6);
                    const float u = length(f - mdl) / clipC;
                    const float t = saturate(1.0 - u * u);
                    e *= t * t;                                            // Tukey biweight
                }
                const float rs0 = XX * f.x + A * XY * f.y, rs1 = XY * f.x + A * YY * f.y;
#if DEPTH
                // (1, X, Y, w) | (XX, XY, Xw, YY) | (Yw, ww, XXX, XXY) | (XYY, wXX, wXY, wwX) | (YYY, wYY, wwY, d00) |
                // (d01, d02, d11, d12) | (d22, fx, X fx, Y fx) | (w fx, fy, X fy, Y fy) | (w fy, rs0, rs1, rs2) | (count)
                acc[0] += e * float4(1.0, X, Y, w);
                acc[1] += e * float4(XX, XY, X * w, YY);
                acc[2] += e * float4(Y * w, w * w, XX * X, XX * Y);
                acc[3] += e * float4(X * YY, w * XX, w * XY, w * w * X);
                acc[4] += e * float4(YY * Y, w * YY, w * w * Y, XX * XX + A2 * XX * YY);
                acc[5] += e * float4(XX * XY + A2 * XY * YY, w * (XX * X + A2 * X * YY), XX * YY + A2 * YY * YY, w * (XX * Y + A2 * YY * Y));
                acc[6] += e * float4(w * w * (XX + A2 * YY), f.x, X * f.x, Y * f.x);
                acc[7] += e * float4(w * f.x, f.y, X * f.y, Y * f.y);
                acc[8] += e * float4(w * f.y, rs0, rs1, w * (X * f.x + A * Y * f.y));
                acc[9].x += inside ? 1.0 : 0.0;
                acc[9].y += (inside && dv[m4] >= 0.0) ? 1.0 : 0.0;   // (points with depth)
#else
                // (1, X, Y, XX) | (XY, YY, XXX, XXY) | (XYY, YYY, d00, d01) | (d11, fx, X fx, Y fx) | (fy, X fy, Y fy, rs0) | (rs1, count)
                acc[0] += e * float4(1.0, X, Y, XX);
                acc[1] += e * float4(XY, YY, XX * X, XX * Y);
                acc[2] += e * float4(X * YY, YY * Y, XX * XX + A2 * XX * YY, XX * XY + A2 * XY * YY);
                acc[3] += e * float4(XX * YY + A2 * YY * YY, f.x, X * f.x, Y * f.x);
                acc[4] += e * float4(f.y, X * f.y, Y * f.y, rs0);
                acc[5].x += e * rs1;
                acc[5].y += inside ? 1.0 : 0.0;
#endif
            }
        }
        [unroll] for (uint k6 = 0; k6 < NV; ++k6) gs4[k6][gi] = acc[k6];
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint s = GT / 2; s > 0; s >>= 1) {
            if (gi < s) {
                [unroll] for (uint k7 = 0; k7 < NV; ++k7) gs4[k7][gi] += gs4[k7][gi + s];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (gi == 0) {
            float4 v[NV];
            [unroll] for (uint k8 = 0; k8 < NV; ++k8) v[k8] = gs4[k8][0];
            float B[NB * NB], Cx[NB * NS], Cy[NB * NS], D[NS * NS], rx[NB], ry[NB], rs[NS];
            float cnt;
#if DEPTH
            const float s1 = v[0].x, sX = v[0].y, sY = v[0].z, sw = v[0].w, sXX = v[1].x, sXY = v[1].y, sXw = v[1].z, sYY = v[1].w;
            const float sYw = v[2].x, sww = v[2].y, sXXX = v[2].z, sXXY = v[2].w, sXYY = v[3].x, swXX = v[3].y, swXY = v[3].z, swwX = v[3].w;
            const float sYYY = v[4].x, swYY = v[4].y, swwY = v[4].z;
            B[0] = s1;  B[1] = sX;   B[2] = sY;   B[3] = sw;
            B[4] = sX;  B[5] = sXX;  B[6] = sXY;  B[7] = sXw;
            B[8] = sY;  B[9] = sXY;  B[10] = sYY; B[11] = sYw;
            B[12] = sw; B[13] = sXw; B[14] = sYw; B[15] = sww;
            // b against (XX, XY, wX) and against A (XY, YY, wY)
            Cx[0] = sXX;  Cx[1] = sXY;  Cx[2] = sXw;
            Cx[3] = sXXX; Cx[4] = sXXY; Cx[5] = swXX;
            Cx[6] = sXXY; Cx[7] = sXYY; Cx[8] = swXY;
            Cx[9] = swXX; Cx[10] = swXY; Cx[11] = swwX;
            Cy[0] = A * sXY;  Cy[1] = A * sYY;  Cy[2] = A * sYw;
            Cy[3] = A * sXXY; Cy[4] = A * sXYY; Cy[5] = A * swXY;
            Cy[6] = A * sXYY; Cy[7] = A * sYYY; Cy[8] = A * swYY;
            Cy[9] = A * swXY; Cy[10] = A * swYY; Cy[11] = A * swwY;
            D[0] = v[4].w; D[1] = v[5].x; D[2] = v[5].y;
            D[3] = v[5].x; D[4] = v[5].z; D[5] = v[5].w;
            D[6] = v[5].y; D[7] = v[5].w; D[8] = v[6].x;
            rx[0] = v[6].y; rx[1] = v[6].z; rx[2] = v[6].w; rx[3] = v[7].x;
            ry[0] = v[7].y; ry[1] = v[7].z; ry[2] = v[7].w; ry[3] = v[8].x;
            rs[0] = v[8].y; rs[1] = v[8].z; rs[2] = v[8].w;
            cnt = v[9].x;
            if (it == 0) {   // does this frame have depth? Then the counts for the log
                // (none either where nearly all its points with depth are at the avatar shader's limit, the histogram's top
                // bin, alpha 252 to 254: the shader writes that everywhere when the camera's depth texture is missing, an
                // avatar without its depth light, and Unity's default reads as about 0.23 m)
                const bool atLimit = float(gsHist[63]) > DEPTH_LIMIT * 0.01 * max(v[9].y, 1.0);
                const bool noD = v[9].y < DEPTH_MIN * 0.01 * max(v[9].x, 1.0) || atLimit;
                gNoD = noD ? 1.0 : 0.0;
                const uint sb = z * DSTATS_STRIDE;
                DStats.Store4(sb, DStats.Load4(sb) + uint4(uint(v[9].x), uint(v[9].y), noD ? 0u : 1u, noD ? 1u : 0u));
                for (uint hb = 0; hb < 64; ++hb) DStats.Store(sb + 32 + hb * 4, DStats.Load(sb + 32 + hb * 4) + gsHist[hb]);
                Model.Store2(base + 52, asuint(float2(v[9].y / max(v[9].x, 1.0), noD ? 0.0 : 1.0)));
            }
#else
            const float s1 = v[0].x, sX = v[0].y, sY = v[0].z, sXX = v[0].w, sXY = v[1].x, sYY = v[1].y, sXXX = v[1].z, sXXY = v[1].w;
            const float sXYY = v[2].x, sYYY = v[2].y;
            B[0] = s1; B[1] = sX;  B[2] = sY;
            B[3] = sX; B[4] = sXX; B[5] = sXY;
            B[6] = sY; B[7] = sXY; B[8] = sYY;
            // b against (XX, XY) and against A (XY, YY)
            Cx[0] = sXX;  Cx[1] = sXY;
            Cx[2] = sXXX; Cx[3] = sXXY;
            Cx[4] = sXXY; Cx[5] = sXYY;
            Cy[0] = A * sXY;  Cy[1] = A * sYY;
            Cy[2] = A * sXXY; Cy[3] = A * sXYY;
            Cy[4] = A * sXYY; Cy[5] = A * sYYY;
            D[0] = v[2].z; D[1] = v[2].w;
            D[2] = v[2].w; D[3] = v[3].x;
            rx[0] = v[3].y; rx[1] = v[3].z; rx[2] = v[3].w;
            ry[0] = v[4].x; ry[1] = v[4].y; ry[2] = v[4].z;
            rs[0] = v[4].w; rs[1] = v[5].x;
            cnt = v[5].y;
#endif
            const float S = s1;
            const float reg = 1e-3 * S + 1e-6;
            B[1 * NB + 1] += reg; B[2 * NB + 2] += reg;
#if DEPTH
            // translation: a small ridge of its own, so that a flat depth (or none) leaves it at 0
            B[3 * NB + 3] += 1e-3 * B[3 * NB + 3] + 1e-6;
#endif
            bool ok = S > 4.0;
            float L[NB * NB];
            [unroll] for (uint q0 = 0; q0 < NB * NB; ++q0) L[q0] = 0.0;
            [unroll] for (uint j1 = 0; j1 < NB; ++j1) {   // Cholesky: B = L L^T
                float d = B[j1 * NB + j1];
                [unroll] for (uint k9 = 0; k9 < j1; ++k9) d -= L[j1 * NB + k9] * L[j1 * NB + k9];
                ok = ok && d > 1e-9 * S;
                const float ljj = sqrt(max(d, 1e-30));
                L[j1 * NB + j1] = ljj;
                [unroll] for (uint i1 = j1 + 1; i1 < NB; ++i1) {
                    float a = B[i1 * NB + j1];
                    [unroll] for (uint k10 = 0; k10 < j1; ++k10) a -= L[i1 * NB + k10] * L[j1 * NB + k10];
                    L[i1 * NB + j1] = a / ljj;
                }
            }
            // B^-1 rx, B^-1 ry, and B^-1 against each shared term's column of Cx and Cy
            float px[NB], py[NB], Px[NS * NB], Py[NS * NB];
            [unroll] for (uint i2 = 0; i2 < NB; ++i2) { px[i2] = rx[i2]; py[i2] = ry[i2]; }
            CholSolve(L, px);
            CholSolve(L, py);
            [unroll] for (uint k11 = 0; k11 < NS; ++k11) {
                float cx[NB], cy[NB];
                [unroll] for (uint i3 = 0; i3 < NB; ++i3) { cx[i3] = Cx[i3 * NS + k11]; cy[i3] = Cy[i3 * NS + k11]; }
                CholSolve(L, cx);
                CholSolve(L, cy);
                [unroll] for (uint i4 = 0; i4 < NB; ++i4) { Px[k11 * NB + i4] = cx[i4]; Py[k11 * NB + i4] = cy[i4]; }
            }
            // the shared terms: (D - Cx^T B^-1 Cx - Cy^T B^-1 Cy) s = rs - Cx^T B^-1 rx - Cy^T B^-1 ry
            float M[NS * NS], m[NS], sv[NS];
            [unroll] for (uint k12 = 0; k12 < NS; ++k12) {
                float a = rs[k12];
                [unroll] for (uint i5 = 0; i5 < NB; ++i5) a -= Cx[i5 * NS + k12] * px[i5] + Cy[i5 * NS + k12] * py[i5];
                m[k12] = a;
                sv[k12] = 0.0;
                [unroll] for (uint l12 = 0; l12 < NS; ++l12) {
                    float c = D[k12 * NS + l12];
                    [unroll] for (uint i6 = 0; i6 < NB; ++i6) c -= Cx[i6 * NS + k12] * Px[l12 * NB + i6] + Cy[i6 * NS + k12] * Py[l12 * NB + i6];
                    M[k12 * NS + l12] = c;
                }
            }
            // a small ridge on the shared terms: a flat depth, or too small an area to see the turn's curve, leaves them near 0
            [unroll] for (uint k13 = 0; k13 < NS; ++k13) M[k13 * NS + k13] += 1e-3 * M[k13 * NS + k13] + 1e-6 * S;
            {   // Cholesky of M (NS x NS), then solve
                float Lm[NS * NS];
                bool okM = true;
                [unroll] for (uint q1 = 0; q1 < NS * NS; ++q1) Lm[q1] = 0.0;
                [unroll] for (uint j2 = 0; j2 < NS; ++j2) {
                    float d = M[j2 * NS + j2];
                    [unroll] for (uint k14 = 0; k14 < j2; ++k14) d -= Lm[j2 * NS + k14] * Lm[j2 * NS + k14];
                    okM = okM && d > 0.0;
                    const float ljj = sqrt(max(d, 1e-30));
                    Lm[j2 * NS + j2] = ljj;
                    [unroll] for (uint i7 = j2 + 1; i7 < NS; ++i7) {
                        float a = M[i7 * NS + j2];
                        [unroll] for (uint k15 = 0; k15 < j2; ++k15) a -= Lm[i7 * NS + k15] * Lm[j2 * NS + k15];
                        Lm[i7 * NS + j2] = a / ljj;
                    }
                }
                [unroll] for (uint i8 = 0; i8 < NS; ++i8) {
                    float a = m[i8];
                    [unroll] for (uint k16 = 0; k16 < i8; ++k16) a -= Lm[i8 * NS + k16] * sv[k16];
                    sv[i8] = a / Lm[i8 * NS + i8];
                }
                [unroll] for (uint j3 = 0; j3 < NS; ++j3) {
                    const uint i9 = NS - 1 - j3;
                    float a = sv[i9];
                    [unroll] for (uint k17 = i9 + 1; k17 < NS; ++k17) a -= Lm[k17 * NS + i9] * sv[k17];
                    sv[i9] = a / Lm[i9 * NS + i9];
                }
                if (!okM) {
                    [unroll] for (uint k18 = 0; k18 < NS; ++k18) sv[k18] = 0.0;
                }
            }
            // the new parameters (kept as they were when there is too little structure for anything)
            // (worked out in registers and written once: FXC fails on writing groupshared in both branches)
            float th2[2 * NB + NS];
            [unroll] for (uint i10 = 0; i10 < NB; ++i10) {
                float ax = px[i10], ay = py[i10];
                [unroll] for (uint k19 = 0; k19 < NS; ++k19) { ax -= Px[k19 * NB + i10] * sv[k19]; ay -= Py[k19 * NB + i10] * sv[k19]; }
                th2[i10] = ok ? ax : (i10 == 0 ? rx[0] / max(S, 1e-3) : 0.0);   // (too little structure: translation only)
                th2[NB + i10] = ok ? ay : (i10 == 0 ? ry[0] / max(S, 1e-3) : 0.0);
            }
            [unroll] for (uint k20 = 0; k20 < NS; ++k20) th2[2 * NB + k20] = ok ? sv[k20] : 0.0;
            const bool upd = ok || S > 1e-3;
            [unroll] for (uint k21 = 0; k21 < 2 * NB + NS; ++k21) {
                th2[k21] = upd ? th2[k21] : gp[k21];
                gp[k21] = th2[k21];
            }
            if (it == 3) {
                Model.Store4(base, asuint(float4(th2[0], th2[1], th2[2], th2[NB])));
                Model.Store4(base + 16, asuint(float4(th2[NB + 1], th2[NB + 2], S, S / max(cnt, 1.0))));
#if DEPTH
                Model.Store3(base + 32, asuint(float3(th2[3], th2[NB + 3], th2[2 * NB + 2])));
#else
                Model.Store3(base + 32, asuint(float3(0.0, 0.0, 0.0)));
#endif
                Model.Store2(base + 44, asuint(float2(th2[2 * NB], th2[2 * NB + 1])));
#if FRAMES
                {   // the most the fit added to the poses' motion, where the fit is surest: round the middle of the cells
                    // it was made from, at their mean depth
                    const float mw = sw / max(s1, 1e-6), mX = sX / max(s1, 1e-6), mY = sY / max(s1, 1e-6);
                    float worst = 0.0;
                    [unroll] for (int gy = -1; gy <= 1; ++gy)
                        [unroll] for (int gx = -1; gx <= 1; ++gx) {
                            const float X = mX + 0.4 * gx, Y = mY + 0.4 * gy;
                            const float2 m = float2(th2[0] + th2[1] * X + th2[2] * Y + th2[2 * NB] * X * X + th2[2 * NB + 1] * X * Y,
                                                    th2[NB] + th2[NB + 1] * X + th2[NB + 2] * Y +
                                                        A * (th2[2 * NB] * X * Y + th2[2 * NB + 1] * Y * Y)) +
                                             mw * (float2(th2[3], th2[NB + 3]) + th2[2 * NB + 2] * float2(X, A * Y));
                            worst = max(worst, length(m));
                        }
                    RingAdvance(z, false, upd ? worst : 0.0, float2(th2[0], th2[NB]) + mw * float2(th2[3], th2[NB + 3]), mw,
                                gNoD != 0.0);
                }
#endif
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

#else
#define GT 256
groupshared float gs[13][GT];
groupshared float gm[6];

[numthreads(GT, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    uint z = gid.z;
    uint base = z * 64;
    if (Ctrl.Load(0) != 0) {
        if (gi < 16) Model.Store(base + gi * 4, 0u);
        return;
    }
    // The cells LK estimated (every Strides.x-th inside the region), of which every Strides.y-th:
    // at most ~12k per eye, since thousands of inliers already fix six parameters to well below
    // 0.01 px and this pass runs as a single group.
    uint gStep = max(Strides.y, 1u);
    uint stride = max(Strides.x, 1u) * gStep;
    uint cellsX = (LkCells.z + gStep - 1) / gStep, cellsY = (LkCells.w + gStep - 1) / gStep;
    uint total = cellsX * cellsY;
    uint perThread = (total + GT - 1) / GT;
    float2 half0 = 0.5 * float2(Size01.xy);
    // The previous frame's pyramid exists around where its region was: where the region moved on
    // since (eye tracking), what LK found compares with an older frame; leave those cells out.
    float2 prevLo = float2(UnpackOrg(Ctrl.Load(8))) * ScaleInfo.zw, prevHi = prevLo + float2(Region.zw) * ScaleInfo.zw;
    prevLo -= float(Strides.w) - 48.0;
    prevHi += float(Strides.w) - 48.0;
    if (gi < 6) gm[gi] = 0.0;
    GroupMemoryBarrierWithGroupSync();
    // cell i = gi + j * GT of the list is (i % cellsX, i / cellsX): stepped from gi's by GT's, without dividing
    const uint2 cStart = cellsX ? uint2(gi % cellsX, gi / cellsX) : uint2(0, 0);
    const uint2 cStep = cellsX ? uint2(GT % cellsX, GT / cellsX) : uint2(0, 0);

    [loop] for (uint it = 0; it < 4; ++it) {
        // sums kept in plain registers (an indexed array would spill to local memory)
        float4 accA = 0, accB = 0, accC = 0;
        float accN = 0;
        float a0 = gm[0], a1 = gm[1], a2 = gm[2], a3 = gm[3], a4 = gm[4], a5 = gm[5];
        // eight cells at a time, their loads in flight together: this pass is one group per eye, which
        // the GPU waits for (cells past the last one are not read, and count nothing, as before)
        uint2 ce = cStart;
        [loop] for (uint j0 = 0; j0 < perThread; j0 += 8) {
            float4 fv[8];
            uint2 cv[8];
            [unroll] for (uint k8 = 0; k8 < 8; ++k8) {
                cv[k8] = LkCells.xy + ce * stride;
                fv[k8] = gi + (j0 + k8) * GT < total ? FlowLoc.Load(int4(cv[k8], z, 0)) : 0.0;
                ce += cStep;
                if (ce.x >= cellsX) { ce.x -= cellsX; ce.y += 1u; }
            }
            [unroll] for (uint m8 = 0; m8 < 8; ++m8) {
                uint i = gi + (j0 + m8) * GT;
                uint2 cxy = cv[m8];
                float4 f = fv[m8];
                float2 c0 = (float2(cxy) + 0.5) * 8.0 - 0.5;
                float X = (c0.x - half0.x) / half0.x, Y = (c0.y - half0.y) / half0.y;
                bool inside = i < total && all(cxy < Size23.zw) && all(c0 >= 12.0) && all(c0 <= float2(Size01.xy) - 13.0) &&
                              all(c0 >= prevLo) && all(c0 <= prevHi);
                float w = inside ? saturate(f.z * (1.0 / 2e-4)) : 0.0;     // texture weight (mean sq. gradient)
                if (it > 0) {
                    float2 r = f.xy - float2(a0 + a1 * X + a2 * Y, a3 + a4 * X + a5 * Y);
                    float clipC = it == 1 ? 2.0 : (it == 2 ? 1.0 : 0.6);
                    float u = length(r) / clipC;
                    float t = saturate(1.0 - u * u);
                    w *= t * t;                                            // Tukey biweight
                }
                accA += w * float4(1.0, X, Y, X * X);
                accB += w * float4(X * Y, Y * Y, f.x, X * f.x);
                accC += w * float4(Y * f.x, f.y, X * f.y, Y * f.y);
                accN += inside ? 1.0 : 0.0;
            }
        }
        gs[0][gi] = accA.x; gs[1][gi] = accA.y; gs[2][gi] = accA.z; gs[3][gi] = accA.w;
        gs[4][gi] = accB.x; gs[5][gi] = accB.y; gs[6][gi] = accB.z; gs[7][gi] = accB.w;
        gs[8][gi] = accC.x; gs[9][gi] = accC.y; gs[10][gi] = accC.z; gs[11][gi] = accC.w;
        gs[12][gi] = accN;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint s = GT / 2; s > 0; s >>= 1) {
            if (gi < s) {
                [unroll] for (uint k3 = 0; k3 < 13; ++k3) gs[k3][gi] += gs[k3][gi + s];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (gi == 0) {
            float S = gs[0][0];
            float m00 = S, m01 = gs[1][0], m02 = gs[2][0], m11 = gs[3][0], m12 = gs[4][0], m22 = gs[5][0];
            float3 bx = float3(gs[6][0], gs[7][0], gs[8][0]), by = float3(gs[9][0], gs[10][0], gs[11][0]);
            float reg = 1e-3 * S + 1e-6;
            m11 += reg; m22 += reg;
            float c00 = m11 * m22 - m12 * m12, c01 = m02 * m12 - m01 * m22, c02 = m01 * m12 - m02 * m11;
            float c11 = m00 * m22 - m02 * m02, c12 = m01 * m02 - m00 * m12, c22 = m00 * m11 - m01 * m01;
            float det = m00 * c00 + m01 * c01 + m02 * c02;
            if (S > 4.0 && det > 1e-9 * S * S * S) {
                float inv = 1.0 / det;
                gm[0] = (c00 * bx.x + c01 * bx.y + c02 * bx.z) * inv;
                gm[1] = (c01 * bx.x + c11 * bx.y + c12 * bx.z) * inv;
                gm[2] = (c02 * bx.x + c12 * bx.y + c22 * bx.z) * inv;
                gm[3] = (c00 * by.x + c01 * by.y + c02 * by.z) * inv;
                gm[4] = (c01 * by.x + c11 * by.y + c12 * by.z) * inv;
                gm[5] = (c02 * by.x + c12 * by.y + c22 * by.z) * inv;
            } else if (S > 1e-3) {                                      // too little structure: translation only
                gm[0] = bx.x / S; gm[1] = 0; gm[2] = 0;
                gm[3] = by.x / S; gm[4] = 0; gm[5] = 0;
            }
            if (it == 3) {
                Model.Store4(base, asuint(float4(gm[0], gm[1], gm[2], gm[3])));
                Model.Store4(base + 16, asuint(float4(gm[4], gm[5], S, S / max(gs[12][0], 1.0))));
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
}
#endif   // HMODEL

// =============================================================================================
#elif TPASS == TP_REFINE

// Final flow per grid cell: the global model unless a local candidate explains the frame clearly
// better (moving objects, parallax). Also rates how well the chosen motion explains the frame,
// relative to local contrast; the accumulation trusts history only where this is good.
Texture2DArray<float4>   FlowLoc : register(t0);
ByteAddressBuffer        Model : register(t1);
Texture2DArray<float4>   FlowPrev : register(t2);
Texture2DArray<float4>   Pack1 : register(t3);
Texture2DArray<float>    Prev1 : register(t4);
ByteAddressBuffer        Ctrl : register(t5);
RWTexture2DArray<float4> Flow2 : register(u0);     // dx, dy (L0 px), confidence, 1 = global
#if DEPTH
Texture2DArray<float4>   Src : register(t6);       // its alpha: inverse depth (the global model's parallax)
#endif
#if ORACLE
// per output pixel: xy where its point was last frame minus where it is now (output px), z 1 = it was seen then
Texture2DArray<float4>   Oracle : register(t7);
#endif

#if FRAMES
#ifndef FR_DRIFT     // hundredths of an input px a frame: a cell whose own motion is this far from the head's is moving
#define FR_DRIFT 50  // by itself (slower things show in RINGCELL's slide within a few frames)
#endif
Texture2DArray<uint>     Slide : register(t7);     // RINGCELL's: how far the oldest kept frame's picture is off, per L3 cell
#ifndef FR_CELL      // hundredths of PoseInfo.w (framesFit): up to this slide a cell is put together from the frames in full,
#define FR_CELL 100
#endif
#ifndef FR_SOFT      // ... and from this many hundredths of that on, not at all (in between, in part)
#define FR_SOFT 200
#endif
#ifndef FR_DILATE    // 1 = a cell goes by the largest slide of itself and the four next to it (a slow thing's rim: its
#define FR_DILATE 1  // cell's window is half background)
#endif
#ifndef FR_FIT0      // hundredths of an input px a frame: where the fit adds this much to the poses' motion the frames
#define FR_FIT0 10   // still count in full,
#endif
#ifndef FR_FIT1      // ... and from this much on not at all
#define FR_FIT1 20
#endif
float CellSlide(int2 c3, uint z)
{
    const uint v = Slide.Load(int4(c3, z, 0));
    return length(float2(f16tof32(v), f16tof32(v >> 16)));
}
#endif

#define RR 2                                         // 5x5 window at L1

static int2 gCtr;
static uint gZ;
static float2 gInv;

// The windows of a group's 8x8 cells (L1 centres 2 px apart) overlap: their packs (I, dI/dx, dI/dy)
// come from one groupshared tile, loaded once, as half floats (which is how they are stored).
#define RTW (2 * 7 + 1 + 2 * RR)                     // 19: the centres' span and the window
groupshared uint2 sR[RTW * RTW];
static int2 gROrg;                                   // the L1 pixel at sR[0]

// the pack at L1 pixel gCtr + o (clamped to the level)
float3 Pk(int2 o)
{
    const int2 t = gCtr + o - gROrg;
    const uint2 h = sR[t.y * RTW + t.x];
    return float3(f16tof32(h.x), f16tof32(h.x >> 16), f16tof32(h.y));
}

float Cost(float2 dL1)
{
    float r = 0;
    [unroll] for (int oy = -RR; oy <= RR; ++oy)
        [unroll] for (int ox = -RR; ox <= RR; ++ox) {
            int2 x = clamp(gCtr + int2(ox, oy), 0, int2(Size01.zw) - 1);
            float T = Pk(int2(ox, oy)).x;
            float P = Prev1.SampleLevel(LinearClamp, float3((float2(x) + dL1 + 0.5) * gInv, gZ), 0);
            r += abs(T - P);
        }
    return r * (1.0 / ((2 * RR + 1) * (2 * RR + 1)));
}

float2 Lk(float2 d, uint iters)
{
    [loop] for (uint it = 0; it < iters; ++it) {
        float3 G = 0;
        float2 b = 0;
        [unroll] for (int oy = -RR; oy <= RR; ++oy)
            [unroll] for (int ox = -RR; ox <= RR; ++ox) {
                int2 x = clamp(gCtr + int2(ox, oy), 0, int2(Size01.zw) - 1);
                float3 pk = Pk(int2(ox, oy));
                float P = Prev1.SampleLevel(LinearClamp, float3((float2(x) + d + 0.5) * gInv, gZ), 0);
                G += float3(pk.y * pk.y, pk.y * pk.z, pk.z * pk.z);
                b += pk.yz * (pk.x - P);
            }
        G.xz += Tune1.y;
        float det = G.x * G.z - G.y * G.y;
        float2 delta = float2(G.z * b.x - G.y * b.y, G.x * b.y - G.y * b.x) / max(det, 1e-12);
        float m = length(delta);
        if (m > 0.5) delta *= 0.5 / m;
        d += delta;
    }
    return d;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    // the group's packs (L1 centres 2 * cell + 1), loaded by every thread before any leaves
    gROrg = 2 * int2(RefCells.xy + gid.xy * 8u) + 1 - RR;
    for (uint k = gi; k < RTW * RTW; k += 64) {
        const float3 v = Pack1.Load(int4(clamp(gROrg + int2(k % RTW, k / RTW), 0, int2(Size01.zw) - 1), tid.z, 0)).xyz;
        sR[k] = uint2(f32tof16(v.x) | (f32tof16(v.y) << 16), f32tof16(v.z));
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(tid.xy >= RefCells.zw)) return;
    uint3 id = uint3(RefCells.xy + tid.xy, tid.z);                 // L2 cell (only the region's)
    if (any(id.xy >= Size23.xy)) return;
    if (Ctrl.Load(0) != 0) { Flow2[id] = 0; return; }
    if (DebugFlow.z != 0) { Flow2[id] = float4(DebugFlow.xy, 1, 1); return; }

    gZ = id.z;
    gInv = 1.0 / float2(Size01.zw);
    float2 c0 = (float2(id.xy) + 0.5) * 4.0 - 0.5;
    float2 c1 = (c0 + 0.5) * 0.5 - 0.5;
    gCtr = int2(floor(c1 + 0.5));

    // global model at this point
#if HMODEL
    float wd = 0.0;
#if DEPTH
    {   // the head's movement at this cell's depth
        const int2 p = clamp(int2(floor(c0 + 0.5)), 0, int2(Size01.xy) - 1);
        wd = Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), id.z + Misc.x, 0)).a;
        if (!HasDepth(wd) || asfloat(Model.Load(id.z * 64 + 56)) == 0.0) wd = 0.0;   // (no depth here, or this frame: as without)
    }
#endif
    const float2 gv = HeadModel(Model, c0, wd, id.z);
#else
    uint base = id.z * 64;
    float4 m0 = asfloat(Model.Load4(base));
    float2 m1 = asfloat(Model.Load2(base + 16));
    float2 half0 = 0.5 * float2(Size01.xy);
    float X = (c0.x - half0.x) / half0.x, Y = (c0.y - half0.y) / half0.y;
    float2 gv = float2(m0.x + m0.y * X + m0.z * Y, m0.w + m1.x * X + m1.y * Y);
#endif

    // window statistics (local contrast) for normalising residuals
    float s1 = 0, s2 = 0;
    [unroll] for (int oy = -RR; oy <= RR; ++oy)
        [unroll] for (int ox = -RR; ox <= RR; ++ox) {
            float T = Pk(int2(ox, oy)).x;
            s1 += T; s2 += T * T;
        }
    float n = (2 * RR + 1) * (2 * RR + 1);
    float sigma = sqrt(max(s2 / n - (s1 / n) * (s1 / n), 0.0));

#if ORACLE & 1
    {   // the true motion at the cell's centre, rated as any motion is
        const int2 qo = clamp(int2(floor((c0 + 0.5) * ScaleInfo.xy)), 0, int2(Size4Out.zw) - 1);
        const float2 dT = Oracle.Load(int4(qo, id.z + Misc.x, 0)).xy * ScaleInfo.zw;   // (its slices are the source's)
        Flow2[id] = float4(dT, saturate(2.0 - 2.0 * (Cost(dT * 0.5) / (sigma + 0.004)) / Tune0.z), 1.0);
        return;
    }
#endif
    float costG = Cost(gv * 0.5);
    float rnG = costG / (sigma + 0.004);
    float2 d = gv;
    float isGlobal = 1.0;
    // Normalised residual: ~0.3-0.6 when the motion is right (interpolation, aliasing), ~1.4 when
    // it is unrelated. Confidence 1 below 0.5 * residualTol, 0 at residualTol.
    float conf = saturate(2.0 - 2.0 * rnG / Tune0.z);
#if LOCAL
#if DEPTH
    // With depth the global model is right for everything that doesn't move on its own (parallax
    // included), so a well-determined local flow that disagrees with it here is something moving,
    // even where the model's residual is low (a periodic or plain moving thing can look fitted at a
    // wrong offset). Then the local motion needs only to fit better, not clearly better, and if the
    // checks doubt it, the model isn't trusted either.
    bool disagree;
    {
        const float4 lf = FlowLoc.Load(int4(min(int2(id.xy >> 1), int2(Size23.zw) - 1), id.z, 0));
        disagree = lf.z > 2e-4 && length(lf.xy - gv) > Tune3.y;
    }
    if (rnG > Tune2.y || disagree) {
#else
    const bool disagree = false;
    if (rnG > Tune2.y) {
#endif
        // The global model does not explain this cell: independent motion or parallax. Look for
        // a local motion, but trust it only as far as localTrust allows (periodic or aliased
        // texture can match at a wrong offset, which colour clamping cannot catch).
        int2 gmax = int2(Size23.zw) - 1;                          // local flow lives on the L3 grid
        int2 lc = min(int2(id.xy >> 1), gmax);
        float2 cand[6];
        cand[0] = FlowLoc.Load(int4(lc, id.z, 0)).xy;
        cand[1] = FlowLoc.Load(int4(clamp(lc + int2(-1, 0), 0, gmax), id.z, 0)).xy;
        cand[2] = FlowLoc.Load(int4(clamp(lc + int2(1, 0), 0, gmax), id.z, 0)).xy;
        cand[3] = FlowLoc.Load(int4(clamp(lc + int2(0, -1), 0, gmax), id.z, 0)).xy;
        cand[4] = FlowLoc.Load(int4(clamp(lc + int2(0, 1), 0, gmax), id.z, 0)).xy;
        cand[5] = FlowPrev.Load(int4(id.xy, id.z, 0)).xy;
        float best = 1e9;
        float2 bd = gv;
        [unroll] for (uint k = 0; k < 6; ++k) {
            float c = Cost(cand[k] * 0.5);
            if (c < best) { best = c; bd = cand[k]; }
        }
        if (best < (disagree ? 1.0 : Tune2.z) * costG && length(bd - gv) > 0.3) {
            float2 r = Lk(bd * 0.5, 2) * 2.0;
            float cr = Cost(r * 0.5);
            if (cr < best) { bd = r; best = cr; }
            const float confG = conf;
            d = bd;
            isGlobal = 0.0;
            conf = Tune2.x * saturate(2.0 - 2.0 * (best / (sigma + 0.004)) / Tune0.z);
            // Is this motion real? A match alone isn't proof: aliased or periodic texture matches at
            // wrong offsets, and along an edge or stripes only the motion across them is measured.
            uint checks = uint(Tune3.x + 0.5);
            float tol = Tune3.y;
            if (checks & 1u) {   // well determined: the window has texture in two directions
                float3 G = 0;
                [unroll] for (int oy = -RR; oy <= RR; ++oy)
                    [unroll] for (int ox = -RR; ox <= RR; ++ox) {
                        float2 gr = Pk(int2(ox, oy)).yz;
                        G += float3(gr.x * gr.x, gr.x * gr.y, gr.y * gr.y);
                    }
                float tr = G.x + G.z, disc = sqrt(max(tr * tr - 4.0 * (G.x * G.z - G.y * G.y), 0.0));
                float lmin = 0.5 * (tr - disc), lmax = 0.5 * (tr + disc);
                float ratio = lmin / max(lmax, 1e-9);
                conf *= saturate((ratio - 0.5 * Tune3.z) / (0.5 * Tune3.z));
            }
            if (checks & 2u) {   // neighbours: a moving thing moves as a whole (two of four agree)
                float agree = 0;
                [unroll] for (uint k = 1; k < 5; ++k) agree += length(cand[k] - d) < tol ? 1.0 : 0.0;
                conf *= saturate(agree - 1.0);
            }
            if (checks & 4u) {   // last frame: it was moving like this already (here or next door)
                float m = 1e9;
                m = min(m, length(FlowPrev.Load(int4(id.xy, id.z, 0)).xy - d));
                m = min(m, length(FlowPrev.Load(int4(clamp(int2(id.xy) + int2(-1, 0), 0, int2(Size23.xy) - 1), id.z, 0)).xy - d));
                m = min(m, length(FlowPrev.Load(int4(clamp(int2(id.xy) + int2(1, 0), 0, int2(Size23.xy) - 1), id.z, 0)).xy - d));
                m = min(m, length(FlowPrev.Load(int4(clamp(int2(id.xy) + int2(0, -1), 0, int2(Size23.xy) - 1), id.z, 0)).xy - d));
                m = min(m, length(FlowPrev.Load(int4(clamp(int2(id.xy) + int2(0, 1), 0, int2(Size23.xy) - 1), id.z, 0)).xy - d));
                conf *= m < tol ? 1.0 : 0.0;
            }
            // a local motion the checks doubt is worth no more than the global model here (bit 16:
            // nothing: the global model has already failed)
            if (checks != 0u && conf < confG) {
                bool still = true;   // bit 32: back to the global model only where this cell followed it last frame
                if (checks & 32u) still = length(FlowPrev.Load(int4(id.xy, id.z, 0)).xy - gv) < tol;
                d = gv;
                conf = ((checks & 16u) || !still || disagree) ? 0.0 : confG;
                isGlobal = 1.0;
            }
        } else if (uint(Tune3.x + 0.5) & 8u) {
            conf = 0.0;   // bit 8: no local motion found where the global model fails: no history, as with localTrust 0
        }
    }
#else
    // localTrust = 0: history is not used where the global model fails, whatever the local motion
    // is, so finding it would change nothing in the output.
    if (rnG > Tune2.y) { conf = 0.0; isGlobal = 0.0; }
#endif
#if FRAMES
    // [temporal] frames: how far a cell that follows the head is for the frames, in the flow's fourth place: 1 all of
    // them, down to 0.75 none (anything above 0.5 follows the head, as far as the history goes). The history takes one
    // frame's error at a time; frames kept for many frames add theirs up, so they ask more.
    if (isGlobal > 0.5) {
        // Not a cell whose own well-determined motion is not quite the model's (something swaying slowly) ...
        const float4 lfd = FlowLoc.Load(int4(min(int2(id.xy >> 1), int2(Size23.zw) - 1), id.z, 0));
        if (lfd.z > 2e-4 && length(lfd.xy - gv) > FR_DRIFT * 0.01) isGlobal = 0.75;
        // ... or not the poses' alone, without the fit, which the frames go by (the fit took up walking or turning with
        // the stick).
        const float2 pmv = PoseMotion(c0, wd, id.z);
        if (lfd.z > 2e-4 && length(lfd.xy - pmv) > FR_DRIFT * 0.01) isGlobal = 0.75;
        // Less of one where the fit adds to the poses' motion, whatever the cell itself shows: a cell too fine or too
        // plain for its own motion to be measured moves as the fit learnt from the others.
        const float fitw = saturate((FR_FIT1 * 0.01 - length(gv - pmv)) / max((FR_FIT1 - FR_FIT0) * 0.01, 1e-6));
        // And less of one where the oldest kept frame's picture is not where the poses put it (RINGCELL): what moves
        // too slowly for one frame's motion to show it (a slow avatar, a video on a wall, the stick barely pushed).
        if (isGlobal > 0.9) {
            const int2 lo3 = int2(RefCells.xy >> 1), hi3 = min(int2((RefCells.xy + RefCells.zw - 1u) >> 1), int2(Size23.zw) - 1);
            const int2 c3 = clamp(int2(id.xy >> 1), lo3, hi3);
            float sl = CellSlide(c3, id.z);
#if FR_DILATE
            sl = max(sl, CellSlide(clamp(c3 + int2(-1, 0), lo3, hi3), id.z));
            sl = max(sl, CellSlide(clamp(c3 + int2(1, 0), lo3, hi3), id.z));
            sl = max(sl, CellSlide(clamp(c3 + int2(0, -1), lo3, hi3), id.z));
            sl = max(sl, CellSlide(clamp(c3 + int2(0, 1), lo3, hi3), id.z));
#endif
            const float t0 = PoseInfo.w * (FR_CELL * 0.01), t1 = t0 * (FR_SOFT * 0.01);
            isGlobal = 0.75 + 0.25 * min(fitw, saturate((t1 - sl) / max(t1 - t0, 1e-6)));
        }
    }
#endif
    Flow2[id] = float4(d, conf, isGlobal);
}

// =============================================================================================
#elif TPASS == TP_ACCUM

Texture2DArray<float4>   Src : register(t0);
Texture2DArray<float4>   Flow2 : register(t1);
Texture2DArray<float4>   Hist : register(t2);
ByteAddressBuffer        Ctrl : register(t3);
RWTexture2DArray<float4> HistOut : register(u0);

#define TILE 20
groupshared float3 sIn[TILE * TILE];

#if DEPTH
// [temporal] depth=alpha. Where the cells round a pixel follow the head (the global model), its own
// depth gives its motion, so near and far things on either side of an edge each move their own way.
// A second history holds the depth each history pixel was made at: history whose depth doesn't match
// this pixel's was made of something else (what was in front of this point then), and is dropped.
ByteAddressBuffer          Model : register(t4);
Texture2DArray<float>      DHist : register(t5);
RWTexture2DArray<float>    DHistOut : register(u1);
groupshared float sD[TILE * TILE];
#if !HMODEL
#error depth=alpha comes with the head model (HMODEL)
#endif
#endif
#if ORACLE
// per output pixel: xy where its point was last frame minus where it is now (output px), z 1 = it was seen then
Texture2DArray<float4>     Oracle : register(t7);
#endif
#if ORACLE & 4
#define JITTER DebugFlow.xy          // the camera's shift in this frame (input px); the output is at the unshifted camera
#endif
#if FRAMES
// [temporal] frames: the frames themselves in place of the history. The last PoseInfo.z frames of this eye are
// kept (Ring: colour as the passes read it, alpha the inverse depth) with each frame's eye pose (Cams). For an
// output pixel whose cell follows the head: its point from this frame's depth along its own ray, that point's
// place in each kept frame by the poses, and, where that frame's depth there agrees (the point was seen), the
// frame's own pixels round the place, each weighted by its distance from it. No history is resampled frame after
// frame, so nothing blurs with age. The history carries on beside it and takes over where the frames don't serve:
// moving things, edges between near and far, points the kept frames don't show, and whenever the kept frames were
// dropped (GLOBAL: the poses didn't explain the picture's motion).
#if !DEPTH
#error frames needs the depth variants
#endif
Texture2DArray<float4>     Ring : register(t6);
ByteAddressBuffer          Cams : register(t7);
#define FR_MAX 16
#ifndef FR_MIN
#define FR_MIN 3            // frames that must show the point before they count against the history
#endif
#define FR_SIGMA 0.3        // the weight's width: a Gaussian's sigma, output px
#ifndef FR_CLAMP            // the gathered colour is held to the range of this frame's 3 x 3 pixels round the output pixel,
#define FR_CLAMP 50         // widened by this many hundredths of that range: what changes on a surface that stands still
#endif                      // (a video on a wall) must not trail behind. Negative: not held.
groupshared float4 sCam[FR_MAX * 3];
groupshared uint4 sCamInfo[FR_MAX];
#endif

float3 ToYCoCg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 FromYCoCg(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }

// Lanczos2 without trigonometry: its zeros (single at 1, double at 2) times a quadratic fitted to
// the rest; within 0.005 of the real kernel everywhere.
float Lanczos2(float x)
{
    float t = min(x * x, 4.0);
    float b = 1.0 - 0.25 * t;
    return (1.0 - t) * (b * b) * (1.0 + t * (-0.52247 + 0.085085 * t));
}

// Catmull-Rom with 5 bilinear taps (corner taps dropped); alpha = bilinear accumulation weight.
// pos is in history (region) pixels.
float4 SampleHistoryCR(float2 pos, uint z)
{
    float2 inv = 1.0 / float2(Region.zw);
    float2 t = pos - 0.5;
    float2 tc = floor(t);
    float2 f = t - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 p0 = (tc - 0.5) * inv;
    float2 p3 = (tc + 2.5) * inv;
    float2 p12 = (tc + 0.5 + w2 / w12) * inv;
    float4 ctr = Hist.SampleLevel(LinearClamp, float3(p12, z), 0);
    float3 c = ctr.rgb * (w12.x * w12.y);
    float ws = w12.x * w12.y;
    c += Hist.SampleLevel(LinearClamp, float3(p12.x, p0.y, z), 0).rgb * (w12.x * w0.y); ws += w12.x * w0.y;
    c += Hist.SampleLevel(LinearClamp, float3(p0.x, p12.y, z), 0).rgb * (w0.x * w12.y); ws += w0.x * w12.y;
    c += Hist.SampleLevel(LinearClamp, float3(p3.x, p12.y, z), 0).rgb * (w3.x * w12.y); ws += w3.x * w12.y;
    c += Hist.SampleLevel(LinearClamp, float3(p12.x, p3.y, z), 0).rgb * (w12.x * w3.y); ws += w12.x * w3.y;
    return float4(c / ws, ctr.a);
}

float SincPi(float x)
{
    x *= 3.14159265;
    return abs(x) < 1e-4 ? 1.0 : sin(x) / x;
}

// Lanczos-3 (6x6 texels): keeps more of the finest detail through each frame's resampling than
// Catmull-Rom. The history is resampled every frame, so what each resampling softens adds up; on
// the test scene this is worth +0.6 dB overall and +1.4 dB on detail above the input's Nyquist limit.
float4 SampleHistoryL3(float2 pos, uint z)
{
    float2 t = pos - 0.5;
    int2 tc = int2(floor(t));
    float2 f = t - float2(tc);
    float wx[6], wy[6];
    float sx = 0, sy = 0;
    [unroll] for (int k = 0; k < 6; ++k) {
        float dx = f.x - float(k - 2), dy = f.y - float(k - 2);
        wx[k] = SincPi(dx) * SincPi(dx / 3.0);
        wy[k] = SincPi(dy) * SincPi(dy / 3.0);
        sx += wx[k];
        sy += wy[k];
    }
    int2 mx = int2(Region.zw) - 1;
    float3 c = 0;
    [unroll] for (int j = 0; j < 6; ++j) {
        float3 row = 0;
        [unroll] for (int i = 0; i < 6; ++i) row += Hist.Load(int4(clamp(tc + int2(i - 2, j - 2), 0, mx), z, 0)).rgb * wx[i];
        c += row * wy[j];
    }
    float a = Hist.SampleLevel(LinearClamp, float3(pos / float2(Region.zw), z), 0).a;
    return float4(c / (sx * sy), a);
}

float4 SampleHistory(float2 pos, uint z)
{
#if SHARPHIST
    return SampleHistoryL3(pos, z);
#else
    return SampleHistoryCR(pos, z);
#endif
}

void Accumulate(int2 q, int2 i0, uint z, bool first, int2 org, int2 prevOrg)
{
#if ORACLE & 4
    float2 u = (float2(q) + 0.5) * ScaleInfo.zw - 0.5 - JITTER;
#else
    float2 u = (float2(q) + 0.5) * ScaleInfo.zw - 0.5;        // input pixel coordinates
#endif
    int2 n = int2(floor(u + 0.5));
    float2 o = u - float2(n);

    float3 sum = 0, m1 = 0, m2 = 0, ymin = 1e5, ymax = -1e5;
    float wsum = 0;
    float lx[3], ly[3];                                        // separable: 6 kernel evaluations, not 18
    [unroll] for (int k = 0; k < 3; ++k) { lx[k] = Lanczos2(float(k - 1) - o.x); ly[k] = Lanczos2(float(k - 1) - o.y); }
    [unroll] for (int ky = -1; ky <= 1; ++ky)
        [unroll] for (int kx = -1; kx <= 1; ++kx) {
            int2 t = n + int2(kx, ky) - i0;
            float3 c = sIn[t.y * TILE + t.x];
            float w = lx[kx + 1] * ly[ky + 1];
            sum += c * w;
            wsum += w;
            float3 y = ToYCoCg(c);
            m1 += y;
            m2 += y * y;
            ymin = min(ymin, y);
            ymax = max(ymax, y);
        }
    // de-ring the Lanczos result against the 2x2 inputs that surround this output pixel
    int2 f = int2(floor(u)) - i0;
    float3 a0 = sIn[f.y * TILE + f.x], a1 = sIn[f.y * TILE + f.x + 1];
    float3 a2 = sIn[(f.y + 1) * TILE + f.x], a3 = sIn[(f.y + 1) * TILE + f.x + 1];
    float3 cur = clamp(sum / wsum, min(min(a0, a1), min(a2, a3)), max(max(a0, a1), max(a2, a3)));

    // how directly this frame measured this output pixel: 1 on top of an input sample
    float wNew = max(exp(-dot(o, o) / (2.0 * Tune0.w * Tune0.w)), Tune1.x);
    float3 outC = cur;
    float outW = wNew;
#if DEPTH
    const float wPix = sD[(n.y - i0.y) * TILE + (n.x - i0.x)];   // this pixel's depth: the nearest input pixel's
    // (none there, or none this frame: no motion by depth, no history dropped by depth, nothing gathered by it)
    const bool dKnown = HasDepth(wPix) && asfloat(Model.Load(z * 64 + 56)) != 0.0;
    // Its motion goes by the nearest surface among the 3 x 3 input pixels round it (FSR 2's dilated depth): where surfaces at
    // different distances meet, the nearer one's, which is what moves the edge. The history's depth check, the depth
    // history and the kept frames stay with the pixel's own. (Measured 2026-12-03, pose scene, five head paths: edges +0.67
    // dB, whole +0.13 with frames=8, +0.10 without; with the owner's settings edges +0.12, whole +0.02. The history checked
    // by the dilated depth as well lost 0.09 at edges with those settings; the kept frames by it changed nothing.)
    float wMot = HasDepth(wPix) ? wPix : 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            const float dv = sD[(n.y - i0.y + dy) * TILE + (n.x - i0.x + dx)];
            if (HasDepth(dv)) wMot = max(wMot, dv);
        }
    if (!(wMot > 0.0)) wMot = wPix;
    const bool mKnown = HasDepth(wMot) && asfloat(Model.Load(z * 64 + 56)) != 0.0;
#endif

    if (!first) {
        float4 fl = Flow2.SampleLevel(LinearClamp, float3((u + 0.5) * 0.25 / float2(Size23.xy), z), 0);
#if DEPTH
        {
            const int2 cn = clamp(int2(floor((u + 0.5) * 0.25)), 0, int2(Size23.xy) - 1);
            if (mKnown && Flow2.Load(int4(cn, z, 0)).w > 0.5) fl.xy = HeadModel(Model, u, wMot, z);
        }
#endif
#if ORACLE & 3
        {
            const float4 orc = Oracle.Load(int4(q, z + Misc.x, 0));   // (its slices are the source's)
#if ORACLE & 1
            fl.xy = orc.xy * ScaleInfo.zw;
#endif
#if ORACLE & 2
            fl.z = orc.z;
#endif
        }
#endif
        // where this pixel was last frame, in the history's pixels (made at last frame's region)
        float2 qp = (float2(q - prevOrg) + 0.5) + fl.xy * ScaleInfo.xy;
        if (all(qp >= 0.0) && all(qp <= float2(Region.zw))) {
            float4 h = SampleHistory(qp, z);
            float W = min(h.a, Tune0.x) * fl.z;     // flow confidence
#if DEPTH
            {   // something else was there: none of the four history pixels round it was made at this depth
                const float4 dh = DHist.GatherRed(LinearClamp, float3(qp / float2(Region.zw), z));
                const float tol = 0.1 * wPix + 2.5 / 255.0;
                if (dKnown && !any(abs(dh - wPix) <= tol || dh < 0.0)) W = 0.0;   // (history made without depth: kept)
            }
#endif
            float3 mu = m1 * (1.0 / 9.0);
            float3 sigma = sqrt(max(m2 * (1.0 / 9.0) - mu * mu, 0.0));
            float3 ext = Tune0.y * sigma + 1.0 / 512.0;
            float3 bmin = max(mu - ext, ymin), bmax = min(mu + ext, ymax);
            float3 hy = ToYCoCg(h.rgb);
            // clip towards the neighbourhood mean (Salvi / Playdead)
            float3 ctrB = 0.5 * (bmin + bmax);
            float3 halfB = max(0.5 * (bmax - bmin), 1.0 / 1024.0);
            float3 r = hy - ctrB;
            float k = max(max(abs(r.x) / halfB.x, abs(r.y) / halfB.y), abs(r.z) / halfB.z);
#if ORACLE & 8
            float3 hc = hy;
#else
            float3 hc = (k > 1.0) ? ctrB + r / k : hy;
            // history far outside the plausible range: disocclusion or bad motion -> forget it
            W *= saturate(1.0 + Tune1.w * (1.0 - k));
#endif
            float a = wNew / (W + wNew);
            outC = lerp(FromYCoCg(hc), cur, a);
            outW = W + wNew;
        }
    }
#if FRAMES
    {
        const int2 cn = clamp(int2(floor((u + 0.5) * 0.25)), 0, int2(Size23.xy) - 1);
        const uint nk = min(uint(PoseInfo.z), uint(FR_MAX));
        const uint head = Cams.Load(z * CAM_STRIDE);
        // not where surfaces at different distances meet: the nearest input pixel's depth is not this pixel's there
        float dmin = wPix, dmax = wPix;
        [unroll] for (int ey = -1; ey <= 1; ++ey)
            [unroll] for (int ex = -1; ex <= 1; ++ex) {
                const float dv = sD[(n.y - i0.y + ey) * TILE + (n.x - i0.x + ex)];
                dmin = min(dmin, dv);
                dmax = max(dmax, dv);
            }
        const bool plain = dmax - dmin <= 0.1 * wPix + 2.5 / 255.0;
        // (this frame's slot is usable: the poses came; the cell follows the head and doesn't drift)
        const float fw = saturate((Flow2.Load(int4(cn, z, 0)).w - 0.75) * 4.0);   // (REFINE: how far the frames hold here)
        if (dKnown && plain && sCamInfo[head].x != 0u && fw > 0.0) {
            const float4 pj = z == 0 ? Proj0 : Proj1;
            const float4 e0 = z == 0 ? EyePose0[0] : EyePose1[0], e1 = z == 0 ? EyePose0[1] : EyePose1[1],
                         e2 = z == 0 ? EyePose0[2] : EyePose1[2];
            // this pixel's point: its depth along its own ray, into the tracking space
            const float2 tt = (u + 0.5) / float2(Size01.xy);
            const float3 dc = float3(pj.x + tt.x * (pj.y - pj.x), pj.w - tt.y * (pj.w - pj.z), -1.0) *
                              (PoseInfo.y / max(wPix, 0.5 / 255.0));
            const float3 X = float3(dot(e0.xyz, dc) + e0.w, dot(e1.xyz, dc) + e1.w, dot(e2.xyz, dc) + e2.w);
            const float inv2s2 = 1.0 / (2.0 * FR_SIGMA * FR_SIGMA);
            float3 gSum = 0.0;
            float gW = 0.0;
            uint gN = 0;
            [loop] for (uint k = 0; k < nk; ++k) {
                const uint4 info = sCamInfo[k];
                if (info.x == 0u) continue;
                const float4 c0 = sCam[k * 3], c1 = sCam[k * 3 + 1], c2 = sCam[k * 3 + 2];
                const float3 dX = X - float3(c0.w, c1.w, c2.w);
                const float3 xc = float3(c0.x * dX.x + c1.x * dX.y + c2.x * dX.z, c0.y * dX.x + c1.y * dX.y + c2.y * dX.z,
                                         c0.z * dX.x + c1.z * dX.y + c2.z * dX.z);   // into that frame's eye space
                if (xc.z > -1e-3) continue;
                const float2 tp = xc.xy / -xc.z;
                // the point's place in that frame (input px, pixel centres at + 0.5), within the part that was kept
                const float2 sp = float2((tp.x - pj.x) / (pj.y - pj.x), (pj.w - tp.y) / (pj.w - pj.z)) * float2(Size01.xy);
                const float2 lo = float2(UnpackOrg(info.z)), hi = float2(UnpackOrg(info.w));
                if (any(sp < lo + 0.5) || any(sp >= hi - 0.5)) continue;
                const uint slice = z * nk + k;
                const float want = PoseInfo.y / -xc.z;
                const int2 klo = int2(UnpackOrg(info.z));   // (the ring holds the kept part from its first pixel on)
                if (abs(Ring.Load(int4(int2(floor(sp)) - klo, slice, 0)).a - want) > 1.5 / 255.0 + 0.02 * want) continue;   // (something else was seen there)
                ++gN;
                const int2 b0 = int2(floor(sp - 0.5));
                [unroll] for (int j = 0; j < 4; ++j) {   // the 2 x 2 pixels round the place
                    const int2 pi = b0 + int2(j & 1, j >> 1);
                    const float2 dd = (float2(pi) + 0.5 - sp) * ScaleInfo.xy;
                    const float w = exp(-dot(dd, dd) * inv2s2);
                    gSum += w * Ring.Load(int4(pi - klo, slice, 0)).rgb;
                    gW += w;
                }
            }
            // the more frames show the point, the more they count against the history (all of them: no history at all)
            if (gN >= FR_MIN && gW > 1e-6) {
                float3 gc = gSum / gW;
#if FR_CLAMP >= 0
                {
                    const float3 m = (FR_CLAMP * 0.01) * (ymax - ymin) + 1.0 / 64.0;
                    gc = FromYCoCg(clamp(ToYCoCg(gc), ymin - m, ymax + m));
                }
#endif
                outC = lerp(outC, gc, fw * saturate(float(gN - FR_MIN + 1) / float(max(nk, uint(FR_MIN)) - FR_MIN + 1)));
            }
        }
    }
#endif
    HistOut[uint3(q - org, z)] = float4(outC, outW);
#if DEPTH
    DHistOut[uint3(q - org, z)] = dKnown ? wPix : -1.0;   // (-1: made without depth)
#endif
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint z = gid.z;
    const int2 org = int2(UnpackOrg(Ctrl.Load(12))), prevOrg = int2(UnpackOrg(Ctrl.Load(8)));
    int2 q0 = org + int2(gid.xy) * 16;                             // output pixels (region only)
    int2 qEnd = org + int2(Region.zw);
#if ORACLE & 4
    int2 i0 = int2(floor((float2(q0) + 0.5) * ScaleInfo.zw - 0.5 - JITTER)) - 1;
#else
    int2 i0 = int2(floor((float2(q0) + 0.5) * ScaleInfo.zw - 0.5)) - 1;
#endif
    int2 inMax = int2(Size01.xy) - 1;
    for (uint k = gi; k < TILE * TILE; k += 64) {
        int2 p = clamp(i0 + int2(k % TILE, k / TILE), 0, inMax);
#if DEPTH
        const float4 sv = Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0));
        sIn[k] = saturate(InX(sv.rgb));
        sD[k] = sv.a;
#else
        sIn[k] = saturate(InX(Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).rgb));
#endif
    }
#if FRAMES
    {   // the kept frames' eye poses and what each slot holds
        const uint nk = min(uint(PoseInfo.z), uint(FR_MAX));
        if (gi < nk) {
            const uint at = CAM_SLOT(z, gi);
            sCam[gi * 3] = asfloat(Cams.Load4(at));
            sCam[gi * 3 + 1] = asfloat(Cams.Load4(at + 16));
            sCam[gi * 3 + 2] = asfloat(Cams.Load4(at + 32));
            sCamInfo[gi] = Cams.Load4(at + 48);
        }
    }
#endif
    GroupMemoryBarrierWithGroupSync();
    bool first = Ctrl.Load(0) != 0;
    [unroll] for (uint j = 0; j < 4; ++j) {
        int2 q = q0 + int2(gt.xy) + int2(j & 1, j >> 1) * 8;
        if (all(q < qEnd)) Accumulate(q, i0, z, first, org, prevOrg);
    }
}

// =============================================================================================
#elif TPASS == TP_OUT || TPASS == TP_OUTER || TPASS == TP_MARGIN

Texture2DArray<float4>   Hist : register(t0);
Texture2DArray<float4>   Src : register(t1);
ByteAddressBuffer        Ctrl : register(t2);   // OUT / OUTER: where the region is this frame (DECIDE)
RWTexture2DArray<float4> Proxy : register(u0);

static uint gZ;

#define TINT_CENTRE float3(1.0, 0.72, 1.0)
#define TINT_OUTER  float3(0.72, 0.86, 1.0)

int2 RegionOrg() { return int2(UnpackOrg(Ctrl.Load(12))); }

// Eye tracking markers, over the picture (perceptual colour): a green ring where the gaze is, and
// the calibration cross (white on a dark outline) straight ahead.
float3 Overlay(int2 g, float3 c)
{
    const float R = max(9.0, 0.013 * float(Size4Out.z));
    const float2 pc = float2(g) + 0.5;
    if (Marks.x != 0xffffffffu) {
        float e = abs(length(pc - float2(Marks.xy)) - R);
        c = lerp(c, 0.0, 0.7 * (1.0 - saturate(e - 2.5)));
        c = lerp(c, float3(0.25, 1.0, 0.35), 1.0 - saturate(e - 1.0));
    }
    if (Marks.z != 0xffffffffu) {
        float2 v = pc - float2(Marks.zw);
        float d = length(v);
        float arm = (d < 2.2 * R && d > 0.45 * R) ? min(abs(v.x), abs(v.y)) : 1e3;   // a cross with a gap
        float ring = abs(d - 1.5 * R);
        float dotc = d;                                                              // and a dot in the middle
        float e = min(min(arm, ring), dotc - 1.5);
        c = lerp(c, 0.0, 0.8 * (1.0 - saturate(e - 2.5)));
        c = lerp(c, float3(1.0, 1.0, 0.85), 1.0 - saturate(e - 1.0));
    }
    return c;
}

// This frame alone: Catmull-Rom (5 bilinear taps), or one bilinear tap with Bilinear edges;
// perceptual colour + alpha. t = input pixel coordinates (pixel i's centre at i) inside the source
// rectangle org..org+size, whose edges clamp the taps the way the edges of a texture of that size would.
float4 SpatialAt(float2 t, float2 org, float2 size)
{
    float2 inv = 1.0 / float2(SrcRect.zw);
    if (Misc.y & TF_BILINEAR) {
        float4 b = Src.SampleLevel(LinearClamp, float3((clamp(t + 0.5, 0.5, size - 0.5) + org) * inv, gZ + Misc.x), 0);
        return float4(saturate(InX(max(b.rgb, 0.0))), b.a);
    }
    float2 tc = floor(t);
    float2 f = t - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 lo = 0.5, hi = size - 0.5;
    float2 p0 = (clamp(tc - 0.5, lo, hi) + org) * inv;
    float2 p3 = (clamp(tc + 2.5, lo, hi) + org) * inv;
    float2 p12 = (clamp(tc + 0.5 + w2 / w12, lo, hi) + org) * inv;
    float s = gZ + Misc.x;
    float4 ctr = Src.SampleLevel(LinearClamp, float3(p12, s), 0);
    float3 c = ctr.rgb * (w12.x * w12.y);
    float ws = w12.x * w12.y;
    c += Src.SampleLevel(LinearClamp, float3(p12.x, p0.y, s), 0).rgb * (w12.x * w0.y); ws += w12.x * w0.y;
    c += Src.SampleLevel(LinearClamp, float3(p0.x, p12.y, s), 0).rgb * (w0.x * w12.y); ws += w0.x * w12.y;
    c += Src.SampleLevel(LinearClamp, float3(p3.x, p12.y, s), 0).rgb * (w3.x * w12.y); ws += w3.x * w12.y;
    c += Src.SampleLevel(LinearClamp, float3(p12.x, p3.y, s), 0).rgb * (w12.x * w3.y); ws += w12.x * w3.y;
    return float4(saturate(InX(max(c / ws, 0.0))), ctr.a);
}

// at content output pixel g
float4 Spatial(uint2 g)
{
    return SpatialAt((float2(g) + 0.5) * ScaleInfo.zw - 0.5, float2(SrcRect.xy), float2(Size01.xy));
}

// at proxy pixel G, from the whole texture (outside the content rectangle)
float4 SpatialTex(int2 G)
{
    float2 s = float2(SrcRect.zw) / float2(DstRect.zw);
    return SpatialAt((float2(G) + 0.5) * s - 0.5, 0.0, float2(SrcRect.zw));
}

float SrcAlpha(uint2 g)
{
    float2 pos = clamp((float2(g) + 0.5) * ScaleInfo.zw, 0.5, float2(Size01.xy) - 0.5) + float2(SrcRect.xy);
    return Src.SampleLevel(LinearClamp, float3(pos / float2(SrcRect.zw), gZ + Misc.x), 0).a;
}

// 1 inside the rectangle (org, size) of the content, falling smoothly to 0 across the band at its
// inner edges (edges that lie on the border of the image need no blending); 0 outside it.
float RectWeight(int2 g, int2 org, int2 size)
{
    float band = float(Misc.w);
    if (band <= 0.0) return 1.0;
    int2 lo = org, hi = org + size - 1;
    float d = 1e6;
    if (org.x > 0) d = min(d, float(g.x - lo.x));
    if (org.x + size.x < int(Size4Out.z)) d = min(d, float(hi.x - g.x));
    if (org.y > 0) d = min(d, float(g.y - lo.y));
    if (org.y + size.y < int(Size4Out.w)) d = min(d, float(hi.y - g.y));
    return smoothstep(0.0, 1.0, (d + 0.5) / band);
}

// The sharpening area: centred on this frame's region, inside the content (origin, size)
int4 SharpRect()
{
    const int2 size = int2(Sharp.xy);
    const int2 mid = RegionOrg() + int2(Region.zw) / 2;
    return int4(clamp(mid - size / 2, int2(0, 0), int2(Size4Out.zw) - size), size);
}

float SharpWeight(int2 g)
{
    const int4 r = SharpRect();
    if (any(g < r.xy) || any(g >= r.xy + r.zw)) return 0.0;
    return RectWeight(g, r.xy, r.zw);
}

#if TPASS == TP_OUTER

#if SHARPEN
// The tile's spatial upscale with a 1-pixel apron (content pixels, clamped to the content), filled
// once per group when the tile meets the sharpening area, for RCAS
groupshared float4 gsT[18 * 18];
static int2 gsOrg;     // the content pixel at gsT[0]
static bool gsFilled;
AF4 FsrRcasLoadF(ASU2 p)
{
    const int2 q = clamp(int2(p) - gsOrg, 0, 17);
    return gsT[q.y * 18 + q.x];
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#define FSR_RCAS_F 1
#include "ffx_fsr1.h"
#endif

void Emit(uint2 gl)        // gl: the content output rectangle grown by the band (Strides.z) on every side
{
    int B = int(Strides.z);
    int2 G = int2(gl) + int2(DstRect.xy) - B;                         // proxy pixel
    if (any(G < 0) || any(G >= int2(DstRect.zw))) return;
    int2 g = G - int2(DstRect.xy);                                    // content output pixel
    if (any(g >= int2(Size4Out.zw) + B)) return;
    float4 c;
    if (all(g >= 0) && all(g < int2(Size4Out.zw))) {
        const int2 org = RegionOrg();
        if (all(g >= org) && all(g < org + int2(Region.zw))) return;   // OUT's
#if SHARPEN
        if (gsFilled) {   // RCAS over the upscale in the sharpening area
            const int2 q = g - gsOrg;
            c = gsT[q.y * 18 + q.x];
            const float ws = SharpWeight(g);
            if (ws > 0.0) {
                AF3 s3;
                FsrRcasF(s3.r, s3.g, s3.b, uint2(g), RcasCon);
                c.rgb = lerp(c.rgb, s3, ws);
            }
        } else
#endif
        c = Spatial(uint2(g));
    } else {
        c = SpatialTex(G);
    }
    if (Misc.y & TF_TINT) c.rgb *= TINT_OUTER;
    c.rgb = Overlay(g, c.rgb);
    Proxy[uint3(G, gZ + Misc.x)] = float4(OutX(c.rgb), c.a);
}

#elif TPASS == TP_MARGIN

void Emit(uint2 G)                                                 // G: proxy pixel
{
    if (any(G >= DstRect.zw)) return;
    int2 g = int2(G) - int2(DstRect.xy);
    if (all(g >= 0) && all(g < int2(Size4Out.zw))) return;            // the content: OUT / OUTER
    float4 c = SpatialTex(int2(G));
    if (Misc.y & TF_TINT) c.rgb *= TINT_OUTER;
    Proxy[uint3(G, gZ + Misc.x)] = float4(OutX(c.rgb), c.a);
}

#else

#if SHARPEN
static bool gRcasSpatial = false;   // RCAS over the spatial upscale (content pixels, computed here) instead of the history
AF4 FsrRcasLoadF(ASU2 p)
{
    if (gRcasSpatial)
        return Spatial(uint2(clamp(p, ASU2(0, 0), ASU2(Size4Out.zw) - ASU2(1, 1))));
    p = clamp(p, ASU2(0, 0), ASU2(Region.zw) - ASU2(1, 1));
    return Hist.Load(int4(p, gZ, 0));
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#define FSR_RCAS_F 1
#include "ffx_fsr1.h"
#endif

// 1 inside the region, falling smoothly to 0 across the band at its inner edges (edges that lie on
// the border of the image need no blending).
float CentreWeight(uint2 g, int2 org)
{
    float band = float(Misc.w);
    if (band <= 0.0) return 1.0;
    int2 lo = org, hi = org + int2(Region.zw) - 1;
    float d = 1e6;
    if (org.x > 0) d = min(d, float(int(g.x) - lo.x));
    if (org.x + int(Region.z) < int(Size4Out.z)) d = min(d, float(hi.x - int(g.x)));
    if (org.y > 0) d = min(d, float(int(g.y) - lo.y));
    if (org.y + int(Region.w) < int(Size4Out.w)) d = min(d, float(hi.y - int(g.y)));
    return smoothstep(0.0, 1.0, (d + 0.5) / band);
}

void Emit(uint2 p)                                                 // p: region pixel
{
    if (any(p >= Region.zw)) return;
    const int2 org = RegionOrg();
    uint2 g = p + uint2(org);
#if SHARPEN
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, p, RcasCon);
#else
    float3 c = Hist.Load(int4(p, gZ, 0)).rgb;
#endif
    float t = CentreWeight(g, org);
    float a;
    if (t < 1.0) {
        float4 sp = Spatial(g);
#if SHARPEN
        // the sharpening area reaches past the region: blend into the sharpened upscale OUTER writes next to it
        const float ws = (Misc.y & TF_SHARPOUT) ? SharpWeight(int2(g)) : 0.0;
        if (ws > 0.0) {
            AF3 s3;
            gRcasSpatial = true;
            FsrRcasF(s3.r, s3.g, s3.b, g, RcasCon);
            gRcasSpatial = false;
            sp.rgb = lerp(sp.rgb, s3, ws);
        }
#endif
        c = lerp(sp.rgb, c, t);
        a = sp.a;
    } else {
        a = SrcAlpha(g);
    }
    if (Misc.y & TF_TINT) c *= lerp(TINT_OUTER, TINT_CENTRE, t);
    c = Overlay(int2(g), c);
    Proxy[uint3(g + DstRect.xy, gZ + Misc.x)] = float4(OutX(saturate(c)), a);
}

#endif

[numthreads(64, 1, 1)]
void main(uint3 lt : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    gZ = gid.z;
#if TPASS == TP_OUTER
    OuterTiles ot = GetOuterTiles(uint2(RegionOrg()));
    uint ti = gid.y * ot.tx + gid.x;
#if SHARPEN
    // a tile that meets the sharpening area: its upscale (and the apron) to groupshared memory first,
    // so that RCAS reads each pixel once computed (every thread reaches the barrier)
    const bool valid = ti < OuterCount(ot);
    const int2 T = int2(OuterTile(ot, valid ? ti : 0u) << 4u) - int(Strides.z);   // content pixel of the tile's corner
    const int4 sr = SharpRect();
    gsOrg = T - 1;
    gsFilled = valid && (Misc.y & TF_SHARPOUT) != 0 && T.x - 1 < sr.x + sr.z && T.x + 17 > sr.x && T.y - 1 < sr.y + sr.w &&
               T.y + 17 > sr.y;
    if (gsFilled)
        for (uint i = lt.x; i < 18u * 18u; i += 64u)
            gsT[i] = Spatial(uint2(clamp(gsOrg + int2(i % 18u, i / 18u), int2(0, 0), int2(Size4Out.zw) - 1)));
    GroupMemoryBarrierWithGroupSync();
    if (!valid) return;
#else
    if (ti >= OuterCount(ot)) return;
#endif
    AU2 gxy = ARmp8x8(lt.x) + (OuterTile(ot, ti) << 4u);
#else
    AU2 gxy = ARmp8x8(lt.x) + AU2(gid.x << 4u, gid.y << 4u);
#endif
    Emit(gxy);
    gxy.x += 8u;
    Emit(gxy);
    gxy.y += 8u;
    Emit(gxy);
    gxy.x -= 8u;
    Emit(gxy);
}

// =============================================================================================
#elif TPASS == TP_FXAA

// FXAA ([upscale] fxaa) over the whole texture, the slices of this run; dispatched indirectly
// (DECIDE: whenever this run writes the proxy). FXSTAGE 0, before the upscale: the source -> a copy
// of it, in its own encoding, that every pass after FP reads instead. FXSTAGE 1, after it: what OUT,
// OUTER and MARGIN wrote (into a copy of the proxy) -> the proxy (XFORM: the proxy's encoding).
Texture2DArray<float4>   FxIn : register(t0);
RWTexture2DArray<float4> FxOut : register(u0);
static uint gFxZ;
float3 FxColor(int2 p) { return saturate(InX(FxIn.Load(int4(p, gFxZ, 0)).rgb)); }
#include "fxaa.hlsli"

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
#if FXSTAGE == 0
    const uint2 size = SrcRect.zw;
#else
    const uint2 size = DstRect.zw;
#endif
    if (any(id.xy >= size)) return;
    gFxZ = id.z + Misc.x;
    gFxLo = int2(0, 0);
    gFxHi = int2(size) - 1;
    int2 q;
    const float w = FxaaBlend(int2(id.xy), q);
    const float4 c = FxIn.Load(int4(id.xy, gFxZ, 0));
#if XFORM == 2
    const float3 o = lerp(c.rgb, FxIn.Load(int4(q, gFxZ, 0)).rgb, w);
#else
    const float3 o = w > 0.0 ? InvX(lerp(FxColor(int2(id.xy)), FxColor(q), w)) : c.rgb;
#endif
    FxOut[uint3(id.xy, gFxZ)] = float4(o, c.a);
}

// =============================================================================================
#elif TPASS == TP_OFSEARCH || TPASS == TP_OFFILTER || TPASS == TP_OFSCALE

// [temporal] opticalFlow=fsr3 (an experiment): FSR 3's optical flow in place of SEARCH. Ported from
// AMD's FidelityFX SDK (framegeneration/fsr3, ffx_opticalflow_*; MIT, see
// third_party/ffx/LICENSE-opticalflow.txt) to cs_5_0: wave intrinsics become groupshared atomics, and
// the vectors live in two textures per level, as typed UAV loads of R16G16_SINT need more than SM5.
// It runs on our own luma pyramid: its level 0 is our L1 and its 7 levels our L1..L7, each limited
// to the work area (outside it, reads clamp to its edge). Per level, from the coarsest: a block search
// (8x8-pixel blocks, +-8 pixels around the vector from the level above, 8-bit luma SAD), a filter
// (each vector replaced by the one of its 3x3 neighbourhood closest to all the others), and the
// guided upscale to the next level (of the 4 nearest coarse vectors, doubled, the one whose SAD is
// lowest). Its finest vectors (whole L1 pixels, on 8x8 L1 pixels = the L4 grid) go to Flow4, where
// LK starts from them. FSR 3's scene change detection is left out (the history has its own rejection).

#define OF_TOP 7

// pixels p.x .. p.x+3 of a level as 8-bit luma, packed in a word as FSR 3 packs them; clamped to [lo, hi)
uint OfPacked(Texture2DArray<float> t, int2 p, uint z, int2 lo, int2 hi)
{
    const int y = clamp(p.y, lo.y, hi.y - 1);
    uint r = 0;
    [unroll] for (int i = 0; i < 4; ++i) {
        const int x = clamp(p.x + i, lo.x, hi.x - 1);
        r |= min(uint(t.Load(int4(x, y, z, 0)) * 255.0), 255u) << (8 * i);
    }
    return r;
}

uint OfSad(uint a, uint b)
{
    return uint(abs(int((a >> 0) & 0xffu) - int((b >> 0) & 0xffu)) + abs(int((a >> 8) & 0xffu) - int((b >> 8) & 0xffu)) +
                abs(int((a >> 16) & 0xffu) - int((b >> 16) & 0xffu)) + abs(int((a >> 24) & 0xffu) - int((b >> 24) & 0xffu)));
}

#if TPASS == TP_OFSEARCH
Texture2DArray<float>  OfCur : register(t0);    // this level of this frame's pyramid
Texture2DArray<float>  OfPrev : register(t1);   // ... and of the last frame's
Texture2DArray<int2>   OfPred : register(t2);   // the level above's vectors, upscaled (not at the top level)
RWTexture2DArray<int2> OfRaw : register(u0);    // this level's vectors, before the filter

#define OF_CMP 8                                 // CompareSize: the block
#define OF_SR 8                                  // search radius
#define OF_SBX ((OF_CMP + OF_SR * 2) / 4)        // the search area, in packed words
#define OF_SBY (OF_CMP + OF_SR * 2)
groupshared uint ofPixels[OF_CMP][OF_CMP / 4];
groupshared uint ofSearch[OF_SBY * OF_SBX];
groupshared uint ofSadMap[4][OF_SR * 2][(OF_SR * 2) / 4 + 1];   // (+1: FSR 3's bank breaker)
groupshared uint ofMin[2];
groupshared uint ofBlockSad[4];

// 4 SADs: b against a0:a1 shifted by 0..3 pixels (FSR 3's QSad without msad4)
uint4 OfQSad(uint a0, uint a1, uint b)
{
    uint4 sad;
    sad.x = OfSad(a0, b);
    a0 = (a0 >> 8) | ((a1 & 0xffu) << 24);
    a1 >>= 8;
    sad.y = OfSad(a0, b);
    a0 = (a0 >> 8) | ((a1 & 0xffu) << 24);
    a1 >>= 8;
    sad.z = OfSad(a0, b);
    a0 = (a0 >> 8) | ((a1 & 0xffu) << 24);
    sad.w = OfSad(a0, b);
    return sad;
}

// FFX_OPTICALFLOW_FIX_TOP_LEFT_BIAS: equal SADs go to the offset nearest the prediction
uint OfEncode(int2 c)
{
    const uint2 a = uint2(abs(c - OF_SR));
    return (a.y << 12) | (a.x << 8) | (uint(c.y) << 4) | uint(c.x);
}
int2 OfDecode(uint b) { return int2(int(b & 0xfu) - OF_SR, int((b >> 4) & 0xfu) - OF_SR); }

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const uint z = gid.z;
    const int2 lo = int2(WorkLo(LEVEL)), hi = int2(WorkHi(LEVEL));
    const int2 grp = (lo >> 4) + int2(gid.xy);                  // 16x16 pixels: 2x2 blocks
    // FSR 3's lanes: 4 x 16, each 4 pixels of one row; which block each lane's pixels are in
    const int2 sid = int2(gi & 3u, (gi >> 2) & 15u);
    const uint laneBlock = ((gi >> 1) & 1u) | (((gi >> 5) & 1u) << 1);
    const int2 px = grp * 16 + sid * int2(4, 1);
    const uint packed = OfPacked(OfCur, px, z, lo, hi);
    if (gi < 4) ofBlockSad[gi] = 0;
    if (gi < 2) ofMin[gi] = 0xffffffffu;
    GroupMemoryBarrierWithGroupSync();
#if LEVEL == 1   // FFX_LOCAL_SEARCH_FALLBACK: at the finest level, no motion if it matches as well as the best
    InterlockedAdd(ofBlockSad[laneBlock], OfSad(packed, OfPacked(OfPrev, px, z, lo, hi)));
#endif
    const int2 clo = OfCellLo(LEVEL), chi = OfCellHi(LEVEL);
    [loop] for (uint b = 0; b < 4; ++b) {
        const int2 cell = grp * 2 + int2(b & 1u, b >> 1);
#if LEVEL == OF_TOP
        const int2 pred = 0;
#else
        const int2 pred = OfPred.Load(int4(clamp(cell, clo, chi - 1), z, 0));
#endif
        if (laneBlock == b) ofPixels[sid.y & 7][sid.x & 1] = packed;
        // the last frame's pixels around the block, moved by the prediction
        const int2 base = cell * 8 + pred - OF_SR;
        for (uint k = gi; k < OF_SBX * OF_SBY; k += 64)
            ofSearch[k] = OfPacked(OfPrev, base + int2((k % OF_SBX) * 4, k / OF_SBX), z, lo, hi);
        GroupMemoryBarrierWithGroupSync();
        // this lane's 4 offsets: x sid.x * 4 + 0..3, y sid.y
        uint4 sad = 0;
        [unroll] for (int dy = 0; dy < OF_CMP; ++dy) {
            const int row = (sid.y + dy) * OF_SBX;
            const uint a0 = ofSearch[row + sid.x], a1 = ofSearch[row + sid.x + 1], a2 = ofSearch[row + sid.x + 2];
            sad += OfQSad(a0, a1, ofPixels[dy][0]);
            sad += OfQSad(a1, a2, ofPixels[dy][1]);
        }
        ofSadMap[0][sid.y][sid.x] = (sad.x << 16) | OfEncode(int2(sid.x * 4 + 0, sid.y));
        ofSadMap[1][sid.y][sid.x] = (sad.y << 16) | OfEncode(int2(sid.x * 4 + 1, sid.y));
        ofSadMap[2][sid.y][sid.x] = (sad.z << 16) | OfEncode(int2(sid.x * 4 + 2, sid.y));
        ofSadMap[3][sid.y][sid.x] = (sad.w << 16) | OfEncode(int2(sid.x * 4 + 3, sid.y));
        GroupMemoryBarrierWithGroupSync();
        // the group's minimum (FSR 3: a wave minimum)
        const uint m = min(min(ofSadMap[0][sid.y][sid.x], ofSadMap[1][sid.y][sid.x]), min(ofSadMap[2][sid.y][sid.x], ofSadMap[3][sid.y][sid.x]));
        uint dummy;
        InterlockedMin(ofMin[b & 1u], m, dummy);
        GroupMemoryBarrierWithGroupSync();
        const uint best = ofMin[b & 1u];
        if (gi == 0) ofMin[(b + 1u) & 1u] = 0xffffffffu;   // (every lane read that one a block ago)
        int2 v = pred + OfDecode(best);
#if LEVEL == 1
        if (ofBlockSad[b] <= (best >> 16)) v = int2(0, 0);
#endif
        if (gi == 0) OfRaw[uint3(cell, z)] = v;
    }
}

#elif TPASS == TP_OFFILTER
Texture2DArray<int2>     OfRaw : register(t0);
#if LEVEL == 1
RWTexture2DArray<float2> Flow4Out : register(u0);   // the finest level: SEARCH's output in L4 px, where LK starts
#else
RWTexture2DArray<int2>   OfOut : register(u0);
#endif

[numthreads(16, 4, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    const int2 clo = OfCellLo(LEVEL), chi = OfCellHi(LEVEL);
    const int2 c = clo + int2(tid.xy);
    if (any(c >= chi)) return;
    int2 mv[9];
    [unroll] for (int xx = -1; xx < 2; ++xx)
        [unroll] for (int yy = -1; yy < 2; ++yy)
            mv[(xx + 1) * 3 + yy + 1] = OfRaw.Load(int4(clamp(c + int2(xx, yy), clo, chi - 1), tid.z, 0));
    uint ret = 0xffffffffu;
    [unroll] for (int i = 0; i < 9; ++i) {
        uint t = 0;
        [unroll] for (int j = 0; j < 9; ++j) {
            const int2 d = mv[i] - mv[j];
            t = uint(d.x * d.x) + (uint(d.y * d.y) + t);
        }
        ret = min((t << 4) | uint(i), ret);
    }
    int2 v = mv[0];
    [unroll] for (int k = 1; k < 9; ++k)
        if (uint(k) == (ret & 15u)) v = mv[k];
#if LEVEL == 1
    Flow4Out[uint3(c, tid.z)] = float2(v) * 0.125;   // L1 px -> L4 px
#else
    OfOut[uint3(c, tid.z)] = v;
#endif
}

#else   // TP_OFSCALE: this level's vectors -> the next finer level's prediction
Texture2DArray<int2>   OfIn : register(t0);     // this level's vectors (filtered)
Texture2DArray<float>  OfCur : register(t1);    // this level of the pyramids
Texture2DArray<float>  OfPrev : register(t2);
RWTexture2DArray<int2> OfPredOut : register(u0);

groupshared int2 ofNear[4][4][4];
groupshared uint ofLocal[4][4][4];
groupshared uint ofSads[4][4][4];

[numthreads(4, 4, 4)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID)
{
    const uint z = gid.z;
    const int2 nlo = OfCellLo(LEVEL - 1), nhi = OfCellHi(LEVEL - 1);   // the finer level's blocks
    const int2 g = int2(uint2(nlo) & ~3u) + int2(gid.xy) * 4 + int2(gt.xy);
    const int2 clo = OfCellLo(LEVEL), chi = OfCellHi(LEVEL);
    const int2 plo = int2(WorkLo(LEVEL)), phi = int2(WorkHi(LEVEL));
    // candidate gt.z: one of the 4 coarse blocks nearest g
    const int xo = int(gt.z % 2u) - 1 + (g.x & 1), yo = int(gt.z / 2u) - 1 + (g.y & 1);
    const int2 nv = OfIn.Load(int4(clamp((g >> 1) + int2(xo, yo), clo, chi - 1), z, 0));   // (g >= 0)
    ofNear[gt.z][gt.y][gt.x] = nv * 2;
    // g's 8x8 pixels are 4x4 of this level: row gt.z of them
    ofLocal[gt.z][gt.y][gt.x] = OfPacked(OfCur, int2(g.x * 4, g.y * 4 + int(gt.z)), z, plo, phi);
    GroupMemoryBarrierWithGroupSync();
    uint sad = 0;
    [unroll] for (int n = 0; n < 4; ++n)
        sad += OfSad(ofLocal[n][gt.y][gt.x], OfPacked(OfPrev, int2(g.x * 4, g.y * 4 + n) + nv, z, plo, phi));
    ofSads[gt.z][gt.y][gt.x] = sad;
    GroupMemoryBarrierWithGroupSync();
    if (gt.z == 0 && all(g >= nlo) && all(g < nhi)) {
        uint bestSad = 0xffffffffu, best = 0;
        [unroll] for (uint c2 = 0; c2 < 4; ++c2)
            if (ofSads[c2][gt.y][gt.x] < bestSad) { bestSad = ofSads[c2][gt.y][gt.x]; best = c2; }
        int2 o = ofNear[0][gt.y][gt.x];
        [unroll] for (uint m2 = 1; m2 < 4; ++m2)
            if (m2 == best) o = ofNear[m2][gt.y][gt.x];
        OfPredOut[uint3(g, z)] = o;
    }
}
#endif

// =============================================================================================
#elif TPASS == TP_RINGCHK

// [temporal] frames: is the oldest kept frame still where the poses say? A thousand points of this frame, each
// taken by its depth and the poses to its place in that frame; where that frame's depth there agrees, the two
// pictures' luma round the point is compared, and one least-squares step over all points gives how far that frame's
// picture lies from this one's (Cams, for GLOBAL's RingAdvance). The poses' own motion is taken out before the
// comparison, so what is measured is small and adds up without the motion estimate's errors: a slide of a tenth of
// a pixel a frame shows after three frames. Asked of the whole work area and of each quarter of it. One group per
// slice, before GLOBAL.
Texture2DArray<float4> Src : register(t0);
Texture2DArray<float4> Ring : register(t1);
RWByteAddressBuffer    Cams : register(u0);

#define CT 256
groupshared float4 gA[4 * CT];   // per quarter of the work area: sums of Ix Ix, Ix Iy, Iy Iy, points
groupshared float2 gB[4 * CT];   // ... of Ix It, Iy It

float SrcLuma(int2 p, uint z)
{
    p = clamp(p, 0, int2(Size01.xy) - 1);
    return Luma(saturate(InX(Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).rgb)));
}

[numthreads(CT, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const uint z = gid.z;
    const uint n = clamp(uint(PoseInfo.z), 1u, 16u);
    const uint head = Cams.Load(z * CAM_STRIDE);       // (the newest kept frame: the one before this)
    uint old = n;
    [loop] for (uint k = 1; k <= n; ++k) {
        const uint sl = (head + k) % n;
        if (old == n && Cams.Load(CAM_SLOT(z, sl) + 48) != 0u) old = sl;
    }
    float4 sa0 = 0.0, sa1 = 0.0, sa2 = 0.0, sa3 = 0.0;
    float2 sb0 = 0.0, sb1 = 0.0, sb2 = 0.0, sb3 = 0.0;
    if (old < n && PoseInfo.x != 0.0) {
        const uint at = CAM_SLOT(z, old);
        const float4 c0 = asfloat(Cams.Load4(at)), c1 = asfloat(Cams.Load4(at + 16)), c2 = asfloat(Cams.Load4(at + 32));
        const uint4 info = Cams.Load4(at + 48);
        const float2 klo = float2(UnpackOrg(info.z)), khi = float2(UnpackOrg(info.w));
        const float4 pj = z == 0 ? Proj0 : Proj1;
        const float4 e0 = z == 0 ? EyePose0[0] : EyePose1[0], e1 = z == 0 ? EyePose0[1] : EyePose1[1],
                     e2 = z == 0 ? EyePose0[2] : EyePose1[2];
        const uint2 lo = (WorkLo(1) / 8u) * 16u + 8u, hi = min((WorkHi(1) / 8u) * 16u, Size01.xy) - 8u;
        const uint slice = z * n + old;
        [loop] for (uint j = 0; j < 4; ++j) {
            // a point of this frame (spread over the work area by a hash of its number)
            uint hsh = (gi * 4u + j) * 2654435761u;
            hsh ^= hsh >> 15; hsh *= 2246822519u; hsh ^= hsh >> 13;
            const int2 c = int2(lo + uint2(hsh & 0xffffu, hsh >> 16) % max(hi - lo, 1u));
            const uint2 half = uint2(c) * 2u >= lo + hi ? 1u : 0u;
            const float4 qm = float4(half.x + half.y * 2u == uint4(0u, 1u, 2u, 3u));   // (the point's quarter)
            const float a = Src.Load(int4(min(c + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).a;
            if (!HasDepth(a)) continue;   // (no depth there)
            const float2 tt = (float2(c) + 0.5) / float2(Size01.xy);
            const float3 dc = float3(pj.x + tt.x * (pj.y - pj.x), pj.w - tt.y * (pj.w - pj.z), -1.0) * (PoseInfo.y / max(a, 0.5 / 255.0));
            const float3 X = float3(dot(e0.xyz, dc) + e0.w, dot(e1.xyz, dc) + e1.w, dot(e2.xyz, dc) + e2.w);
            const float3 dX = X - float3(c0.w, c1.w, c2.w);
            const float3 xc = float3(c0.x * dX.x + c1.x * dX.y + c2.x * dX.z, c0.y * dX.x + c1.y * dX.y + c2.y * dX.z,
                                     c0.z * dX.x + c1.z * dX.y + c2.z * dX.z);
            if (xc.z > -1e-3) continue;
            const float2 tp = xc.xy / -xc.z;
            const float2 sp = float2((tp.x - pj.x) / (pj.y - pj.x), (pj.w - tp.y) / (pj.w - pj.z)) * float2(Size01.xy);
            if (any(sp < klo + 3.0) || any(sp >= khi - 3.0)) continue;
            const float want = PoseInfo.y / -xc.z;
            const int2 ko = int2(klo);   // (the ring holds the kept part from its first pixel on)
            if (abs(Ring.Load(int4(int2(floor(sp)) - ko, slice, 0)).a - want) > 1.5 / 255.0 + 0.02 * want) continue;
            // 3 x 3 round the point: this frame's luma and gradient, that frame's luma at the matching places
            float L[5][5];
            [unroll] for (int y = 0; y < 5; ++y)
                [unroll] for (int x = 0; x < 5; ++x) L[y][x] = SrcLuma(c + int2(x - 2, y - 2), z);
            const float2 rp = sp - 0.5;
            const int2 r0 = int2(floor(rp));
            const float2 rf = rp - float2(r0);
            float R[4][4];
            [unroll] for (int y2 = 0; y2 < 4; ++y2)
                [unroll] for (int x2 = 0; x2 < 4; ++x2) R[y2][x2] = Luma(Ring.Load(int4(r0 + int2(x2 - 1, y2 - 1) - ko, slice, 0)).rgb);
            float4 pa = float4(0.0, 0.0, 0.0, 1.0);
            float2 pb = 0.0;
            [unroll] for (int wy = 0; wy < 3; ++wy)
                [unroll] for (int wx = 0; wx < 3; ++wx) {
                    const float ix = 0.5 * (L[wy + 1][wx + 2] - L[wy + 1][wx]), iy = 0.5 * (L[wy + 2][wx + 1] - L[wy][wx + 1]);
                    const float ref = lerp(lerp(R[wy][wx], R[wy][wx + 1], rf.x), lerp(R[wy + 1][wx], R[wy + 1][wx + 1], rf.x), rf.y);
                    const float it = clamp(ref - L[wy + 1][wx + 1], -0.1, 0.1);   // (a point that changed weighs no more than this)
                    pa.xyz += float3(ix * ix, ix * iy, iy * iy);
                    pb += float2(ix, iy) * it;
                }
            sa0 += qm.x * pa; sa1 += qm.y * pa; sa2 += qm.z * pa; sa3 += qm.w * pa;
            sb0 += qm.x * pb; sb1 += qm.y * pb; sb2 += qm.z * pb; sb3 += qm.w * pb;
        }
    }
    gA[gi] = sa0; gA[CT + gi] = sa1; gA[2 * CT + gi] = sa2; gA[3 * CT + gi] = sa3;
    gB[gi] = sb0; gB[CT + gi] = sb1; gB[2 * CT + gi] = sb2; gB[3 * CT + gi] = sb3;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = CT / 2; s > 0; s >>= 1) {
        if (gi < s) {
            [unroll] for (uint q = 0; q < 4; ++q) {
                gA[q * CT + gi] += gA[q * CT + gi + s];
                gB[q * CT + gi] += gB[q * CT + gi + s];
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) {
        // that frame's picture = this one's shifted by e: ref - cur = -grad . e  ->  (sum g g^T) e = -sum g It.
        // Over the whole work area, and over each quarter of it: walking forward, or a platform turning, slides the
        // quarters apart and the whole not at all. The largest of the five counts.
        float4 qa[5];
        float2 qb[5];
        qa[4] = 0.0;
        qb[4] = 0.0;
        [unroll] for (uint q = 0; q < 4; ++q) {
            qa[q] = gA[q * CT];
            qb[q] = gB[q * CT];
            qa[4] += qa[q];
            qb[4] += qb[q];
        }
        float2 e = 0.0;
        [unroll] for (uint q2 = 0; q2 < 5; ++q2) {
            const float4 A4 = qa[q2];
            const float2 B2 = qb[q2];
            const float det = A4.x * A4.z - A4.y * A4.y;
            if (A4.w >= (q2 < 4 ? 48.0 : 64.0) && det > 1e-12 * max(A4.x * A4.z, 1e-20)) {
                const float2 eq = -float2(A4.z * B2.x - A4.y * B2.y, A4.x * B2.y - A4.y * B2.x) / det;
                if (dot(eq, eq) > dot(e, e)) e = eq;
            }
        }
        Cams.Store2(z * CAM_STRIDE + 4, asuint(e));
    }
}

// =============================================================================================
#elif TPASS == TP_RINGCELL

// [temporal] frames: what RINGCHK asks of the whole picture, asked of every 8 x 8 input pixels (an L3 cell, LK's
// grid). This frame's half-resolution luma and its gradient (Pack1) over the 16 x 16 input pixels round the cell;
// each of those 64 points taken by its depth and the poses to its place in the oldest kept frame, whose luma there
// is filtered as L1 is (four bilinear taps make LUMA's 4 x 4 binomial); one least-squares step: how far that
// frame's picture lies from this one's round the cell (Slide, input px, a running mean over the frames; 0 where
// nothing can be said). Something that moves too slowly for one frame's motion estimate to show (a slow avatar, a
// video on a wall, the stick barely pushed) has moved by then. REFINE reads it: such cells are not put together
// from the frames. REFINE's groups (L2 cells), one thread in four working; before this frame takes the oldest
// one's slot.
Texture2DArray<float4>  Pack1 : register(t0);
Texture2DArray<float4>  Src : register(t1);       // its alpha: the depth
Texture2DArray<float4>  Ring : register(t2);
ByteAddressBuffer       Cams : register(t3);
RWTexture2DArray<uint>  Slide : register(u0);     // x, y as two half floats (a format this pass can read back)

#ifndef FR_SMOOTH    // hundredths: how much of the running mean one frame's estimate is. The frames are aliased, each
#define FR_SMOOTH 35 // its own way, so one estimate is noisy; a slide is there in every frame
#endif

// The ring's slot sl at input px x (pixel centres at + 0.5), bilinear from its four texels with the weights in fp32; the
// slot holds its frame's kept part from its first pixel klo on. (Not the sampler's: its 8-bit weights come out otherwise
// for the same texel in a texture of another size, so the ring couldn't be the work area's size and give the same.)
float4 RingBilin(float2 x, int2 klo, uint sl)
{
    const float2 t = x - 0.5;
    const float2 fl = floor(t);
    const float2 f = t - fl;
    const int2 i = int2(fl) - klo;
    const float4 a = Ring.Load(int4(i, sl, 0)), b = Ring.Load(int4(i + int2(1, 0), sl, 0));
    const float4 c = Ring.Load(int4(i + int2(0, 1), sl, 0)), d = Ring.Load(int4(i + int2(1, 1), sl, 0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= RefCells.zw)) return;
    const uint2 id = RefCells.xy + tid.xy;                      // REFINE's L2 cell
    if (any(id >= Size23.xy)) return;
    // each L3 cell once: by its even L2 cell, or (cut by the region's edge) by the row's or column's first
    if (((id.x & 1u) != 0u && tid.x != 0u) || ((id.y & 1u) != 0u && tid.y != 0u)) return;
    const uint z = tid.z;
    const uint2 cell = min(id >> 1, Size23.zw - 1u);
    const uint n = clamp(uint(PoseInfo.z), 1u, 16u);
    const uint head = Cams.Load(z * CAM_STRIDE);                // (the newest kept frame: the one before this)
    uint old = n;
    [loop] for (uint k = 1; k <= n; ++k) {
        const uint sl = (head + k) % n;
        if (old == n && Cams.Load(CAM_SLOT(z, sl) + 48) != 0u) old = sl;
    }
    // The running mean so far is where this frame looks first: the step then measures only what is left, so a slide
    // that builds up over the frames is followed however far it goes (one step alone reaches a pixel or two).
    const uint pv = Slide[uint3(cell, z)];
    const float2 prev = min(max(float2(f16tof32(pv), f16tof32(pv >> 16)), -64.0), 64.0);   // (never a NaN that would stay)
    float2 left = 0.0;
    bool have = false;
    const bool kept = old < n && PoseInfo.x != 0.0;
    if (kept) {
        const uint at = CAM_SLOT(z, old);
        const float4 c0 = asfloat(Cams.Load4(at)), c1 = asfloat(Cams.Load4(at + 16)), c2 = asfloat(Cams.Load4(at + 32));
        const uint4 info = Cams.Load4(at + 48);
        const float2 klo = float2(UnpackOrg(info.z)), khi = float2(UnpackOrg(info.w));
        const float4 pj = z == 0 ? Proj0 : Proj1;
        const float4 e0 = z == 0 ? EyePose0[0] : EyePose1[0], e1 = z == 0 ? EyePose0[1] : EyePose1[1],
                     e2 = z == 0 ? EyePose0[2] : EyePose1[2];
        const float2 sz = float2(Size01.xy), isz = 1.0 / sz;
        const uint slice = z * n + old;
        const int2 l0 = int2(cell) * 4 - 2;                     // the window's first L1 pixel
        float3 G = 0.0;
        float2 b = 0.0;
        float cnt = 0.0;
        [loop] for (int y = 0; y < 8; ++y)
            [loop] for (int x = 0; x < 8; ++x) {
                const int2 l = l0 + int2(x, y);
                if (any(l < 0) || any(l >= int2(Size01.zw))) continue;
                // the L1 pixel's centre (input px, pixel centres at + 0.5), its point by the depth there
                const int2 p = min(l * 2, int2(Size01.xy) - 1);
                const float a = Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).a;
                if (!HasDepth(a)) continue;   // (no depth there)
                const float2 tt = (float2(l) * 2.0 + 1.0) * isz;
                const float3 dc = float3(pj.x + tt.x * (pj.y - pj.x), pj.w - tt.y * (pj.w - pj.z), -1.0) * (PoseInfo.y / max(a, 0.5 / 255.0));
                const float3 X = float3(dot(e0.xyz, dc) + e0.w, dot(e1.xyz, dc) + e1.w, dot(e2.xyz, dc) + e2.w);
                const float3 dX = X - float3(c0.w, c1.w, c2.w);
                const float3 xc = float3(c0.x * dX.x + c1.x * dX.y + c2.x * dX.z, c0.y * dX.x + c1.y * dX.y + c2.y * dX.z,
                                         c0.z * dX.x + c1.z * dX.y + c2.z * dX.z);
                if (xc.z > -1e-3) continue;
                const float2 tp = xc.xy / -xc.z;
                const float2 sp = float2((tp.x - pj.x) / (pj.y - pj.x), (pj.w - tp.y) / (pj.w - pj.z)) * sz + prev;
                if (any(sp < klo + 2.5) || any(sp >= khi - 2.5)) continue;
                const int2 ko = int2(klo);
                const float4 rv = 0.25 * (RingBilin(sp + float2(-0.75, -0.75), ko, slice) + RingBilin(sp + float2(0.75, -0.75), ko, slice) +
                                          RingBilin(sp + float2(-0.75, 0.75), ko, slice) + RingBilin(sp + float2(0.75, 0.75), ko, slice));
                const float want = PoseInfo.y / -xc.z;
                if (abs(rv.a - want) > 1.5 / 255.0 + 0.02 * want) continue;   // (something else was seen there)
                const float3 pk = Pack1.Load(int4(l, z, 0)).xyz;
                const float it = clamp(Luma(rv.rgb) - pk.x, -0.1, 0.1);       // (a point that changed weighs no more than this)
                G += float3(pk.y * pk.y, pk.y * pk.z, pk.z * pk.z);
                b += pk.yz * it;
                cnt += 1.0;
            }
        if (cnt >= 24.0) {
            G.xz += Tune1.y;   // (LK's ridge: a window without texture says nothing)
            const float det = G.x * G.z - G.y * G.y;
            // that frame's luma at the place + prev + left is this frame's: left = -(G^-1 b), L1 px -> input px
            left = -2.0 * float2(G.z * b.x - G.y * b.y, G.x * b.y - G.y * b.x) / max(det, 1e-12);
            have = true;
        }
    }
    // the running mean (nothing kept: it starts anew; nothing to say this frame: it fades)
    float2 m = 0.0;
    if (kept) m = have ? prev + (FR_SMOOTH * 0.01) * left : prev * (1.0 - FR_SMOOTH * 0.01);
    m = min(max(m, -64.0), 64.0);
    Slide[uint3(cell, z)] = f32tof16(m.x) | (f32tof16(m.y) << 16);
}

// =============================================================================================
#elif TPASS == TP_RING

// [temporal] frames: this frame into its slot of the ring (GLOBAL chose the slot and noted the frame's eye pose
// there): the colour as the passes read it, the alpha (the inverse depth) as it is. LUMA's groups, 16 x 16 input
// pixels each over the work area: frames are found again only there. The slot holds that part from its first pixel
// (lo, as RingAdvance notes it) on.
Texture2DArray<float4>   Src : register(t0);
ByteAddressBuffer        Cams : register(t1);
RWTexture2DArray<float4> Ring : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID)
{
    const uint z = gid.z;
    const uint slice = z * uint(PoseInfo.z) + Cams.Load(z * CAM_STRIDE);
    const uint2 lo = (WorkLo(1) / 8u) * 16u;
    const uint2 p0 = lo + gid.xy * 16u + gt.xy * 2u;
    [unroll] for (uint j = 0; j < 4; ++j) {
        const uint2 p = p0 + uint2(j & 1u, j >> 1);
        if (any(p >= Size01.xy)) continue;
        const float4 v = Src.Load(int4(min(p + SrcRect.xy, SrcRect.zw - 1u), z + Misc.x, 0));
        Ring[uint3(p - lo, slice)] = float4(saturate(InX(v.rgb)), v.a);
    }
}

// =============================================================================================
#elif TPASS == TP_WMAX || TPASS == TP_WPLAN || TPASS == TP_WARP || TPASS == TP_WMASK

// [temporal] depthWarp. SteamVR shows a game frame at every refresh until the next one comes (at 45 frames a second on a
// 75 Hz headset: once or twice), turned from the pose the game rendered it with to the head's pose at that refresh. The
// turn is all it corrects, so when the head moves (swaying, leaning past something) near things jump back at every refresh
// that shows a frame again. Here, before the compositor's draw, the proxy is moved by the eye's movement since the game
// rendered the frame, each pixel by its own depth (the alpha: depthScale / distance), into a texture of the stream's own
// that the draw samples instead (the turn stays SteamVR's). The poses are SteamVR's own for the draw (WarpDelta: read from
// the distortion shader's constants, [temporal] poseSource, by the CPU or, where its table of frames is copied from a buffer
// the CPU never sees written, by POSE on the GPU): the frame's render pose and the pose it is turned to, exact at every
// refresh. When SteamVR's own warp puts every point at a plane (not turning only), it moves points at the plane's depth
// already: the movement here is by the inverse depth beyond the plane's (WarpDelta.w).
//
// SteamVR binds an eye's last three frames at once (its pixel shader's t0..t2, the one shown picked by the table's entry),
// and its draws in the headset then sample the warped picture for all of them: so only the run of the texture shown makes
// it (the CPU or POSE zero the others' WPLAN and WARP; 2026-12-03: before, every texture's run made it in turn, and an older
// frame's copy could end up shown).
//
// WPLAN (one group per slice): the proxy must show the stream's newest frame (the link's fingerprint is DECIDE's newest)
// or the one before it (a game frame can be in its texture, and processed, before the refresh that first shows it, while
// SteamVR still shows the frame before: that one is warped with the newest frame's nearest depths and cells, WMAX and
// WMASK, which are nearly its own; its depth and its picture are its own texture's and proxy's),
// the movement must be given; then the most any pixel of the area moves by it; nothing is warped for less than WarpInfo.x
// output px everywhere or more than WarpInfo.y anywhere (with warpClamp, WarpInfo.z, such a refresh is warped all the same:
// every point nearer than where the correction reaches warpMax moves as if at that depth, by warpMax: short of its own
// movement, but the right way). Whatever it decides, WARP then writes the warped picture (or copies
// the proxy into it), except when the texture shown isn't known (WarpFlags.y 2: POSE couldn't read the table) and this run's
// isn't the newest: then nothing (3).
//
// WARP: for each output pixel, the point of the frame that the moved eye sees there, by fixed-point iteration (where the
// point is, by the depth there) from two seeds: the nearest depth around, and the pixel's own. Of those that converge the
// nearest wins (it hides the rest); the proxy there by Catmull-Rom. Where none converges, the moved eye sees what the frame
// doesn't show (just uncovered, beside something nearer): the frame's background just beyond the nearer thing's edge is
// stretched over the gap (WARP_FILL 1; 0 leaves the unwarped pixel, the nearer thing's own). Each of REFINE's cells is
// moved, or left as SteamVR shows it, by which of the two its own motion says is nearer the truth (WMASK's cells, WARP_MASK
// 3): a thing that moves along with the head (the user's hands, someone walking alongside) is left alone, since moving it
// by the head's movement as if it stood still would put it where it isn't. An alpha of 255 is no depth (HasDepth): it
// doesn't move, and a frame without depth (GLOBAL's Model + 56) isn't warped at all (WPLAN). The
// movement fades out over a band inside the area's edge; outside the area the proxy is copied. (Measured in the warp
// scene, leaning at 25 cm/s, the whole picture at refreshes that show a frame again: no mask, WARP_MASK 0, 32.07 dB, but a
// thing that moved along with the head 7.97 against 15.49 unwarped, and the stick turning against the lean 19.20 against
// 20.96; WMASK's rule with WARP_KEEP 31.93, 14.24 and 20.96; REFINE's own choice as the mask, WARP_MASK 1, left the room's
// finest textures unwarped, 5 dB worse there; the gap filled with the unwarped pixel, 1.5 dB worse over the whole picture
// and 9 dB on what is uncovered; Lanczos-3, WARP_SAMPLE 2, 0.2 dB better than Catmull-Rom at seven times the loads.)
#define WARP_STRIDE 128u
// The avatar shader's clamp: it writes at most 254 (depthScale / distance, 0.25 m and nearer at depthScale 0.25). A point
// there has a bound, not a depth: in VR the user's own hands and body, which move along with the head (WMASK left some of
// such a thing's cells to the warp: a periodic texture lets REFINE take the head model there). Like a point without
// depth (255) it stays as SteamVR shows it, and WMAX leaves it out, so that it neither moves nor makes a refresh "over
// warpMax". (Measured 2026-12-03: a thing at 0.2 m moving along with the head, the owner's settings with the warp, warpClamp on,
// a game at 25 fps, leaning 25 cm/s, five head paths: see CLAUDE.md, "Open: depth warp".)
#define WARP_BOUND (253.5 / 255.0)
bool WarpMoves(float a) { return HasDepth(a) && a < WARP_BOUND; }   // (a depth the warp can move a point by)
// Warp, per slice at b = 128 z (bytes): b + 0 WPLAN's decision (0 warp, else why not) and the movement used (3 floats);
//   b + 16 the count of each decision (8); b + 48 the largest correction warped (output px, float bits), b + 52 their sum
//   (1/16 px); b + 56 the area's largest alpha and WPLAN's correction at this refresh (float bits); b + 64 refreshes warped
//   whose proxy showed the frame before the stream's newest; b + 72 the inverse depth (1/m, float bits) nearer than which
//   points move as if there at this refresh (warpClamp; 0: none), b + 76 refreshes warped so

// input px (pixel centres at +0.5) <-> tangents (x right, y up) in the eye's camera, as PoseMotion has them
float2 WTan(float2 s, float4 pj)
{
    const float2 t = s / float2(Size01.xy);
    return float2(pj.x + t.x * (pj.y - pj.x), pj.w - t.y * (pj.w - pj.z));
}
float2 WPix(float2 t, float4 pj) { return float2((t.x - pj.x) / (pj.y - pj.x), (pj.w - t.y) / (pj.w - pj.z)) * float2(Size01.xy); }

#if TPASS == TP_WMAX
// The largest alpha (the nearest depth) in each 16 x 16 input pixels of the work area (an L4 pixel): LUMA's groups, new
// frames only.
Texture2DArray<float4>   Src : register(t0);
RWTexture2DArray<float>  WMax : register(u0);
groupshared float gsA[64];

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const uint z = gid.z;
    const uint2 blk = WorkLo(1) / 8u + gid.xy;
    const uint2 p0 = blk * 16u + gt.xy * 2u;
    float a = 0.0;
    [unroll] for (uint j = 0; j < 4; ++j) {
        const uint2 p = min(p0 + uint2(j & 1u, j >> 1), Size01.xy - 1u);
        const float aj = Src.Load(int4(min(p + SrcRect.xy, SrcRect.zw - 1u), z + Misc.x, 0)).a;
        a = max(a, WarpMoves(aj) ? aj : 0.0);   // (255: no depth there; 254: the shader's clamp, WARP_BOUND)
    }
    gsA[gi] = a;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) gsA[gi] = max(gsA[gi], gsA[gi + s]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0 && all(blk < Size4Out.xy)) WMax[uint3(blk, z)] = gsA[0];
}

#elif TPASS == TP_WMASK
// Per REFINE cell of a new frame (its args): 1 if the warp moves the cell, 0 if it is left as SteamVR shows it. Of the
// cell's motion from the last frame to this one (f, REFINE's), SteamVR's warp takes care of the head's turn (r: the poses'
// turn alone) and this warp of the parallax of the eye's movement at the cell's depth (t: by the poses, WarpStep; where
// they don't give it, the head model at the cell's depth less the model far away). The rest, o = f - r - t, is the cell's
// own: a thing that moves by itself, turning or walking with the stick. At a refresh that shows the frame again, the
// head and the cell having gone on as they went, the cell is off by o if it is warped and by t + o = f - r if not: so it
// is warped where |o| <= |f - r|, with WARP_OWN hundredths of an input px to spare (f is noisy: a cell whose texture is
// finer than its pixels gets a local motion that is the world's give or take the aliasing). A thing that moves along
// with the head (the user's hands, someone walking alongside) has f - r about 0 and is left alone; one that moves its
// own way across the head's movement, and the world while the stick turns the picture against the parallax, is warped
// only where that is the nearer.
#ifndef WARP_OWN
#define WARP_OWN 50
#endif
#ifndef WARP_VOTE    // a cell is left alone only if at least this many of the 3 x 3 cells round it (itself among them)
#define WARP_VOTE 1  // would be (1: its own say)
#endif
#ifndef WARP_KEEP    // 1: a cell is left alone only if it would be in this frame and was in the last one too (aliasing makes a
#define WARP_KEEP 1  // fine texture's motion look off in one frame and not the next; a thing moving along with the head stays so)
#endif               // (leaning: 31.93 dB with it, 31.22 without; WARP_OWN 100 and WARP_VOTE 4 add under 0.1 and cost the stick 0.26)
#ifndef WARP_TRUST   // 2: a local motion that REFINE gave no confidence at all (its fit over the Motion tolerance, or its checks
#define WARP_TRUST 2 // doubting it with the head model no surer) counts only where it says the cell moves along with the head
#endif               // (|f - r| within half the parallax t); elsewhere the cell goes by the head model. 0: as it is
Texture2DArray<float4>   Flow2 : register(t0);
ByteAddressBuffer        Model : register(t1);
Texture2DArray<float4>   Src : register(t2);     // its alpha: inverse depth
RWTexture2DArray<float>  WMask : register(u0);   // (R32_FLOAT: bit 0 warp it, bit 1 this frame alone would leave it alone)

// Where the point seen at c (L0 px) with inverse depth w was last frame by the poses' turn and the eye's movement
// (WarpStep), minus c: PoseMotion's, with the movement it has only with frames
float2 WPoseMove(float2 c, float w, uint z)
{
    const float4 pj = z == 0 ? Proj0 : Proj1;
    const float4 r0 = z == 0 ? PoseR0[0] : PoseR1[0];
    const float4 r1 = z == 0 ? PoseR0[1] : PoseR1[1];
    const float4 r2 = z == 0 ? PoseR0[2] : PoseR1[2];
    const float2 sz = float2(Size01.xy);
    const float2 t = (c + 0.5) / sz;
    const float3 d = float3(pj.x + t.x * (pj.y - pj.x), pj.w - t.y * (pj.w - pj.z), -1.0);   // camera: -z ahead, y up
    const float3 p = float3(dot(r0.xyz, d), dot(r1.xyz, d), dot(r2.xyz, d)) + WarpStep[z].xyz * w;
    const float2 tp = p.xy / max(-p.z, 1e-3);
    return float2((tp.x - pj.x) / (pj.y - pj.x), (pj.w - tp.y) / (pj.w - pj.z)) * sz - 0.5 - c;
}

// 1 if the cell at L2 px id of slice z is better warped (see above); fd: the frame has depth (Model + 56)
float WWorld(int2 id, uint z, bool fd)
{
    const float4 f = Flow2.Load(int4(id, z, 0));
    const float2 c0 = (float2(id) + 0.5) * 4.0 - 0.5;   // (REFINE's cell centre, L0 px, and its depth as REFINE takes it)
    const int2 p = clamp(int2(floor(c0 + 0.5)), 0, int2(Size01.xy) - 1);
    float wd = Src.Load(int4(min(p + int2(SrcRect.xy), int2(SrcRect.zw) - 1), z + Misc.x, 0)).a;
    if (!HasDepth(wd) || !fd) wd = 0.0;
    const float2 r = PoseMotion(c0, 0.0, z);
    const float2 t = (PoseInfo.x != 0.0 && WarpStep[z].w != 0.0) ? WPoseMove(c0, wd, z) - r
                                                                 : HeadModel(Model, c0, wd, z) - HeadModel(Model, c0, 0.0, z);
#if WARP_TRUST == 2
    const bool doubted = f.w < 0.5 && f.z <= 0.0 && length(f.xy - r) > 0.5 * length(t) + WARP_OWN * 0.01;
    const float2 fm = doubted ? HeadModel(Model, c0, wd, z) : f.xy;
#else
    const float2 fm = f.xy;
#endif
    return length(fm - r - t) <= length(fm - r) + WARP_OWN * 0.01 ? 1.0 : 0.0;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= RefCells.zw)) return;
    const uint3 id = uint3(RefCells.xy + tid.xy, tid.z);
    if (any(id.xy >= Size23.xy)) return;
    const bool fd = asfloat(Model.Load(id.z * 64 + 56)) != 0.0;
    float m = WWorld(int2(id.xy), id.z, fd);
#if WARP_VOTE > 1
    if (m == 0.0) {   // (left alone only where enough of the cells round it would be too: REFINE's cells of this frame)
        uint n = 0;
        [unroll] for (int j = 0; j < 9; ++j) {
            const int2 q = int2(id.xy) + int2(j % 3 - 1, j / 3 - 1);
            if (all(q >= int2(RefCells.xy)) && all(q < int2(RefCells.xy + RefCells.zw)) && all(q < int2(Size23.xy)))
                n += WWorld(q, id.z, fd) == 0.0 ? 1u : 0u;
        }
        m = n >= WARP_VOTE ? 0.0 : 1.0;
    }
#endif
#if WARP_KEEP
    const uint leave = m == 0.0 ? 1u : 0u, was = uint(WMask[id]);
    WMask[id] = float(((leave & (was >> 1)) != 0u ? 0u : 1u) | (leave << 1));
#else
    WMask[id] = m;
#endif
}

#elif TPASS == TP_WPLAN
// One group per slice, at a refresh the CPU warps (its own args): see the top of this section.
Texture2DArray<float>  WMax : register(t0);
ByteAddressBuffer      Ctrl : register(t1);
ByteAddressBuffer      Model : register(t2);   // (+ 56: whether the newest frame has depth at all)
RWByteAddressBuffer    Link : register(u0);    // (read only: the fingerprint this texture's proxy shows)
RWByteAddressBuffer    Warp : register(u1);
RWByteAddressBuffer    State : register(u2);   // (read only: DECIDE's newest fingerprint)
groupshared float gsP[256];

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const uint z = gid.z, b = z * WARP_STRIDE;
    const float4 pj = z == 0 ? Proj0 : Proj1;
    // the area (the newest frame's region, Ctrl 12) and the reach of the largest correction, in L4 pixels: the nearest
    // depth there
    const float2 org = float2(UnpackOrg(Ctrl.Load(12)));
    const float reach = WarpInfo.y * ScaleInfo.z;
    const int2 lo = max(int2(floor((org * ScaleInfo.zw - reach) / 16.0)), 0);
    const int2 hi = min(int2(ceil(((org + float2(Region.zw)) * ScaleInfo.zw + reach) / 16.0)), int2(Size4Out.xy));
    const int2 n = max(hi - lo, 0);
    float a = 0.0;
    for (uint i = gi; i < uint(n.x * n.y); i += 256u) a = max(a, WMax.Load(int4(lo + int2(i % uint(n.x), i / uint(n.x)), z, 0)));
    gsP[gi] = a;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) gsP[gi] = max(gsP[gi], gsP[gi + s]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi != 0) return;
    const float amax = gsP[0];
    uint why = 0u;   // 0 warp; 1 the proxy shows another frame than the newest; 2 that frame has no depth (alpha 255 almost
                     // everywhere: GLOBAL's Model + 56); 3 another frame than the newest while the texture SteamVR shows isn't
                     // known (POSE: WarpFlags.y 2), so WARP writes nothing; 4 no movement given; 5 the eye moved more than
                     // 25 cm; 6 less than warpMin; 7 more than warpMax
    float3 delta = 0.0;
    float corr = 0.0, wlim = 0.0;
    const uint3 lk = Link.Load3(0);
    const uint head = State.Load(12), kept = State.Load(8);                      // (DECIDE's ring of 4)
    const uint2 newest = State.Load2(16u + ((head + 3u) % 4u) * 8u), before = State.Load2(16u + ((head + 2u) % 4u) * 8u);
    const bool isNewest = kept != 0u && lk.z != 0u && lk.x == newest.x && lk.y == newest.y;
    // (the frame before the newest only where the texture shown is known: else the newest's run alone writes)
    const bool isBefore = kept >= 2u && lk.z != 0u && lk.x == before.x && lk.y == before.y && WarpFlags.y != 2u;
    if (!isNewest && !isBefore) {
        // (SteamVR binds an eye's last three frames at once and its draws in the headset sample the warped picture for all
        // of them: with the one shown known (WarpFlags.y 0), only its run gets here, and copies it; else only the newest's
        // run writes)
        why = WarpFlags.y == 2u ? 3u : 1u;
    } else if (asfloat(Model.Load(z * 64u + 56u)) == 0.0) {
        why = 2u;
    } else if (!(WarpFlags.x & (1u << z))) {
        why = 4u;
    } else {
        delta = WarpDelta[z].xyz;
        const float wp = WarpDelta[z].w;
        if (length(delta) > 0.25) {
            why = 5u;
        } else {   // the most a point moves in the area: |Delta.xy + t Delta.z| (w - wp) / (1 + Delta.z w), w the nearest's
            const float w = amax / max(WarpInfo.w, 1e-6), wb = max(w - wp, wp);
            const float2 ta = WTan(org * ScaleInfo.zw, pj), tb = WTan((org + float2(Region.zw)) * ScaleInfo.zw, pj);
            const float tm = max(max(abs(ta.x), abs(tb.x)), max(abs(ta.y), abs(tb.y)));
            const float2 ppt = float2(Size4Out.zw) / float2(pj.y - pj.x, pj.w - pj.z);
            corr = wb * (length(delta.xy) + tm * abs(delta.z)) / max(1.0 - abs(delta.z) * w, 0.1) * max(ppt.x, ppt.y);
            why = corr < WarpInfo.x ? 6u : (corr > WarpInfo.y ? 7u : 0u);
            // warpClamp: over warpMax, warped all the same, every point nearer than wlim moved as if at wlim, where the
            // correction is warpMax (wb k / (1 - |dz| w) = warpMax with wb = w - wp), as long as the far side's own (wp) is
            // within it
            const float k = (length(delta.xy) + tm * abs(delta.z)) * max(ppt.x, ppt.y);
            if (WarpInfo.z != 0.0 && why == 7u && wp * k / max(1.0 - abs(delta.z) * wp, 0.1) <= WarpInfo.y) {
                const float wl = (WarpInfo.y + wp * k) / max(k + WarpInfo.y * abs(delta.z), 1e-6);
                if (wl > wp && wl < w) {
                    wlim = wl;
                    corr = WarpInfo.y;
                    why = 0u;
                }
            }
        }
    }
    Warp.Store(b + 72u, asuint(wlim));
    if (why == 0u && wlim > 0.0) Warp.Store(b + 76u, Warp.Load(b + 76u) + 1u);
    Warp.Store4(b, uint4(why, asuint(delta)));
    Warp.Store(b + 16u + why * 4u, Warp.Load(b + 16u + why * 4u) + 1u);
    if (why == 0u) {
        Warp.Store(b + 48u, asuint(max(asfloat(Warp.Load(b + 48u)), corr)));
        Warp.Store(b + 52u, Warp.Load(b + 52u) + uint(corr * 16.0 + 0.5));
        if (!isNewest) Warp.Store(b + 64u, Warp.Load(b + 64u) + 1u);
    }
    Warp.Store2(b + 56u, asuint(float2(amax, corr)));
}

#elif TPASS == TP_WARP
// 16 x 16 proxy pixels a group over the whole proxy, the slices in z: see the top of this section.
Texture2DArray<float4>   Proxy : register(t0);   // (read as the UAV writes it: the values stored)
Texture2DArray<float4>   Src : register(t1);
Texture2DArray<float4>   Flow2 : register(t2);
Texture2DArray<float>    WMax : register(t3);
ByteAddressBuffer        Ctrl : register(t4);
ByteAddressBuffer        Warp : register(t5);
Texture2DArray<float>    WMask : register(t6);
RWTexture2DArray<float4> Out : register(u0);
groupshared uint gsT;    // the tile's nearest depth within reach (the alpha, float bits)

#ifndef WARP_ITERS
#define WARP_ITERS 3
#endif
#ifndef WARP_TOL     // hundredths of an output px: a point is where the moved eye sees it if its place is this close
#define WARP_TOL 50
#endif
#ifndef WARP_MASK    // which points move: 3 those in WMASK's cells (see WMASK); 0 all; 1 those in REFINE's
#define WARP_MASK 3  // cells that follow the head (Flow2.w > 0.5), cell by cell; 2 the same, blended between the four nearest
#endif               // cells' centres (0..2: tests)
#ifndef WARP_FILL    // what a gap shows (see above): 1 the background beyond the nearer thing's edge, 0 the unwarped pixel
#define WARP_FILL 1
#endif
#ifndef WARP_SAMPLE  // how the proxy is resampled at a moved point: 1 Keys' cubic (5 bilinear taps, WARP_KEYS), 2 Lanczos-3 (6 x 6,
#define WARP_SAMPLE 1 // kept within the 2 x 2 round it), 0 the nearest pixel (tests)
#endif
#ifndef WARP_KEYS    // Keys' cubic's a, in hundredths: -50 is Catmull-Rom, lower is sharper. A frame shown again is resampled here
#define WARP_KEYS -75 // and its first showing not, so the softer the kernel, the larger the step between them. Measured 2026-12-03
#endif               // (the warp scene, three textures, the table on the GPU, five head paths, B at refreshes shown again, against
                     // Catmull-Rom): -75 whole +0.08 to +0.21 dB, steadiness +0.10 to +0.18, the worst 1 % of the room and
                     // panels lower, of the edges and of what a lean uncovers higher when leaning (+0.4 and +1.3 to +1.6
                     // levels: overshoot); Lanczos-3 +0.05 to +0.18, +0.07 to +0.17, the edges as before, at seven times the
                     // loads. See CLAUDE.md, "Open: depth warp".

static float4 gPj;
static float3 gD;
static float gWp;                     // the inverse depth SteamVR's own warp puts every point at (0: far)
static float2 gOrg, gAreaHi, gBand;   // the area (content output px) and the fade's width on each side (0: none, the border)
static uint gZ;
static float gWlim;                   // points nearer than this inverse depth move as if at it (WPLAN, warpClamp; 0: none)
float WClamp(float w) { return gWlim > 0.0 ? min(w, gWlim) : w; }

// the alpha at input px s (nearest pixel), and how much of the head's movement moves it (0..1): the fade near the area's
// edge, and whether its cell follows the head
float2 WAt(float2 s)
{
    const int2 c = clamp(int2(floor(s)), 0, int2(Size01.xy) - 1);
    const float a = Src.Load(int4(min(uint2(c) + SrcRect.xy, SrcRect.zw - 1u), gZ + Misc.x, 0)).a;
    const float2 o = s * ScaleInfo.xy;   // content output px
    const float2 dl = (o - gOrg) / max(gBand, 1e-3), dh = (gAreaHi - o) / max(gBand, 1e-3);
    float f = saturate(min(min(gBand.x > 0.0 ? dl.x : 9.0, gBand.x > 0.0 ? dh.x : 9.0), min(gBand.y > 0.0 ? dl.y : 9.0, gBand.y > 0.0 ? dh.y : 9.0)));
    if (any(o < gOrg) || any(o > gAreaHi) || !WarpMoves(a)) f = 0.0;   // (no depth, or only a bound: WARP_BOUND)
#if WARP_MASK == 3
    if (f > 0.0) f *= float(uint(WMask.Load(int4(clamp(c / 4, 0, int2(Size23.xy) - 1), gZ, 0))) & 1u);   // (bit 0, WMASK)
#elif WARP_MASK == 1
    if (f > 0.0) f *= Flow2.Load(int4(clamp(c / 4, 0, int2(Size23.xy) - 1), gZ, 0)).w > 0.5 ? 1.0 : 0.0;
#elif WARP_MASK == 2
    if (f > 0.0) {   // (the cells' centres are at 4 i + 2 input px)
        const float2 g = s / 4.0 - 0.5;
        const int2 g0 = int2(floor(g));
        const float2 gf = g - float2(g0);
        float m[4];
        [unroll] for (uint j = 0; j < 4; ++j)
            m[j] = Flow2.Load(int4(clamp(g0 + int2(j & 1u, j >> 1), 0, int2(Size23.xy) - 1), gZ, 0)).w > 0.5 ? 1.0 : 0.0;
        f *= lerp(lerp(m[0], m[1], gf.x), lerp(m[2], m[3], gf.x), gf.y);
    }
#endif
    return float2(a, f);
}

// the inverse depth a point moves by: the plane's where it doesn't move here (f 0), its own where it does
float WEff(float2 af, float wScale) { return gWp + af.y * (WClamp(af.x * wScale) - gWp); }

// where the moved eye's warped picture has the point at tangents t of the frame, inverse depth w (after SteamVR's warp
// at the plane gWp: the identity for w = gWp)
float2 WFwdT(float2 t, float w)
{
    return (gD.xy * gWp * (1.0 + gD.z * w) + t - gD.xy * w) / max((1.0 + gD.z * w) * (1.0 - gD.z * gWp), 0.1);
}
// ... and back: the tangents of the frame whose point (inverse depth w) shows at tq
float2 WInvT(float2 tq, float w) { return tq * (1.0 + gD.z * w) * (1.0 - gD.z * gWp) + gD.xy * (w - gWp * (1.0 + gD.z * w)); }

float4 WSampleCR(float2 o, uint slice)   // Keys' cubic (WARP_KEYS) with 5 bilinear taps at proxy px o (centres at +0.5)
{
    const float a = WARP_KEYS * 0.01;
    const float2 inv = 1.0 / float2(DstRect.zw);
    const float2 t = o - 0.5, tc = floor(t), f = t - tc, g = 1.0 - f;
    const float2 w0 = a * f * g * g, w3 = a * g * f * f;
    const float2 w1 = ((a + 2.0) * f - (a + 3.0)) * f * f + 1.0, w2 = ((a + 2.0) * g - (a + 3.0)) * g * g + 1.0;
    const float2 w12 = w1 + w2;
    const float2 p0 = (tc - 0.5) * inv, p3 = (tc + 2.5) * inv, p12 = (tc + 0.5 + w2 / w12) * inv;
    float4 c = Proxy.SampleLevel(LinearClamp, float3(p12, slice), 0) * (w12.x * w12.y);
    float ws = w12.x * w12.y;
    c += Proxy.SampleLevel(LinearClamp, float3(p12.x, p0.y, slice), 0) * (w12.x * w0.y); ws += w12.x * w0.y;
    c += Proxy.SampleLevel(LinearClamp, float3(p0.x, p12.y, slice), 0) * (w0.x * w12.y); ws += w0.x * w12.y;
    c += Proxy.SampleLevel(LinearClamp, float3(p3.x, p12.y, slice), 0) * (w3.x * w12.y); ws += w3.x * w12.y;
    c += Proxy.SampleLevel(LinearClamp, float3(p12.x, p3.y, slice), 0) * (w12.x * w3.y); ws += w12.x * w3.y;
    return max(c / ws, 0.0);
}

float WSincPi(float x)
{
    x *= 3.14159265;
    return abs(x) < 1e-4 ? 1.0 : sin(x) / x;
}

float4 WSample(float2 o, uint slice)   // the proxy at proxy px o (centres at +0.5), by WARP_SAMPLE
{
#if WARP_SAMPLE == 0
    return Proxy.Load(int4(clamp(int2(floor(o)), 0, int2(DstRect.zw) - 1), slice, 0));
#elif WARP_SAMPLE == 2
    const float2 t = o - 0.5;
    const int2 tc = int2(floor(t));
    const float2 f = t - float2(tc);
    float wx[6], wy[6], sx = 0.0, sy = 0.0;
    [unroll] for (int k = 0; k < 6; ++k) {
        const float dx = f.x - float(k - 2), dy = f.y - float(k - 2);
        wx[k] = WSincPi(dx) * WSincPi(dx / 3.0);
        wy[k] = WSincPi(dy) * WSincPi(dy / 3.0);
        sx += wx[k];
        sy += wy[k];
    }
    const int2 mx = int2(DstRect.zw) - 1;
    float4 c = 0.0, lo = 1e9, hi = -1e9;
    [unroll] for (int j = 0; j < 6; ++j) {
        float4 row = 0.0;
        [unroll] for (int i = 0; i < 6; ++i) {
            const float4 v = Proxy.Load(int4(clamp(tc + int2(i - 2, j - 2), 0, mx), slice, 0));
            row += v * wx[i];
            if (i >= 2 && i <= 3 && j >= 2 && j <= 3) { lo = min(lo, v); hi = max(hi, v); }
        }
        c += row * wy[j];
    }
    return clamp(c / (sx * sy), lo, hi);   // (no ringing beyond the 2 x 2 round it)
#else
    return WSampleCR(o, slice);
#endif
}

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    gZ = gid.z;
    const uint slice = gZ + Misc.x;
    const uint2 q = gid.xy * 16u + gt.xy;   // proxy px
    const uint4 plan = Warp.Load4(gZ * WARP_STRIDE);
    gPj = gZ == 0 ? Proj0 : Proj1;
    gD = asfloat(plan.yzw);
    gWp = WarpDelta[gZ].w;
    gWlim = asfloat(Warp.Load(gZ * WARP_STRIDE + 72u));
    gOrg = float2(UnpackOrg(Ctrl.Load(12)));
    gAreaHi = gOrg + float2(Region.zw);
    // the fade's width: the blend band, and at least twice the largest correction; none along the picture's own border
    const float band = max(float(Misc.w), 2.0 * WarpInfo.y);
    gBand = float2(gOrg.x > 0.5 || gAreaHi.x < float(Size4Out.z) - 0.5 ? band : 0.0, gOrg.y > 0.5 || gAreaHi.y < float(Size4Out.w) - 0.5 ? band : 0.0);
    const float2 tile0 = float2(gid.xy * 16u) - float2(DstRect.xy);   // the tile's corner, content output px
    const bool area = plan.x == 0u && all(tile0 + 16.0 > gOrg) && all(tile0 < gAreaHi);
    // the tile's nearest depth within reach of the largest correction (WMAX's 16 x 16 input px blocks)
    if (gi == 0) gsT = 0u;
    GroupMemoryBarrierWithGroupSync();
    // (lo..hi is at most 5 blocks a side for the default warpMax of 24 output px, at most 10 for the 64 it can be set to)
    if (area && gi < 100) {
        const float reach = WarpInfo.y * ScaleInfo.z;
        const int2 lo = int2(floor((tile0 * ScaleInfo.zw - reach) / 16.0)), hi = int2(floor(((tile0 + 16.0) * ScaleInfo.zw + reach) / 16.0));
        const int2 c = lo + int2(gi % 10u, gi / 10u);
        if (all(c <= hi) && all(c >= 0) && all(c < int2(Size4Out.xy))) {
            uint was;
            InterlockedMax(gsT, asuint(WMax.Load(int4(c, gZ, 0))), was);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (plan.x == 3u) return;   // (WPLAN: not this run's texture to write)
    if (any(q >= DstRect.zw)) return;
    const float4 here = Proxy.Load(int4(q, slice, 0));
    float tileCorr = 0.0;
    const float wScale = 1.0 / max(WarpInfo.w, 1e-6);
    if (area) {   // the most this tile's points can move (as WPLAN's bound, over the tile's tangents)
        const float w = WClamp(asfloat(gsT) * wScale), wb = max(w - gWp, gWp);
        const float2 ta = WTan(tile0 * ScaleInfo.zw, gPj), tb = WTan((tile0 + 16.0) * ScaleInfo.zw, gPj);
        const float tm = max(max(abs(ta.x), abs(tb.x)), max(abs(ta.y), abs(tb.y)));
        const float2 ppt = float2(Size4Out.zw) / float2(gPj.y - gPj.x, gPj.w - gPj.z);
        tileCorr = wb * (length(gD.xy) + tm * abs(gD.z)) / max(1.0 - abs(gD.z) * w, 0.1) * max(ppt.x, ppt.y);
    }
    const float2 oc = float2(q) - float2(DstRect.xy) + 0.5;   // this pixel's centre, content output px
    if (!area || tileCorr < WarpInfo.x || any(oc < 0.0) || any(oc > float2(Size4Out.zw))) {
        Out[uint3(q, slice)] = here;   // (copied as it is: nothing here moves by as much as warpMin)
        return;
    }
    // the point the moved eye sees here: from the nearest depth around, and from this pixel's own
    const float2 sq = oc * ScaleInfo.zw;
    const float2 tq = WTan(sq, gPj);
    float bestA = -1.0;
    float2 bestS = sq;
    // (Each step takes the depth found at the place and the place that depth gives. Once a step finds the depth it came
    // with, the place stays: the steps left would load the same pixels and change nothing, so they are not taken. And the
    // second seed, where it starts with the depth the first started with, ends where the first did, and never wins: it
    // is left out. Most pixels of a plain surface are done with two looks at the depth instead of nine.)
    const float wNear = WClamp(asfloat(gsT) * wScale), wOwn = WEff(WAt(sq), wScale);
    [unroll] for (uint seed = 0; seed < 2; ++seed) {
        [branch] if (seed == 0 || wOwn != wNear) {
            float w = seed == 0 ? wNear : wOwn;
            float2 s = WPix(WInvT(tq, w), gPj);
            float2 af = WAt(s);
            bool still = false;
            [unroll] for (uint it = 0; it < WARP_ITERS; ++it) {
                [branch] if (!still) {
                    const float wn = WEff(af, wScale);
                    if (wn == w) {
                        still = true;
                    } else {
                        w = wn;
                        s = WPix(WInvT(tq, w), gPj);
                        af = WAt(s);
                    }
                }
            }
            const float we = WEff(af, wScale);
            const float res = length((WPix(WFwdT(WTan(s, gPj), we), gPj) - sq) * ScaleInfo.xy);   // output px
            const bool inside = all(s >= 0.0) && all(s <= float2(Size01.xy));
            if (inside && res < WARP_TOL * 0.01 && af.x > bestA) { bestA = af.x; bestS = s; }
        }
    }
    float4 c = here;   // (no point found: just uncovered; the unwarped pixel stays)
    if (bestA >= 0.0) {
        const float2 o = bestS * ScaleInfo.xy;   // its place in the proxy's content (output px)
        if (length(o - oc) >= 0.1) c = WSample(o + float2(DstRect.xy), slice);
    }
#if WARP_FILL
    else {
        // A gap: what the moved eye sees here is hidden in the frame behind something nearer. The frame's background nearest
        // to it lies beyond that thing's edge, the way a point's place in the frame goes as it nears (from far to the
        // nearest depth around): step there from this pixel's own place until the depth is clearly farther, at most as far
        // as the parallax reaches.
        const float2 sFar = WPix(WInvT(tq, gWp), gPj), sNear = WPix(WInvT(tq, WClamp(asfloat(gsT) * wScale)), gPj);
        const float2 span = sNear - sFar;
        const float len = length(span);
        if (len > 0.25) {
            const float2 dir = span / len;
            const float a0 = WAt(sq).x;
            const uint n = min(uint(ceil(len)) + 2u, 40u);
            for (uint i = 1; i <= n; ++i) {
                const float2 si = sq + dir * float(i);
                if (any(si < 0.0) || any(si >= float2(Size01.xy))) break;
                const float ai = WAt(si).x;
                if (ai < a0 * 0.85 - 0.004) {   // (clearly farther: the background)
                    c = WSample((si + dir * 0.5) * ScaleInfo.xy + float2(DstRect.xy), slice);
                    break;
                }
            }
        }
    }
#endif
    Out[uint3(q, slice)] = c;
}
#endif
// =============================================================================================
#elif TPASS == TP_POSE

// [temporal] poseSource, read on the GPU. SteamVR's distortion shader reads, at each eye draw, a table of the last three
// frames it was handed (cb2, SceneTextureIndexConstantBuffer_t: per entry the frame's id, and per eye the projection and
// the pose the game rendered it with; see compositor.cpp), and its pixel shader samples those frames' textures at t0..t2
// (g_tScene[k]: entry k's frame). In the headset SteamVR copies that table at every refresh from a buffer the CPU is never
// seen writing (2026-12-03), so the CPU can't read it, but the GPU can: before a run the CPU couldn't give the compositor's
// poses, the buffer is copied into Table (ours, on the same context), and this pass, one thread, makes the run's parameters
// (TOut, which the CPU copies into the constant buffer the run's passes read): the CPU's own (TIn, all of TParams as it made
// them, with the app's poses or none) with the compositor's put in where the table gives them. The table is checked as
// compositor.cpp's Decode checks it; what fails leaves the CPU's.
//   The run's frame: the newest of the entries whose slots the run's texture is bound at (CompInfo.w; SteamVR binds each
// texture once, the harness its one texture at t0 and at its frame's entry), or of all three when that isn't known. With the
// frame before it in this eye (PState: the stream's record of the frames its runs had) it gives the turn and the movement
// (PoseR0, and with [temporal] frames EyePose0), as StreamNoteCompPose and PrepareStream do on the CPU; where they came
// from is kept too (a change of source: one run without poses, so [temporal] frames drops what it kept).
//   [temporal] depthWarp: the entry the shader shows (g_nSceneTextureIndex, or the fallback when that entry's predicted vsync
// isn't the target). The draws in the headset sample the stream's warped picture for all three slots, so only the run of the
// texture shown makes it: with the eye's movement since that frame was rendered (WarpDelta); the others' WPLAN and WARP are
// not run at all (WArgs zeroed). With a table that fails its checks, WarpFlags.y 2: WPLAN leaves it to the newest's run.
//   [temporal] shownOnly (CI_SHOWNONLY, an experiment): the run of a texture SteamVR doesn't show at this refresh does
// nothing at all: FP and DECIDE are dispatched indirectly (FpArgs) and zeroed here, with every pass's dispatch after them
// (Args) and what DECIDE would tell the CPU of a frame it has already (Ctrl). A new frame in such a texture is found when the
// texture is shown: its run is then the shown one. Only where the entry shown is read right, the run's slots are known, the
// stream has a frame and nothing is to be repainted, reset or primed. Counted whether or not it is on (PStats 160..168), so
// that the log can say whether it would be safe.
#define CI_ON      1u    // (set for every run POSE is issued for)
#define CI_FRAMES  2u    // [temporal] frames: the movement too (PoseR*.w), and the frame's eye pose (EyePose*)
#define CI_WARP    4u    // [temporal] depthWarp: the movement for WMASK (WarpStep)
#define CI_RESET   8u    // the stream's record starts anew
#define CI_APPSRC  16u   // the CPU's own poses in TIn are the app's (where known: PoseInfo.x); else it has none
#define CI_PLANE   32u   // the depth SteamVR's warp puts every point at is known (CompPlane.x)
#define CI_WARPRUN 64u   // this refresh is planned warped: the run's WPLAN and WARP are issued (WArgs)
#define CI_SHOWNONLY 128u   // [temporal] shownOnly: FpArgs, Args, Ctrl and State bound; a run of a texture not shown does nothing
#define POSE_ARGS 40u    // DECIDE's dispatch entries (A_COUNT in temporal.cpp)
// TParams' byte offsets (C++: static_asserts in internal.h)
#define TPO_POSEINFO  336u
#define TPO_POSER0    352u
#define TPO_POSER1    400u
#define TPO_PROJ0     448u
#define TPO_EYEPOSE0  480u
#define TPO_WARPFLAGS 592u
#define TPO_WARPDELTA 608u
#define TPO_WARPSTEP  640u
#define TPO_COMPCUR   672u
#define TPO_COMPINFO  720u
#define TPO_COMPPLANE 736u
#define TPO_BYTES     752u
// PStats (cumulative counts, bytes): 0 runs; 4 their own entry read right; of the runs not counted at 52: 8 posed from the
// compositor, 12 from the app, 16 without poses; 20 source changes; 24 new frames; why an entry wasn't read right: 28 index or
// fallback out of range, 32
// matRendered0 not rigid, 36 matInvRendered0 not its inverse, 40 matProj not an OpenVR projection, 44 its tangents not the
// app's, 48 g_matCurrent0's eye over 25 cm from its eye; 52 not checked: an older frame than the newest this stream's runs had
// (another texture of the eye's, not processed) or an entry never filled; depthWarp: 56 runs of the texture shown (they make
// the warped picture), 60 runs of another texture (no WPLAN, no WARP), 64 the texture shown not known (its entry not read
// right), 68 the eye moved over 5 cm since the frame shown (not warped), 72 the eye's movement since the frame at first
// showings (um, summed), 76 their count, 80 shown again (um), 84 their count, 88 the most (um); 92 runs whose entry shown was
// read right (rigid, its inverse, an OpenVR projection: the warp is planned on that, temporal.cpp's PoseTableOk), 140 those whose
// wasn't; the last entry read right: 96 its frame id, 100 entry, 104 the entry shown, 108 g_nSceneTextureIndex, 112 the eye's
// position (3 floats), 124 the projection's tangents (4 floats); how the shader comes to the entry shown: 144 runs at which
// it is the table's index (its predicted vsync is the target), 148 the fallback, 152 of those: another entry than the index
// (the index's frame is for a later refresh); 156 new frames found in the run of a texture not shown at that refresh (in the
// table before the refresh that shows them); [temporal] shownOnly: 160 runs of a texture known not to be shown at that
// refresh (what it skips, counted whether or not it is on), 164 of them skipped, 168 runs whose slots weren't known
// PState (per stream, 128 bytes): 0 the newest frame's id, 4 1 if there is one, 8 the frame before's id, 12 1 if there is
// one, 16 the newest's eye pose (3 rows: world from eye, the position in w), 64 the one before's, 112 where the last run's
// poses came from (int: -1 nothing yet, 0 none, 1 the app, 2 the compositor), 116 the frame the last run shown showed, 120 1
// if there was one
ByteAddressBuffer   TIn : register(t0);
ByteAddressBuffer   Table : register(t1);
RWByteAddressBuffer PState : register(u0);
RWByteAddressBuffer TOut : register(u1);
RWByteAddressBuffer PStats : register(u2);
RWByteAddressBuffer WArgs : register(u3);   // ([temporal] depthWarp: the stream's WPLAN and WARP dispatch sizes)
// ([temporal] shownOnly: FP's and DECIDE's dispatch size, the dispatch sizes DECIDE writes for every pass after it, what it
// tells the later passes and the CPU (Ctrl), and its state, read here)
RWByteAddressBuffer FpArgs : register(u4);
RWByteAddressBuffer Args : register(u5);
RWByteAddressBuffer Ctrl : register(u6);
RWByteAddressBuffer State : register(u7);

float4 PLoad(uint at) { return asfloat(Table.Load4(at)); }

void PCount(uint at, uint n)
{
    uint was;
    PStats.InterlockedAdd(at, n, was);
}

// The four registers at Table byte `at`, a rigid transform as SteamVR writes them (v' = v M: the axes in reg0..2, the
// position in reg3), as rows of world from eye (the position in w); false if it isn't rigid (compositor.cpp's Rigid)
bool PRigid(uint at, out float4 r[3])
{
    const float4 m0 = PLoad(at), m1 = PLoad(at + 16u), m2 = PLoad(at + 32u), m3 = PLoad(at + 48u);
    r[0] = float4(m0.x, m1.x, m2.x, m3.x);
    r[1] = float4(m0.y, m1.y, m2.y, m3.y);
    r[2] = float4(m0.z, m1.z, m2.z, m3.z);
    float e = abs(m0.w) + abs(m1.w) + abs(m2.w) + abs(m3.w - 1.0);
    e = max(e, max(abs(dot(m0.xyz, m0.xyz) - 1.0), max(abs(dot(m1.xyz, m1.xyz) - 1.0), abs(dot(m2.xyz, m2.xyz) - 1.0))));
    e = max(e, max(abs(dot(m0.xyz, m1.xyz)), max(abs(dot(m0.xyz, m2.xyz)), abs(dot(m1.xyz, m2.xyz)))));
    const float det = dot(m0.xyz, cross(m1.xyz, m2.xyz));
    return e < 2e-3 && det > 0.99 && det < 1.01;
}

// M (at) times its inverse as written (atInv) is the identity, within 2e-3
bool PInverse(uint at, uint atInv)
{
    const float4 i0 = PLoad(atInv), i1 = PLoad(atInv + 16u), i2 = PLoad(atInv + 32u), i3 = PLoad(atInv + 48u);
    float e = 0.0;
    [unroll] for (uint a = 0; a < 4; ++a) {
        const float4 m = PLoad(at + a * 16u);
        const float4 d = m.x * i0 + m.y * i1 + m.z * i2 + m.w * i3 - float4(a == 0u, a == 1u, a == 2u, a == 3u);
        e = max(e, max(max(abs(d.x), abs(d.y)), max(abs(d.z), abs(d.w))));
    }
    return e < 2e-3;
}

// matProj at Table byte `at`: 0 if it is an OpenVR projection whose tangents (t: left, right, raw top, raw bottom) are the
// app's (pj) within 1% of the span; 1 not an OpenVR projection, 2 not the app's
uint PProj(uint at, float4 pj, out float4 t)
{
    const float4 r0 = PLoad(at), r1 = PLoad(at + 16u), r2 = PLoad(at + 32u);
    t = 0.0;
    if (!(abs(r2.w + 1.0) < 1e-3) || !(r0.x > 0.0) || !(abs(r1.y) > 1e-6) || abs(r0.y) + abs(r1.x) > 1e-4) return 1u;
    t = float4((r2.x - 1.0) / r0.x, (r2.x + 1.0) / r0.x, (r2.y - 1.0) / r1.y, (r2.y + 1.0) / r1.y);
    if (pj.y > pj.x) {
        const float sx = pj.y - pj.x, sy = abs(pj.w - pj.z);
        if (abs(t.x - pj.x) > 0.01 * sx || abs(t.y - pj.y) > 0.01 * sx || abs(t.z - pj.z) > 0.01 * sy || abs(t.w - pj.w) > 0.01 * sy)
            return 2u;
    }
    return 0u;
}

[numthreads(1, 1, 1)]
void main()
{
    // the CPU's parameters as they are, then what the table changes
    for (uint i = 0; i < TPO_BYTES; i += 16u) TOut.Store4(i, TIn.Load4(i));
    const uint4 ci = TIn.Load4(TPO_COMPINFO);
    const float4 cpl = asfloat(TIn.Load4(TPO_COMPPLANE));
    const float4 pj = asfloat(TIn.Load4(TPO_PROJ0));
    const uint flags = ci.x, slots = ci.w & 7u, eye = cpl.z > 0.5 ? 1u : 0u;
    float4 cur[3];
    [unroll] for (uint k = 0; k < 3; ++k) cur[k] = asfloat(TIn.Load4(TPO_COMPCUR + k * 16u));
    PCount(0u, 1u);

    // the run's own entry: the newest frame among its slots' (all three when they aren't known)
    const uint index = Table.Load(0u), fallback = ci.z, target = ci.y;
    const uint mask = slots != 0u ? slots : 7u;
    uint own = 0u, ownId = 0u;
    bool found = false;
    [unroll] for (uint e = 0; e < 3; ++e)
        if (mask & (1u << e)) {
            const uint id = Table.Load(16u + e * 928u);
            if (!found || int(id - ownId) > 0) { own = e; ownId = id; }
            found = true;
        }
    // the stream's record of its frames
    uint4 h = PState.Load4(0u);
    int last = asint(PState.Load(112u));
    uint shownId = PState.Load(116u), shownKnown = PState.Load(120u);
    if (flags & CI_RESET) { h = 0u; last = -1; shownId = 0u; shownKnown = 0u; }
    // an older frame than the newest the stream's runs had (another texture of the eye's: it isn't processed), or an entry
    // never filled (id 0): nothing of it is needed, so nothing of it is checked
    const bool older = ownId == 0u || (h.y != 0u && int(ownId - h.x) < 0);
    const bool layout = index <= 2u && fallback <= 2u;
    uint why = 0u;   // (0 read right; else PStats 28 + 4 (why - 1))
    float4 ren[3];
    float4 tang = 0.0;
    ren[0] = 0.0; ren[1] = 0.0; ren[2] = 0.0;
    const uint ob = 16u + own * 928u + 32u + eye * 448u;
    if (!layout) why = 1u;
    else if (older) why = 0u;
    else if (!PRigid(ob + 128u, ren)) why = 2u;
    else if (!PInverse(ob + 128u, ob + 256u)) why = 3u;
    else {
        const uint pw = PProj(ob, pj, tang);
        if (pw != 0u) why = 3u + pw;
        else {
            const float3 d = float3(cur[0].w - ren[0].w, cur[1].w - ren[1].w, cur[2].w - ren[2].w);
            if (dot(d, d) > 0.25 * 0.25) why = 6u;
        }
    }
    const bool ok = why == 0u && !older;
    // the entry the shader shows, read right as an entry (the warp's plan goes by that: temporal.cpp's PoseTableOk)
    const uint shown = layout ? (Table.Load(16u + index * 928u + 8u) != target ? fallback : index) : 0u;
    const uint sb = 16u + shown * 928u + 32u + eye * 448u;
    float4 rs[3];
    float4 tshown;
    const bool shownOk = layout && PRigid(sb + 128u, rs) && PInverse(sb + 128u, sb + 256u) && PProj(sb, pj, tshown) == 0u;
    const bool viaIndex = layout && shown == index && Table.Load(16u + index * 928u + 8u) == target;
    // [temporal] shownOnly: a texture SteamVR doesn't show at this refresh needs nothing now; a new frame in it is found when
    // it is shown. Not while its proxy is to be repainted (TF_FORCE: never written, or the settings changed), the stream
    // starts anew (TF_RESET) or the content probe is primed (TF_PRIME), nor before the stream's first frame.
    const uint misc = TIn.Load(116u);   // (Misc.y)
    const bool notShown = shownOk && slots != 0u && !(slots & (1u << shown)) && (misc & (TF_FORCE | TF_RESET | TF_PRIME)) == 0u;
    const bool skip = notShown && (flags & CI_SHOWNONLY) != 0u && State.Load(4u) != 0u;

    // the frame before this one
    float4 f0[3], f1[3], prev[3];
    [unroll] for (uint k2 = 0; k2 < 3; ++k2) {
        f0[k2] = asfloat(PState.Load4(16u + k2 * 16u));
        f1[k2] = asfloat(PState.Load4(64u + k2 * 16u));
        prev[k2] = f0[k2];
    }
    bool prevOk = false, newer = false;
    if (ok) {
        if (h.y != 0u && ownId == h.x) {   // the same frame again: the one before it is the record's second
            prevOk = h.w != 0u;
            [unroll] for (uint k3 = 0; k3 < 3; ++k3) prev[k3] = f1[k3];
        } else {
            prevOk = h.y != 0u;
            newer = true;
        }
    }
    // (a run that does nothing leaves the record alone: the frame its texture holds is recorded by the run that processes
    // it, at the refresh that shows it. Advanced here, frames listed a refresh before they are shown were processed with
    // the poses gone wrong: the motion's fit at its 64 px limit, the warp at those refreshes as good as none.)
    if (skip) newer = false;
    if (newer) {
        h = uint4(ownId, 1u, h.x, h.y);
        [unroll] for (uint k4 = 0; k4 < 3; ++k4) {
            PState.Store4(64u + k4 * 16u, asuint(f0[k4]));
            PState.Store4(16u + k4 * 16u, asuint(ren[k4]));
        }
    }

    // where the run's poses come from, as PrepareStream decides on the CPU (a change of source: one run without)
    const bool compOk = ok && prevOk;
    const bool cpuKnown = asfloat(TIn.Load(TPO_POSEINFO)) != 0.0;
    const int cpuSrc = (flags & CI_APPSRC) ? 1 : 0;
    const int src = compOk ? 2 : cpuSrc;
    // (the run of an older texture's processes nothing as a rule: it leaves the record of the source alone. But a game
    // frame's pixels can be in its texture a refresh before SteamVR's table lists the frame: the run is then "older" by the
    // table and yet processes a new frame. That frame must not get the app's poses while the stream's come from the
    // compositor (two tracking spaces in the frames kept): it gets none, and DECIDE counts it, TF_OLDER.)
    const bool switched = !older && last >= 0 && src != last && src != 0 && last != 0;
    const bool known = (compOk || (cpuSrc == 1 && cpuKnown)) && !switched && !(older && last == 2);
    if (!older && (known || switched)) last = src;
    // (TF_HOLD: where the texture isn't the one shown at this refresh either, new pixels in it wait for the table: DECIDE.
    // Only once the stream has had a frame of the table's, and where the run's slots are known.)
    const bool holdable = older && h.y != 0u && layout && slots != 0u && !(slots & (1u << shown));
    if (older) TOut.Store(116u, TIn.Load(116u) | TF_OLDER | (holdable ? TF_HOLD : 0u));   // (Misc.y)
    const bool frames = (flags & CI_FRAMES) != 0u;
    const float ds = max(cpl.y, 1e-6);
    if (src == 2 && known) {
        // the turn and the movement from the frame before to this one: rows of Ro^T Rc, and Ro^T (pc - po) (PoseRel)
        const float3 d = float3(ren[0].w - prev[0].w, ren[1].w - prev[1].w, ren[2].w - prev[2].w);
        float3 t;
        [unroll] for (uint r = 0; r < 3; ++r) {
            const float3 ocol = float3(prev[0][r], prev[1][r], prev[2][r]);   // (column r of Ro: row r of Ro^T)
            const float3 row = float3(dot(ocol, float3(ren[0].x, ren[1].x, ren[2].x)), dot(ocol, float3(ren[0].y, ren[1].y, ren[2].y)),
                                      dot(ocol, float3(ren[0].z, ren[1].z, ren[2].z)));
            t[r] = dot(ocol, d);
            TOut.Store4(TPO_POSER0 + r * 16u, asuint(float4(row, frames ? t[r] / ds : 0.0)));
            if (frames) TOut.Store4(TPO_EYEPOSE0 + r * 16u, asuint(ren[r]));
        }
        TOut.Store(TPO_POSEINFO, asuint(1.0));
        if (flags & CI_WARP) TOut.Store4(TPO_WARPSTEP, asuint(float4(t / ds, 1.0)));
    } else if (!known) {
        TOut.Store(TPO_POSEINFO, asuint(0.0));
        if (frames)   // (no movement in the turn's rows then)
            [unroll] for (uint r2 = 0; r2 < 3; ++r2) {
                TOut.Store(TPO_POSER0 + r2 * 16u + 12u, 0u);
                TOut.Store(TPO_POSER1 + r2 * 16u + 12u, 0u);
            }
    }

    // [temporal] shownOnly (see above): the run does nothing
    if (skip) {
        FpArgs.Store3(0u, uint3(0u, 0u, 0u));
        for (uint a = 0u; a < POSE_ARGS; ++a) Args.Store3(a * 12u, uint3(0u, 0u, 0u));
        // (what DECIDE says of a frame it has had already: not the first, not new, the history's origin both ways; the CPU
        // reads it for the timing of a run, the passes after FP for where the region is)
        const uint org = State.Load(60u);
        Ctrl.Store4(0u, uint4(0u, 0u, org, org));
        // (and counts the run as DECIDE counts every run: the CPU compares that count with the runs it issued, to find
        // command lists the driver didn't run)
        State.Store(52u, State.Load(52u) + 1u);
        PCount(164u, 1u);
    }

    // [temporal] depthWarp: only the run of the texture shown makes the warped picture
    if (flags & CI_WARPRUN) {
        if (shownOk) {   // (which texture is shown is known)
            if (slots != 0u && !(slots & (1u << shown))) {
                WArgs.Store3(0u, uint3(0u, 0u, 0u));
                WArgs.Store3(12u, uint3(0u, 0u, 0u));
                PCount(60u, 1u);
            } else {
                PCount(56u, 1u);
                if (flags & CI_PLANE) {
                    // the eye's movement since the frame shown was rendered, in that frame's eye space: R^T (current - render)
                    const float3 d = float3(cur[0].w - rs[0].w, cur[1].w - rs[1].w, cur[2].w - rs[2].w);
                    const float3 dl = float3(dot(float3(rs[0].x, rs[1].x, rs[2].x), d), dot(float3(rs[0].y, rs[1].y, rs[2].y), d),
                                             dot(float3(rs[0].z, rs[1].z, rs[2].z), d));
                    const float len = length(dl);
                    if (len <= 0.05) {
                        TOut.Store4(TPO_WARPDELTA, asuint(float4(dl, cpl.x)));
                        TOut.Store(TPO_WARPFLAGS, 1u);
                    } else {
                        PCount(68u, 1u);
                    }
                    const uint sid = Table.Load(16u + shown * 928u), um = uint(min(len, 4.0) * 1e6);
                    const bool first = shownKnown == 0u || sid != shownId;
                    PCount(first ? 72u : 80u, um);
                    PCount(first ? 76u : 84u, 1u);
                    uint was;
                    PStats.InterlockedMax(88u, um, was);
                    shownId = sid;
                    shownKnown = 1u;
                }
            }
        } else {
            TOut.Store(TPO_WARPFLAGS + 4u, 2u);
            PCount(64u, 1u);
        }
    }

    PState.Store4(0u, h);
    PState.Store3(112u, uint3(asuint(last), shownId, shownKnown));

    if (ok) PCount(4u, 1u);
    else if (why != 0u) PCount(24u + why * 4u, 1u);
    if (older) PCount(52u, 1u);
    PCount(shownOk ? 92u : 140u, 1u);
    if (!older) PCount(src == 2 && known ? 8u : (src == 1 && known ? 12u : 16u), 1u);
    if (switched) PCount(20u, 1u);
    if (newer) PCount(24u, 1u);
    if (layout) PCount(viaIndex ? 144u : 148u, 1u);
    if (layout && !viaIndex && fallback != index) PCount(152u, 1u);
    if (newer && layout && slots != 0u && !(slots & (1u << shown))) PCount(156u, 1u);
    if (notShown) PCount(160u, 1u);
    if (slots == 0u) PCount(168u, 1u);
    if (ok) {   // the last entry read right, for the log
        PStats.Store4(96u, uint4(ownId, own, shown, index));
        PStats.Store3(112u, asuint(float3(ren[0].w, ren[1].w, ren[2].w)));
        PStats.Store4(124u, asuint(tang));
    }
}
// =============================================================================================
#elif TPASS == TP_COPY

// The motion passes only ever read L1..L4 of the previous frame, and only around the region.
Texture2DArray<float>   C1 : register(t0);
Texture2DArray<float>   C2 : register(t1);
Texture2DArray<float>   C3 : register(t2);
Texture2DArray<float>   C4 : register(t3);
Texture2DArray<float4>  FlowCur : register(t4);
RWTexture2DArray<float> P1 : register(u0);
RWTexture2DArray<float> P2 : register(u1);
RWTexture2DArray<float> P3 : register(u2);
RWTexture2DArray<float> P4 : register(u3);
RWTexture2DArray<float4> FlowPrevOut : register(u4);
#if OFCOPY   // FSR 3's flow: its levels 5..7 too
Texture2DArray<float>   C5 : register(t5);
Texture2DArray<float>   C6 : register(t6);
Texture2DArray<float>   C7 : register(t7);
RWTexture2DArray<float> P5 : register(u5);
RWTexture2DArray<float> P6 : register(u6);
RWTexture2DArray<float> P7 : register(u7);
#endif

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    // each level's built part (WorkLo .. WorkHi), from this thread's place in it
    uint3 i1 = uint3(WorkLo(1) + id.xy, id.z), i2 = uint3(WorkLo(2) + id.xy, id.z);
    uint3 i3 = uint3(WorkLo(3) + id.xy, id.z), i4 = uint3(WorkLo(4) + id.xy, id.z);
    if (all(i2.xy < WorkHi(2))) FlowPrevOut[i2] = FlowCur.Load(int4(i2, 0));
    if (all(i1.xy < WorkHi(1))) P1[i1] = C1.Load(int4(i1, 0));
    if (all(i2.xy < WorkHi(2))) P2[i2] = C2.Load(int4(i2, 0));
    if (all(i3.xy < WorkHi(3))) P3[i3] = C3.Load(int4(i3, 0));
    if (all(i4.xy < WorkHi(4))) P4[i4] = C4.Load(int4(i4, 0));
#if OFCOPY
    uint3 i5 = uint3(WorkLo(5) + id.xy, id.z), i6 = uint3(WorkLo(6) + id.xy, id.z), i7 = uint3(WorkLo(7) + id.xy, id.z);
    if (all(i5.xy < WorkHi(5))) P5[i5] = C5.Load(int4(i5, 0));
    if (all(i6.xy < WorkHi(6))) P6[i6] = C6.Load(int4(i6, 0));
    if (all(i7.xy < WorkHi(7))) P7[i7] = C7.Load(int4(i7, 0));
#endif
}

#endif
