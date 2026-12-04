// The pose scene (VRUPSCALE_TEST_ONLY=pose, tools/ab/pose.sh): a room in 3D seen through a real VR
// projection (a Bigscreen Beyond 2e's: wide and off-centre, each pixel at its tangent), with the head
// turning, tilting and moving as it does in VR. A head turn then moves the picture the way it does in a
// headset: more at the edges than in the middle, and up or down as well as sideways away from the centre
// lines. (The other scenes move the picture by a shift, which an affine model fits exactly.) Panels at
// several distances in front of the walls give parallax, and an object moves on its own. Alpha holds each
// pixel's inverse depth, kPoseDepthC / distance (planar, as a depth buffer has it), 8 bits, as an avatar
// shader could put it there.
//
// Three runs over the same frames: FSR 1, temporal with VRUPSCALE_TEST_EXTRA ("A"), and temporal with
// VRUPSCALE_TEST_EXTRA and VRUPSCALE_TEST_EXTRA2 ("B", default depth=alpha). The table compares them with
// ground truth per region:
//   room      the walls, floor and ceiling (1.6 to 7 m away), away from edges and from anything just uncovered
//   panels    the panels (0.65 to 2.2 m), likewise
//   edges     within 2 output px of where one surface meets another in front of or behind it
//   revealed  points hidden behind something nearer in any of the last 4 frames (disocclusion)
//   object    the moving object
//   steadiness  room and panels: how much a point's error changes from one frame to the next
//   two eyes  room and panels that both eyes see: the left eye's error minus the right eye's at the same point
//             of the scene. What the eyes get wrong alike (softness) cancels; what they get wrong differently
//             (shimmer, noise, a ghost in one eye) stays, and that is what the two eyes can't fuse.
// and the DLL's motion per refinement cell of eye 0 against the true motion.
//
// Environment: VRUPSCALE_TEST_TURN (the head's turn per frame, degrees: 0.5 is about 11 degrees a second
// at 22 fps), VRUPSCALE_TEST_PARALLAX (its sideways movement per frame, cm), VRUPSCALE_TEST_STICK (turning
// with the stick per frame, degrees: the camera turns, the head's pose doesn't), VRUPSCALE_TEST_MEASURE
// (the centred part of the output measured, a fraction of its width and height; 1 = all), W, H, FACTOR,
// FRAMES (default 640 x 640 at 1.3, 24 frames), VRUPSCALE_TEST_SEED (the head's path; 4242), VRUPSCALE_TEST_IPD (the
// eyes' distance, m; 0.064), VRUPSCALE_TEST_ANIM (the first panel's picture scrolls by so many world px a frame: a
// video on a wall, something that changes where nothing moves), VRUPSCALE_TEST_OBJV (the object's speed, m a frame;
// 0.012: at 1.25 m, 640 px wide, 0.001 is a quarter of a pixel a frame), VRUPSCALE_TEST_WALK (walking forward with
// the stick, m a frame: like its turning, the head's pose doesn't show it),
// VRUPSCALE_TEST_TREMOR (the head's tremor, times the usual 0.03 degrees a frame), VRUPSCALE_TEST_SHARPNESS
// (0.5; 0: what was accumulated, unsharpened), VRUPSCALE_TEST_DUMP=n (the last n frames' truth and outputs as
// raw RGBA files, pose_<gt|in|f|a|b>_e<eye>_<frame>.raw, for other measures, NVIDIA's FLIP for one).
//
// The poses (VRUPSCALE_TEST_POSES=1): each frame's head pose (without the stick's turning, as SteamVR
// reports it) goes to the DLL as the app would send it; VRUPSCALE_TEST_POSE_LAG=1 sends it one frame late, and
// VRUPSCALE_TEST_POSE_RACE=p a frame late with the chance p, each frame on its own (on time otherwise).
// VRUPSCALE_TEST_POSE_PAUSE=1 sends them as the app does since 2026-12-03: none while the DLL says the compositor's own
// poses serve every run (VuPoseShare::paused); VRUPSCALE_TEST_CB_BREAK=n has the compositor's poses refused in B from frame
// n on (its matrices written transposed), so that the DLL must ask for the app's again.
// VRUPSCALE_TEST_POSE_WINDOW=1 draws both eyes over a window before each frame's eye draws, as SteamVR's VR View could;
// =2 records those draws into the command list of the first eye draw (a texture drawn twice in one list).
// VRUPSCALE_TEST_NODEPTH=all|edge|toggle puts alpha 255 (no depth) into every frame, a band round the picture (the lens
// mask), or frames 8 to 15 (the avatar shader toggled off and on); =near puts 254 everywhere (the avatar shader where the
// camera's depth texture is missing).
// VRUPSCALE_TEST_GAZE=1 has the temporal area follow a gaze that wanders over the picture ([eyes] followGaze=1): the region
// and the work area move from frame to frame (PoseGazeStart).
// SteamVR's own record of each frame ([temporal] poseSource): VRUPSCALE_TEST_CB=map|update|offset|copy|ring|hidden writes the distortion
// shader's constant buffers with the true eye poses and binds them at the eye draws (temporal_tests.inc's CompBind says
// how each way writes them; hidden: the table of frames copied from a buffer the DLL doesn't see written, between command
// lists, as in the headset, which the DLL then reads on the GPU), VRUPSCALE_TEST_CB_FALLBACK=1 makes the table's index
// stale (the shader's fallback entry is the right one), VRUPSCALE_TEST_CB_TRANSPOSE=1 writes the matrices transposed (the
// reader must refuse them). With them the eye's texture is bound at t0 and at its frame's entry too (DrawEye: SteamVR's
// pixel shader samples entry k's frame at tk, and the DLL goes by that).
//
// Jitter (VRUPSCALE_TEST_JITTER: px from one end to the other at the picture's centre, 1 = half a pixel
// either way; a Halton sequence of VRUPSCALE_TEST_JITTER_N phases, 8), by VRUPSCALE_TEST_JITTER_MODE:
//   rot   the head's pose is turned, as a SteamVR driver could turn it: the game's picture, the truth and the
//         poses sent all have it (SteamVR's compositor takes a frame's own pose out again when it shows it).
//         The picture moves more at its edges than in the middle.
//   proj  the projection is shifted, as a driver could shift it: the game's picture and the truth have it, the
//         poses don't. The picture moves by the same amount everywhere.
//   cam   the game's camera is shifted for the picture it renders and the upscaler is told by how much, as a
//         game does for DLSS or FSR: the truth and the true motion are the unshifted camera's. Only B gets
//         these frames (it needs a variant that knows, ORACLE & 4); FSR 1 and A get the unshifted ones.
//
// Other upscalers (programs outside this repository that run DLSS or FSR on the frames):
// VRUPSCALE_TEST_EXPORT=<folder> writes what a game would hand an upscaler, per frame i and eye e: c_e<e>_<i>.raw
// (the game's frame, RGBA8, alpha the 8-bit inverse depth; with cam jitter the shifted frame), z_e<e>_<i>.f32 (each
// pixel's depth, m, float), m_e<e>_<i>.f32 (each pixel's motion: where its point was in the frame before minus where
// it is, input px, x then y, float; without the jitter, as a game's motion vectors are), and meta.txt (sizes, then
// each frame's jitter). VRUPSCALE_TEST_EVAL=<folder>[,<folder>...] measures outputs made from them, o_e<e>_<i>.raw
// (RGBA8, the output's size), like the runs' own. VRUPSCALE_TEST_NORUN=1 leaves the DLL's three runs out.
//
// Variants and the truth (tools/ab/oracle.sh): VRUPSCALE_TEST_OVERRIDES names a folder of <SHADER>.cso files
// (tools/ab/variant.sh) that B runs in place of the DLL's own shaders, VRUPSCALE_TEST_OVERRIDES_A one for A.
// VRUPSCALE_TEST_ORACLE=1 hands B (and A, if it has overrides) the scene's truth per output pixel: where its
// point was in the frame before, and whether it was seen there (temporal.hlsl's ORACLE variants read it).

#include "../src/permutations.h"

struct P3 { double x, y, z; };
static P3 P3Add(P3 a, P3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static P3 P3Sub(P3 a, P3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static P3 P3Mul(P3 a, double s) { return { a.x * s, a.y * s, a.z * s }; }

struct R3 { double m[9]; };   // row-major
static P3 RMul(const R3 &r, P3 v) { return { r.m[0] * v.x + r.m[1] * v.y + r.m[2] * v.z, r.m[3] * v.x + r.m[4] * v.y + r.m[5] * v.z,
                                             r.m[6] * v.x + r.m[7] * v.y + r.m[8] * v.z }; }
static P3 RTMul(const R3 &r, P3 v) { return { r.m[0] * v.x + r.m[3] * v.y + r.m[6] * v.z, r.m[1] * v.x + r.m[4] * v.y + r.m[7] * v.z,
                                              r.m[2] * v.x + r.m[5] * v.y + r.m[8] * v.z }; }
static R3 RMulR(const R3 &a, const R3 &b)
{
    R3 o;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) o.m[i * 3 + j] = a.m[i * 3] * b.m[j] + a.m[i * 3 + 1] * b.m[3 + j] + a.m[i * 3 + 2] * b.m[6 + j];
    return o;
}
static R3 RotY(double a) { const double c = cos(a), s = sin(a); return { { c, 0, s, 0, 1, 0, -s, 0, c } }; }
static R3 RotX(double a) { const double c = cos(a), s = sin(a); return { { 1, 0, 0, 0, c, -s, 0, s, c } }; }
static R3 RotZ(double a) { const double c = cos(a), s = sin(a); return { { c, -s, 0, s, c, 0, 0, 0, 1 } }; }

// OpenVR's camera: -Z forward, +Y up, +X right. Each eye's projection as SteamVR reports it (tangents left,
// right, raw top, raw bottom; the picture's top edge is at raw bottom, the positive one).
static const double kPoseProj[2][4] = { { -1.41254, 0.89592, -1.31704, 0.95767 }, { -0.92093, 1.38990, -1.36232, 0.93908 } };
static double g_poseIpd = 0.064;   // VRUPSCALE_TEST_IPD (m). The eyes' pictures differ by px per tangent x this / distance: at
                                    // 640 px a headset's 2740 px per eye is matched by 0.274 (the default is the real 64 mm)
static const double kPoseDepthC = 0.25;   // alpha = kPoseDepthC / distance (m)

struct PQuad {
    int axis;            // 0: x = pos, (a, b) = (z, y); 1: y = pos, (a, b) = (x, z); 2: z = pos, (a, b) = (x, y)
    double pos, a0, a1, b0, b1;
    float scale, offA, offB;   // texture: world px per m, offset
    V3 tint;
    int id;              // 0 the room, 1.. the panels
};
static const PQuad kPoseQuads[] = {
    { 2, -6.0, -4.0, 4.0, -1.6, 2.6, 120.0f, 300.0f, 200.0f, { 1.0f, 1.0f, 1.0f }, 0 },          // back wall
    { 0, -4.0, -6.0, 4.0, -1.6, 2.6, 150.0f, 900.0f, 300.0f, { 0.9f, 0.95f, 1.0f }, 0 },         // left wall
    { 0, 4.0, -6.0, 4.0, -1.6, 2.6, 150.0f, 1300.0f, 900.0f, { 1.0f, 0.95f, 0.9f }, 0 },         // right wall
    { 1, -1.6, -4.0, 4.0, -6.0, 4.0, 200.0f, 1000.0f, 1000.0f, { 0.85f, 0.85f, 0.8f }, 0 },      // floor
    { 1, 2.6, -4.0, 4.0, -6.0, 4.0, 120.0f, 400.0f, 1500.0f, { 0.95f, 0.95f, 0.95f }, 0 },       // ceiling
    { 2, 4.0, -4.0, 4.0, -1.6, 2.6, 120.0f, 1700.0f, 100.0f, { 1.0f, 1.0f, 1.0f }, 0 },          // wall behind
    { 2, -2.2, -1.6, -0.4, -0.9, 0.9, 400.0f, 700.0f, 700.0f, { 0.55f, 0.65f, 0.85f }, 1 },      // a panel
    { 2, -0.95, 0.15, 0.45, -1.4, 0.6, 600.0f, 1500.0f, 500.0f, { 0.85f, 0.6f, 0.45f }, 2 },     // a post
    { 2, -1.45, 0.55, 1.4, -0.35, 0.25, 500.0f, 300.0f, 1600.0f, { 0.6f, 0.8f, 0.55f }, 3 },     // a box
    { 2, -0.65, -0.7, 0.9, -0.75, -0.62, 700.0f, 1200.0f, 1200.0f, { 0.85f, 0.8f, 0.5f }, 4 },   // a rail
};
static const int kPoseQuadCount = (int)(sizeof(kPoseQuads) / sizeof(kPoseQuads[0]));
static const int kPoseObjId = 5;
static const double kPoseObjV = 0.012;   // m per frame
// The object's plane and size (m). The warp scene's VRUPSCALE_TEST_OBJZ (distance, m; 1.25) puts it nearer or farther, its
// size and place scaled with it so that it covers the same part of the picture (PoseObjAt): with OBJV the head's own
// speed it then moves along with the head, as the user's body or hands can, at a distance down to the avatar shader's
// 0.25 m (and nearer: the shader writes 254 there, as PoseRender does).
static double kPoseObjZ = -1.25, kPoseObjW = 0.35, kPoseObjY0 = -0.2, kPoseObjY1 = 0.15;
static double PoseObjAt(double dist)   // (the scale for the object's left edge at the start: -0.9 m at 1.25 m)
{
    const double s = dist / 1.25;
    kPoseObjZ = -dist;
    kPoseObjW = 0.35 * s;
    kPoseObjY0 = -0.2 * s;
    kPoseObjY1 = 0.15 * s;
    return s;
}

enum { kJitNone = 0, kJitRot, kJitProj, kJitCam };
static int g_poseJit = kJitNone;   // VRUPSCALE_TEST_JITTER_MODE (see the top of the file)

struct PoseFrame {
    double yaw, pitch, roll;   // the head's turn (radians)
    P3 head;                   // its position (m)
    double stick;              // turning with the stick so far (radians, about the vertical through the start)
    double objX;               // the object's left edge (m)
    double jyaw = 0, jpitch = 0;   // jitter by turning the head (rot), radians
    double jx = 0, jy = 0;         // jitter by shifting the picture (proj, cam), input px
    double anim = 0;               // VRUPSCALE_TEST_ANIM: how far the first panel's picture has scrolled (world px)
    double walk = 0;               // VRUPSCALE_TEST_WALK: how far the stick has moved the player forward (m)
};

struct PoseCam { R3 r; P3 p; double jx = 0, jy = 0; };   // world from camera, the eye's position, the picture's shift (input px)

static R3 HeadRot(const PoseFrame &f) { return RMulR(RotY(f.yaw + f.jyaw), RMulR(RotX(f.pitch + f.jpitch), RotZ(f.roll))); }

// game: the camera the game renders its picture with (with cam jitter, the only one that is shifted)
static PoseCam PoseCamera(const PoseFrame &f, int eye, bool game = false)
{
    const R3 hr = HeadRot(f), sr = RotY(f.stick);
    PoseCam c;
    c.r = RMulR(sr, hr);
    c.p = RMul(sr, P3Add(f.head, RMul(hr, { eye ? 0.5 * g_poseIpd : -0.5 * g_poseIpd, 0.0, 0.0 })));
    c.p.z -= f.walk;   // (walking with the stick moves the playspace, like its turning: the head's pose doesn't show it)
    if (g_poseJit == kJitProj || (g_poseJit == kJitCam && game)) { c.jx = f.jx; c.jy = f.jy; }
    return c;
}

// screen (input px, pixel centres at +0.5) <-> the direction (u, v, -1) in the eye's camera. A shifted
// picture (c.jx, c.jy) shows at s what the unshifted one shows at s + the shift.
static P3 PoseDir(int eye, int W, int H, double sx, double sy)
{
    const double *p = kPoseProj[eye];
    return { p[0] + sx / W * (p[1] - p[0]), p[3] - sy / H * (p[3] - p[2]), -1.0 };
}
static P3 PoseDirC(const PoseCam &c, int eye, int W, int H, double sx, double sy) { return PoseDir(eye, W, H, sx + c.jx, sy + c.jy); }
static bool PoseProject(const PoseCam &c, int eye, int W, int H, P3 X, double &sx, double &sy, double *zOut = nullptr)
{
    const P3 x = RTMul(c.r, P3Sub(X, c.p));
    if (x.z > -1e-6) return false;
    const double u = x.x / -x.z, v = x.y / -x.z, *p = kPoseProj[eye];
    sx = (u - p[0]) / (p[1] - p[0]) * W - c.jx;
    sy = (p[3] - v) / (p[3] - p[2]) * H - c.jy;
    if (zOut) *zOut = -x.z;
    return true;
}

struct PHit { double t; int id; P3 x; };

// The nearest surface along O + t D (t: the planar depth when D is a camera direction (u, v, -1)).
static PHit PoseCast(P3 O, P3 D, double objX)
{
    PHit h = { 1e30, -1, { 0, 0, 0 } };
    for (int i = 0; i < kPoseQuadCount; ++i) {
        const PQuad &q = kPoseQuads[i];
        const double o = q.axis == 0 ? O.x : (q.axis == 1 ? O.y : O.z), d = q.axis == 0 ? D.x : (q.axis == 1 ? D.y : D.z);
        if (fabs(d) < 1e-12) continue;
        const double t = (q.pos - o) / d;
        if (t <= 1e-6 || t >= h.t) continue;
        const P3 x = P3Add(O, P3Mul(D, t));
        const double a = q.axis == 0 ? x.z : x.x, b = q.axis == 1 ? x.z : x.y;
        if (a < q.a0 || a > q.a1 || b < q.b0 || b > q.b1) continue;
        h = { t, i, x };
    }
    if (fabs(D.z) > 1e-12) {   // the object
        const double t = (kPoseObjZ - O.z) / D.z;
        if (t > 1e-6 && t < h.t) {
            const P3 x = P3Add(O, P3Mul(D, t));
            if (x.x >= objX && x.x <= objX + kPoseObjW && x.y >= kPoseObjY0 && x.y <= kPoseObjY1) h = { t, -2, x };
        }
    }
    return h;
}

static int PoseId(const PHit &h) { return h.id == -2 ? kPoseObjId : (h.id < 0 ? 0 : kPoseQuads[h.id].id); }

static V3 PoseColor(const World &Wd, const PHit &h, double objX, double anim = 0.0)
{
    if (h.id == -2) {
        const float u = (float)((h.x.x - objX) / kPoseObjW * 64.0), v = (float)((kPoseObjY1 - h.x.y) / kPoseObjW * 64.0);
        return ObjectColor(u, v);
    }
    if (h.id < 0) return { 0.0f, 0.0f, 0.0f };
    const PQuad &q = kPoseQuads[h.id];
    const double a = q.axis == 0 ? h.x.z : h.x.x, b = q.axis == 1 ? h.x.z : h.x.y;
    if (q.id != 0 && std::min(std::min(a - q.a0, q.a1 - a), std::min(b - q.b0, q.b1 - b)) < 0.006) return { 0.05f, 0.05f, 0.06f };
    // (the first panel's picture scrolls with VRUPSCALE_TEST_ANIM: something that changes on a surface that stands still, a video)
    float wx = fmodf((float)(a * q.scale) + q.offA + (q.id == 1 ? (float)anim : 0.0f), (float)Wd.w),
          wy = fmodf((float)(-b * q.scale) + q.offB, (float)Wd.h);
    if (wx < 0) wx += Wd.w;
    if (wy < 0) wy += Wd.h;
    const V3 c = Wd.At(wx, wy);
    return { c.r * q.tint.r, c.g * q.tint.g, c.b * q.tint.b };
}

// Runs fn(y) for y in [0, h) on several threads.
template <class Fn> static void PoseParallel(int h, Fn fn)
{
    struct Job { Fn *fn; int y0, y1; };
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const int n = std::max(1, std::min(16, (int)si.dwNumberOfProcessors));
    std::vector<Job> jobs(n);
    std::vector<HANDLE> th(n);
    for (int k = 0; k < n; ++k) {
        jobs[k] = { &fn, h * k / n, h * (k + 1) / n };
        th[k] = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            Job *j = (Job *)p;
            for (int y = j->y0; y < j->y1; ++y) (*j->fn)(y);
            return 0;
        }, &jobs[k], 0, nullptr);
    }
    WaitForMultipleObjects(n, th.data(), TRUE, INFINITE);
    for (HANDLE t : th) CloseHandle(t);
}

// w x h pixels of eye `eye` (scale: input px per pixel), 4x4 supersampled; alpha the inverse depth at the
// pixel's centre when `depth`. game: the game's picture (with cam jitter, its camera is shifted).
static Image PoseRender(const World &Wd, const PoseFrame &f, int eye, int W, int H, int w, int h, bool depth, bool game = false)
{
    Image im;
    im.w = w; im.h = h;
    im.px.resize(size_t(w) * h * 4);
    const PoseCam c = PoseCamera(f, eye, game);
    const double scale = (double)W / w;
    PoseParallel(h, [&](int y) {
        for (int x = 0; x < w; ++x) {
            float r = 0, g = 0, b = 0;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) {
                    const P3 d = RMul(c.r, PoseDirC(c, eye, W, H, (x + (i + 0.5) / 4.0) * scale, (y + (j + 0.5) / 4.0) * scale));
                    const PHit hit = PoseCast(c.p, d, f.objX);
                    const V3 col = PoseColor(Wd, hit, f.objX, f.anim);
                    r += col.r; g += col.g; b += col.b;
                }
            float *p = im.at(x, y);
            p[0] = r / 16; p[1] = g / 16; p[2] = b / 16; p[3] = 1.0f;
            if (depth) {
                const PHit hit = PoseCast(c.p, RMul(c.r, PoseDirC(c, eye, W, H, (x + 0.5) * scale, (y + 0.5) * scale)), f.objX);
                p[3] = (float)std::min(254.0 / 255.0, kPoseDepthC / std::max(hit.t, 1e-3));   // (at most 254, as the avatar shader)
            }
        }
    });
    return Quantize8(im);
}

// Where the point seen at screen (sx, sy) of frame a (eye e) was in frame b; false if it was behind the eye.
static bool PosePrev(const PoseFrame &a, const PoseFrame &b, int eye, int W, int H, const PHit &hit, double &px, double &py)
{
    P3 X = hit.x;
    if (hit.id == -2) X.x -= a.objX - b.objX;   // the object moves on its own
    return PoseProject(PoseCamera(b, eye), eye, W, H, X, px, py);
}

struct PoseSeq {
    int w = 0, h = 0, ow = 0, oh = 0, frames = 0;
    std::vector<PoseFrame> f;
    std::vector<Image> in[2], gt[2];
    std::vector<Image> inJ[2];   // cam jitter: the game's frames, from its shifted camera (in: from the unshifted one)
};

struct PoseResult {
    Acc room, panels, edges, revealed, obj, all, flicker;
    size_t n[5] = {};
    Image lastOut, lastGt;
    double fErr[3] = {}, fConf[3] = {}, fGlob[3] = {}, fErrG[3] = {}, fErrMax[3] = {};
    size_t fN[3] = {};
    double binoSe = 0, binoSe0 = 0;   // the two eyes: squared difference of their errors, and the left eye's own squared error
    size_t binoN = 0;
    uint32_t hash = 2166136261u;      // of every picture drawn (FNV-1a): equal runs, equal hashes
    int pausedFrames = 0;             // (VRUPSCALE_TEST_POSE_PAUSE: frames at which the DLL didn't need the app's poses,
    double resumeMs = -1.0;           // and how long after the compositor's were refused it asked again; -1: it didn't)
    double BinoPsnr() const { return binoN ? (binoSe > 0 ? 10.0 * log10(double(binoN) / binoSe) : 99.0) : 0.0; }
    double BinoOwn() const { return binoN ? (binoSe0 > 0 ? 10.0 * log10(double(binoN) / binoSe0) : 99.0) : 0.0; }
};

static float PoseEnvF(const char *name, float def) { return EnvStr(name)[0] ? (float)atof(EnvStr(name)) : def; }

static double PoseHalton(int k, int base)
{
    double f = 1.0, r = 0.0;
    for (; k > 0; k /= base) { f /= base; r += f * (k % base); }
    return r;
}

static PoseSeq MakePoseSequence(const World &Wd, int W, int H, int OW, int OH, int frames, uint32_t seed)
{
    PoseSeq q;
    q.w = W; q.h = H; q.ow = OW; q.oh = OH; q.frames = frames;
    const double kDeg = 3.14159265358979 / 180.0;
    const double turn = PoseEnvF("VRUPSCALE_TEST_TURN", 0.5f) * kDeg, par = PoseEnvF("VRUPSCALE_TEST_PARALLAX", 0.3f) * 0.01,
                 stick = PoseEnvF("VRUPSCALE_TEST_STICK", 0.0f) * kDeg, tremor = PoseEnvF("VRUPSCALE_TEST_TREMOR", 1.0f);
    const double jit = g_poseJit != kJitNone ? PoseEnvF("VRUPSCALE_TEST_JITTER", 0.0f) : 0.0;
    const int jn = std::max(1, (int)PoseEnvF("VRUPSCALE_TEST_JITTER_N", 8.0f));
    Rng rng(seed);
    PoseFrame cur = { 0.0, -0.05, 0.0, { 0.0, 0.0, 0.0 }, 0.0, -0.9 };
    for (int i = 0; i < frames; ++i) {
        PoseFrame f = cur;
        if (jit > 0.0) {   // this frame's jitter (not carried into the next frame's pose)
            const double hx = (PoseHalton(i % jn + 1, 2) - 0.5) * jit, hy = (PoseHalton(i % jn + 1, 3) - 0.5) * jit;
            if (g_poseJit == kJitRot) {   // (a turn by a moves the picture's centre by a times the px per tangent)
                f.jyaw = hx * (kPoseProj[0][1] - kPoseProj[0][0]) / W;
                f.jpitch = hy * (kPoseProj[0][3] - kPoseProj[0][2]) / H;
            } else {
                f.jx = hx; f.jy = hy;
            }
        }
        q.f.push_back(f);
        // the turn's speed varies (it speeds up and slows down), with a little tremor; tilting less
        cur.yaw += turn * (0.75 + 0.25 * sin(6.2831853 * i / 16.0)) + tremor * (0.03 * kDeg * rng.N());
        cur.pitch += 0.35 * turn * sin(6.2831853 * i / 20.0 + 1.0) + tremor * (0.03 * kDeg * rng.N());
        cur.roll += 0.1 * turn * sin(6.2831853 * i / 12.0) + tremor * (0.02 * kDeg * rng.N());
        cur.head.x += par * (0.5 + 0.9 * rng.N());
        cur.head.y += par * (0.15 + 0.6 * rng.N());
        cur.head.z += par * 0.3 * rng.N();
        cur.stick += stick;
        cur.objX += PoseEnvF("VRUPSCALE_TEST_OBJV", (float)kPoseObjV);
        cur.anim += PoseEnvF("VRUPSCALE_TEST_ANIM", 0.0f);
        cur.walk += PoseEnvF("VRUPSCALE_TEST_WALK", 0.0f);
    }
    // VRUPSCALE_TEST_NODEPTH: alpha 255 (no depth, as VRChat writes it where the avatar shader doesn't) over every frame
    // (all), a band round the picture as the lens mask (edge), or frames 8 to 15 only (toggle: the shader off and on)
    const std::string nd = EnvStr("VRUPSCALE_TEST_NODEPTH");
    for (int i = 0; i < frames; ++i)
        for (int e = 0; e < 2; ++e) {
            q.in[e].push_back(PoseRender(Wd, q.f[i], e, W, H, W, H, true));
            q.gt[e].push_back(PoseRender(Wd, q.f[i], e, W, H, OW, OH, false));
            if (g_poseJit == kJitCam) q.inJ[e].push_back(PoseRender(Wd, q.f[i], e, W, H, W, H, true, true));
            const bool all = nd == "all" || (nd == "toggle" && i >= 8 && i < 16), edge = nd == "edge", nearAll = nd == "near";
            if (all || edge || nearAll) {   // (near: 254 everywhere, as the avatar shader writes where the depth texture is missing)
                Image &im = q.in[e].back();
                const int bx = W * 12 / 100, by = H * 12 / 100;
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x)
                        if (all || nearAll || x < bx || y < by || x >= W - bx || y >= H - by) im.at(x, y)[3] = nearAll ? 254.0f / 255.0f : 1.0f;
            }
        }
    return q;
}

// Per output pixel of frame i, eye e: 0 room, 1 panels, 2 edges, 3 revealed, 4 object; -1 outside the measured
// part. Also each pixel's position in the frame before (output px), for steadiness; and, when asked (seen: the
// oracle), over the whole picture, with whether the pixel's point was seen in that frame.
static void PoseClassify(const PoseSeq &q, int i, int e, float measure, std::vector<int8_t> &cls, std::vector<float> &prevXY,
                         std::vector<uint8_t> *seen = nullptr)
{
    const int ow = q.ow, oh = q.oh;
    const double r = (double)q.w / ow;
    std::vector<int8_t> ids(size_t(ow) * oh);
    std::vector<PHit> hits(size_t(ow) * oh);
    const PoseCam c = PoseCamera(q.f[i], e);
    PoseParallel(oh, [&](int y) {
        for (int x = 0; x < ow; ++x) {
            const PHit h = PoseCast(c.p, RMul(c.r, PoseDirC(c, e, q.w, q.h, (x + 0.5) * r, (y + 0.5) * r)), q.f[i].objX);
            hits[size_t(y) * ow + x] = h;
            ids[size_t(y) * ow + x] = (int8_t)PoseId(h);
        }
    });
    cls.assign(size_t(ow) * oh, -1);
    prevXY.assign(size_t(ow) * oh * 2, -1e9f);
    if (seen) seen->assign(size_t(ow) * oh, 0);
    const int mx0 = std::max(8, (int)lround(ow * 0.5 * (1.0 - measure))), my0 = std::max(8, (int)lround(oh * 0.5 * (1.0 - measure)));
    PoseParallel(oh, [&](int y) {
        const bool rowIn = y >= my0 && y < oh - my0;
        if (!rowIn && !seen) return;
        for (int x = 0; x < ow; ++x) {
            const bool in = rowIn && x >= mx0 && x < ow - mx0;
            if (!in && !seen) continue;
            const size_t at = size_t(y) * ow + x;
            const int id = ids[at];
            bool edge = false;
            for (int k = -2; in && k <= 2 && !edge; ++k)
                edge = ids[at + k] != id || ids[size_t(y + k) * ow + x] != id;
            // back through the last frames: hidden behind something nearer in any of them?
            bool revealed = false;
            PHit h = hits[at];
            for (int k = i; k > 0 && k > i - 4 && !revealed; --k) {
                double px, py, z;
                P3 X = h.x;
                if (h.id == -2) X.x -= q.f[k].objX - q.f[k - 1].objX;
                const PoseCam cp = PoseCamera(q.f[k - 1], e);
                if (!PoseProject(cp, e, q.w, q.h, X, px, py, &z)) { revealed = true; break; }
                if (k == i) {
                    prevXY[at * 2] = (float)(px / r - 0.5);
                    prevXY[at * 2 + 1] = (float)(py / r - 0.5);
                }
                if (px < 0 || py < 0 || px >= q.w || py >= q.h) { revealed = true; break; }
                const PHit hp = PoseCast(cp.p, RMul(cp.r, PoseDirC(cp, e, q.w, q.h, px, py)), q.f[k - 1].objX);
                if (PoseId(hp) != id || fabs(hp.t - z) > 0.01 * z) revealed = true;
                if (k == i && seen && !revealed) (*seen)[at] = 1;
                if (!in) break;   // (outside the measured part only the frame before matters)
                h = hp;
                h.x = X;
            }
            if (in) cls[at] = edge ? 2 : (revealed ? 3 : (id == kPoseObjId ? 4 : (id == 0 ? 0 : 1)));
        }
    });
}

// jit: the run got the cam-jittered frames: between those, a point moves by the true motion and the change of the shift
static void PoseFlow(const PoseSeq &q, int i, float measure, PoseResult &res, bool jit = false)
{
    if (!g_debugFlow || i == 0) return;
    int dims[3] = {};
    const int need = g_debugFlow(0, nullptr, 0, dims);
    if (need <= 0) return;
    std::vector<float> fl(need);
    if (g_debugFlow(0, fl.data(), need, dims) != need) return;
    const int gw = dims[0], gh = dims[1];
    const PoseCam c = PoseCamera(q.f[i], 0);
    const double mx = std::max(12.0, q.w * 0.5 * (1.0 - measure)), my = std::max(12.0, q.h * 0.5 * (1.0 - measure));
    const double djx = jit ? q.f[i].jx - q.f[i - 1].jx : 0.0, djy = jit ? q.f[i].jy - q.f[i - 1].jy : 0.0;
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) {
            const float *v = &fl[((size_t)y * gw + x) * 4];
            const double sx = (x + 0.5) * 4.0, sy = (y + 0.5) * 4.0;
            if (sx < mx || sy < my || sx > q.w - mx || sy > q.h - my) continue;
            auto Cast = [&](double ax, double ay) { return PoseCast(c.p, RMul(c.r, PoseDirC(c, 0, q.w, q.h, ax, ay)), q.f[i].objX); };
            const PHit h = Cast(sx, sy);
            const int id = PoseId(h);
            bool edge = false;
            for (int k = -4; k <= 4 && !edge; k += 2)
                edge = PoseId(Cast(sx + k, sy)) != id || PoseId(Cast(sx, sy + k)) != id;
            if (edge) continue;
            double px, py;
            if (!PosePrev(q.f[i], q.f[i - 1], 0, q.w, q.h, h, px, py)) continue;
            const int k = id == kPoseObjId ? 2 : (id == 0 ? 0 : 1);
            const double err = hypot(v[0] - (px - sx + djx), v[1] - (py - sy + djy));
            res.fErr[k] += err;
            res.fErrMax[k] = std::max(res.fErrMax[k], err);
            res.fConf[k] += v[2];
            res.fGlob[k] += v[3];
            if (v[3] > 0.5) res.fErrG[k] += err;
            res.fN[k]++;
        }
}

// The two eyes (see the top of the file): over room and panel pixels of the left eye whose point the right eye
// sees too, away from edges in both, the left eye's error minus the right eye's error there (bilinear).
static void PoseBinocular(const PoseSeq &q, int i, const std::vector<int8_t> &c0, const std::vector<int8_t> &c1, const Image &o0,
                          const Image &o1, PoseResult &res)
{
    const int ow = q.ow, oh = q.oh;
    const double r = (double)q.w / ow;
    const PoseCam ca = PoseCamera(q.f[i], 0), cb = PoseCamera(q.f[i], 1);
    const Image &g0 = q.gt[0][i], &g1 = q.gt[1][i];
    struct Sum { double se = 0, se0 = 0; size_t n = 0; };
    std::vector<Sum> rows(oh);
    PoseParallel(oh, [&](int y) {
        Sum &s = rows[y];
        if (y < 8 || y >= oh - 8) return;
        for (int x = 8; x < ow - 8; ++x) {
            const int k = c0[size_t(y) * ow + x];
            if (k != 0 && k != 1) continue;
            const PHit h = PoseCast(ca.p, RMul(ca.r, PoseDirC(ca, 0, q.w, q.h, (x + 0.5) * r, (y + 0.5) * r)), q.f[i].objX);
            double px, py, z;
            if (!PoseProject(cb, 1, q.w, q.h, h.x, px, py, &z)) continue;
            const float bx = (float)(px / r - 0.5), by = (float)(py / r - 0.5);
            const int x0 = (int)floorf(bx), y0 = (int)floorf(by);
            if (x0 < 8 || y0 < 8 || x0 >= ow - 9 || y0 >= oh - 9) continue;
            const PHit hb = PoseCast(cb.p, RMul(cb.r, PoseDirC(cb, 1, q.w, q.h, px, py)), q.f[i].objX);
            if (PoseId(hb) != PoseId(h) || fabs(hb.t - z) > 0.01 * z) continue;
            bool plain = true;
            for (int j = 0; j < 4 && plain; ++j) {
                const int kb = c1[size_t(y0 + (j >> 1)) * ow + x0 + (j & 1)];
                plain = kb == 0 || kb == 1;
            }
            if (!plain) continue;
            const float fx = bx - x0, fy = by - y0;
            for (int ch = 0; ch < 3; ++ch) {
                auto E1 = [&](int xx, int yy) { return o1.at(xx, yy)[ch] - g1.at(xx, yy)[ch]; };
                const float e1 = (E1(x0, y0) * (1 - fx) + E1(x0 + 1, y0) * fx) * (1 - fy) +
                                 (E1(x0, y0 + 1) * (1 - fx) + E1(x0 + 1, y0 + 1) * fx) * fy;
                const float e0 = o0.at(x, y)[ch] - g0.at(x, y)[ch];
                s.se += double(e0 - e1) * (e0 - e1);
                s.se0 += double(e0) * e0;
                s.n++;
            }
        }
    });
    for (const Sum &s : rows) { res.binoSe += s.se; res.binoSe0 += s.se0; res.binoN += s.n; }
}

// One frame's output of one eye into the measures (from frame `warm` on)
struct PoseMeasureState { Image prevOut, prevGt; };

static void PoseMeasure(PoseResult &res, const PoseSeq &q, int i, int e, int warm, const Image &out, const std::vector<int8_t> &c,
                        const std::vector<std::vector<float>> &prevXY, PoseMeasureState &st)
{
    if (i < warm) return;
    const Image &gt = q.gt[e][i];
    Acc *acc[5] = { &res.room, &res.panels, &res.edges, &res.revealed, &res.obj };
    for (int y = 8; y < q.oh - 8; ++y)
        for (int x = 8; x < q.ow - 8; ++x) {
            const int k = c[size_t(y) * q.ow + x];
            if (k < 0) continue;
            const float *a = out.at(x, y), *b = gt.at(x, y);
            res.all.Add(a, b);
            acc[k]->Add(a, b);
            res.n[k]++;
        }
    if (e == 0 && i > warm && st.prevOut.w == out.w) {
        const std::vector<float> &pp = prevXY[i];
        for (int y = 8; y < q.oh - 8; ++y)
            for (int x = 8; x < q.ow - 8; ++x) {
                const int k = c[size_t(y) * q.ow + x];
                if (k != 0 && k != 1) continue;
                const float px = pp[(size_t(y) * q.ow + x) * 2], py = pp[(size_t(y) * q.ow + x) * 2 + 1];
                const int x0 = (int)floorf(px), y0 = (int)floorf(py);
                if (x0 < 1 || y0 < 1 || x0 >= q.ow - 2 || y0 >= q.oh - 2) continue;
                const float fx = px - x0, fy = py - y0;
                float e1[3], zero[3] = { 0, 0, 0 };
                for (int ch = 0; ch < 3; ++ch) {
                    auto E = [&](int xx, int yy) { return st.prevOut.at(xx, yy)[ch] - st.prevGt.at(xx, yy)[ch]; };
                    const float pe = (E(x0, y0) * (1 - fx) + E(x0 + 1, y0) * fx) * (1 - fy) +
                                     (E(x0, y0 + 1) * (1 - fx) + E(x0 + 1, y0 + 1) * fx) * fy;
                    e1[ch] = (out.at(x, y)[ch] - gt.at(x, y)[ch]) - pe;
                }
                res.flicker.Add(e1, zero);
            }
    }
    if (e == 0) { st.prevOut = out; st.prevGt = gt; }
    if (i == q.frames - 1 && e == 0) { res.lastOut = out; res.lastGt = gt; }
}

// The reference (VRUPSCALE_TEST_IDEAL=N:sigma[:flags][,...]): what the last N frames hold about each output pixel, put
// together without a history that is resampled frame after frame. For each output pixel: its point's place in each
// of those frames (where the point was seen there), and that frame's 3x3 input pixels round the place, each weighted
// by its centre's distance from the place (a Gaussian, sigma in output px). No estimated motion, no clipping: a
// reconstruction of this kind (many frames' samples at their places) can't do much better than this with these
// frames, so it says how much the frames hold. Sharpened like the runs' output. Flags:
//   (none)  the scene's true geometry: where each point really was, and whether it was seen
//   d       as an upscaler with depth could know it: the pixel's distance from the frame's own 8-bit inverse depth
//           (alpha, the nearest input pixel's), the cameras from the poses; a frame's sample counts if that frame's
//           depth there agrees. Things moving on their own (the object) take only frames of the same moment.
//   x       the other eye's frames too (as many, the same moments)
//   s       the other eye's frame of the same moment only
struct PoseIdealOpt { int N = 8; double sigma = 0.3; bool depth8 = false, cross = false, crossNow = false; };

static Image PoseIdeal(const PoseSeq &q, int i, int e, const PoseIdealOpt &o, bool jitFrames)
{
    const int ow = q.ow, oh = q.oh, W = q.w, H = q.h;
    const double r = (double)W / ow, inv2s2 = 1.0 / (2.0 * o.sigma * o.sigma);
    Image im;
    im.w = ow; im.h = oh;
    im.px.assign(size_t(ow) * oh * 4, 1.0f);
    const PoseCam c = PoseCamera(q.f[i], e), cg = PoseCamera(q.f[i], e, jitFrames);
    struct Src { PoseCam cam; int eye, j; const Image *img; };
    std::vector<Src> srcs;
    for (int k = 0; k < o.N && i - k >= 0; ++k) {
        srcs.push_back({ PoseCamera(q.f[i - k], e, jitFrames), e, i - k, &(jitFrames ? q.inJ[e] : q.in[e])[i - k] });
        if (o.cross || (o.crossNow && k == 0))
            srcs.push_back({ PoseCamera(q.f[i - k], 1 - e, jitFrames), 1 - e, i - k, &(jitFrames ? q.inJ[1 - e] : q.in[1 - e])[i - k] });
    }
    const Image &cur = (jitFrames ? q.inJ[e] : q.in[e])[i];
    PoseParallel(oh, [&](int y) {
        for (int x = 0; x < ow; ++x) {
            const double ux = (x + 0.5) * r, uy = (y + 0.5) * r;
            const PHit h = PoseCast(c.p, RMul(c.r, PoseDirC(c, e, W, H, ux, uy)), q.f[i].objX);
            const int id = PoseId(h);
            P3 X0 = h.x;
            if (o.depth8) {   // the point from this frame's own depth: the nearest pixel of the game's frame, along this pixel's ray
                const int nx = std::min(W - 1, std::max(0, (int)floor(ux - cg.jx))), ny = std::min(H - 1, std::max(0, (int)floor(uy - cg.jy)));
                const double a = cur.at(nx, ny)[3];
                const double d = kPoseDepthC / std::max(a, 0.5 / 255.0);
                X0 = P3Add(c.p, RMul(c.r, P3Mul(PoseDir(e, W, H, ux + c.jx, uy + c.jy), d)));
            }
            double acc[3] = { 0, 0, 0 }, ws = 0;
            for (const Src &sc : srcs) {
                const int j = sc.j;
                P3 X = X0;
                if (h.id == -2) {   // the object moves on its own
                    if (o.depth8) { if (j != i) continue; }
                    else X.x -= q.f[i].objX - q.f[j].objX;
                }
                double u, v, z;
                if (!PoseProject(sc.cam, sc.eye, W, H, X, u, v, &z)) continue;
                if (u < 0 || v < 0 || u >= W || v >= H) continue;
                const int ix = (int)floor(u), iy = (int)floor(v);
                if (o.depth8) {   // seen there: that frame's depth at the place agrees (1.5 steps of the 8 bits, and 2%)
                    const double as = sc.img->at(ix, iy)[3], want = kPoseDepthC / z;
                    if (fabs(as - want) > 1.5 / 255.0 + 0.02 * want) continue;
                } else {
                    const PHit hp = PoseCast(sc.cam.p, RMul(sc.cam.r, PoseDirC(sc.cam, sc.eye, W, H, u, v)), q.f[j].objX);
                    if (PoseId(hp) != id || fabs(hp.t - z) > 0.01 * z) continue;   // (hidden there)
                }
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int sx = ix + dx, sy = iy + dy;
                        if (sx < 0 || sy < 0 || sx >= W || sy >= H) continue;
                        const double ddx = (sx + 0.5 - u) / r, ddy = (sy + 0.5 - v) / r;
                        const double w = exp(-(ddx * ddx + ddy * ddy) * inv2s2);
                        const float *p = sc.img->at(sx, sy);
                        acc[0] += w * p[0]; acc[1] += w * p[1]; acc[2] += w * p[2];
                        ws += w;
                    }
            }
            float *op = im.at(x, y);
            if (ws > 1e-9) { op[0] = (float)(acc[0] / ws); op[1] = (float)(acc[1] / ws); op[2] = (float)(acc[2] / ws); }
            else {   // (no sample near: the nearest input pixel of this frame)
                const float *p = q.in[e][i].at(std::min(W - 1, (int)ux), std::min(H - 1, (int)uy));
                op[0] = p[0]; op[1] = p[1]; op[2] = p[2];
            }
        }
    });
    return im;
}

static PoseResult RunPoseIdeal(const PoseSeq &q, int warm, const PoseIdealOpt &o, float sharp, bool jitFrames,
                               const std::vector<std::vector<int8_t>> cls[2], const std::vector<std::vector<float>> &prevXY)
{
    PoseResult res;
    PoseMeasureState st;
    for (int i = warm; i < q.frames; ++i) {
        Image outs[2];
        for (int e = 0; e < 2; ++e) {
            Image im = PoseIdeal(q, i, e, o, jitFrames);
            if (sharp > 0.0f) {
                Image s = im;
                PoseParallel(im.h, [&](int y) { for (int x = 0; x < im.w; ++x) RcasCpu(im, x, y, sharp, s.at(x, y)); });
                im = std::move(s);
            }
            im = Quantize8(im);
            PoseMeasure(res, q, i, e, warm, im, cls[e][i], prevXY, st);
            outs[e] = std::move(im);
        }
        PoseBinocular(q, i, cls[0][i], cls[1][i], outs[0], outs[1], res);
    }
    return res;
}

// The head poses, as the app sends them (control_shared.h): the mapping beside this process's test channel
// VRUPSCALE_TEST_GAZE=1 (the pose and warp scenes): the temporal area follows a gaze that wanders over the picture, so
// that the region and the work area move from frame to frame ([eyes] followGaze=1, with gazeArea's default). Bigscreen's
// shared gaze data's stand-in under this process's own name (GazeMapName), written before every frame; the DLL looks for
// it once a second, so it is there 1.3 s before the first run. A path of its own per frame number: two runs of one scene
// see the same gaze.
static bool g_poseGaze = false;
static HANDLE g_poseGazeMap = nullptr;

static const char *PoseGazeIni() { return g_poseGaze ? "followGaze=1\n" : ""; }

static void PoseGazeStart(Gfx &g)
{
    g_poseGaze = EnvStr("VRUPSCALE_TEST_GAZE")[0] == '1';
    if (!g_poseGaze || g_fakeGaze) return;
    const std::wstring name = GazeMapName();
    g_poseGazeMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FakeGaze), name.c_str());
    const bool taken = g_poseGazeMap && GetLastError() == ERROR_ALREADY_EXISTS;
    g_fakeGaze = g_poseGazeMap && !taken ? (volatile FakeGaze *)MapViewOfFile(g_poseGazeMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FakeGaze)) : nullptr;
    CHECK(g_fakeGaze != nullptr, "the gaze stand-in made (the temporal area follows a wandering gaze)");
    if (!g_fakeGaze) { g_poseGaze = false; return; }
    for (int t = 0; t < 1300; t += 50) { WriteGaze(0, 0); Pump(g); Sleep(50); }
    printf("         the temporal area follows a gaze that wanders over the picture (followGaze=1)\n");
}

// the gaze at frame (or refresh) i: tangents on a slow figure over the middle of the picture
static void PoseGazeAt(int i)
{
    if (g_poseGaze) WriteGaze(0.35f * sinf(0.23f * (float)i), 0.25f * sinf(0.17f * (float)i + 1.0f));
}

static VuPoseShare *PoseOpenShare(HANDLE *map)
{
    wchar_t name[160];
    DWORD en = GetEnvironmentVariableW(L"VRUPSCALE_CONTROL", name, 128);
    if (!(en > 0 && en < 128)) swprintf(name, 128, L"%ls.test.%lu", VU_CONTROL_NAME, GetCurrentProcessId());
    wcscat(name, VU_POSES_SUFFIX);
    *map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    return *map ? (VuPoseShare *)MapViewOfFile(*map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VuPoseShare)) : nullptr;
}

// Frame f's head pose as SteamVR has it: the head's turn and position in the standing space, without the
// stick's turning (which moves the playspace, not the head)
static void PoseSend(VuPoseShare *ps, const PoseFrame &f, uint32_t frame)
{
    if (!ps) return;
    const R3 h = HeadRot(f);
    VuPose v = {};
    v.frame = frame;
    LARGE_INTEGER qc;
    QueryPerformanceCounter(&qc);
    v.qpc = qc.QuadPart;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) v.head[i * 4 + j] = (float)h.m[i * 3 + j];
    v.head[3] = (float)f.head.x; v.head[7] = (float)f.head.y; v.head[11] = (float)f.head.z;
    InterlockedIncrement((volatile LONG *)&ps->seq);
    MemoryBarrier();
    for (int e = 0; e < 2; ++e) {
        float *m = ps->eyeToHead[e];
        memset(m, 0, 12 * sizeof(float));
        m[0] = m[5] = m[10] = 1.0f;
        m[3] = (float)(e ? 0.5 * g_poseIpd : -0.5 * g_poseIpd);
    }
    ps->ring[ps->count % kVuPoseRing] = v;
    ps->count = ps->count + 1;
    MemoryBarrier();
    InterlockedIncrement((volatile LONG *)&ps->seq);
}

// What a run of the sequence is given besides the frames
struct PoseRun {
    char tag = 'a';                   // 'f' FSR 1, 'a', 'b': in the dumps' names
    VuPoseShare *ps = nullptr;        // the head poses go to the DLL
    int lag = 0;
    float race = 0.0f;                // each frame's pose goes a frame late with this probability (VRUPSCALE_TEST_POSE_RACE)
    int window = 0;                   // SteamVR's VR View first: both eyes over a window before the eye draws (_POSE_WINDOW;
                                      // 2: in the first eye draw's command list)
    bool jitFrames = false;           // cam jitter: the game's shifted frames, and the DLL is told each frame's shift
    ID3D11Texture2D *oracle = nullptr;   // the truth per output pixel goes into this texture before each frame
    const std::vector<std::vector<float>> *prevAll = nullptr;   // [eye][frame]: every pixel's place in the frame before
    const std::vector<std::vector<uint8_t>> *seen = nullptr;    // [eye][frame]: was its point seen there
    int dump = 0;                     // the last frames' outputs to files
    const char *outDir = "";
    // VRUPSCALE_TEST_BACKDROP=1: a texture of SteamVR's own (its backdrop's faces, 1024 x 1024 into a 4552 x 4552 target in
    // the headset log) drawn over a whole target before each frame's eye draws: a stream that isn't an eye's
    ID3D11ShaderResourceView *backdrop = nullptr;
    mutable ViewWindow backdropWin;
    // VRUPSCALE_TEST_POSE_PAUSE=1: the head poses are sent as an app since 2026-12-03 does, none while the DLL says the
    // compositor's own serve (VuPoseShare::paused); VRUPSCALE_TEST_CB_BREAK=n: from B's frame n on the compositor's poses
    // are refused (its matrices written transposed), so the DLL must ask for the app's again
    bool pauseAware = false;
    int breakAt = -1;
};

static PoseResult RunPoseSequence(Gfx &g, EyeTarget &tgt, const PoseSeq &q, ID3D11Texture2D *app, ID3D11ShaderResourceView *views[2],
                                  int warm, float measure, const std::vector<std::vector<int8_t>> cls[2],
                                  const std::vector<std::vector<float>> &prevXY, const PoseRun &run)
{
    PoseResult res;
    PoseMeasureState st;
    static uint32_t frameNo = 0, compFrame = 0;
    std::vector<float> orc;
    Rng raceRng(777);   // (the same race in every run)
    // (VRUPSCALE_TEST_POSE_PAUSE: the frames at which the DLL said the app's poses weren't needed, and when it asked again)
    int pausedFrames = 0, firstPaused = -1, resumedAt = -1;
    bool pausedAtBreak = false;
    LARGE_INTEGER brokeQpc = {}, resumedQpc = {};
    const bool breaks = run.tag == 'b' && run.breakAt >= 0;
    for (int i = 0; i < q.frames; ++i) {
        if (breaks && i == run.breakAt) {   // (the compositor's poses refused from now on)
            g_compTranspose = true;
            QueryPerformanceCounter(&brokeQpc);
            pausedAtBreak = run.pauseAware && run.ps && run.ps->paused != 0;
        }
        const bool paused = run.pauseAware && run.ps && run.ps->paused != 0;
        if (paused) {
            ++pausedFrames;
            if (firstPaused < 0) firstPaused = i;
        } else if (breaks && i >= run.breakAt && resumedAt < 0 && firstPaused >= 0) {
            resumedAt = i;
            QueryPerformanceCounter(&resumedQpc);
        }
        // the app's poses: before the compositor draws the frame (on time), after it (a frame late: POSE_LAG=1), or one or the
        // other at random per frame (VRUPSCALE_TEST_POSE_RACE); none while the DLL doesn't need them (POSE_PAUSE)
        const bool late = run.lag != 0 || (run.race > 0.0f && raceRng.U() < run.race);
        if (!late && !paused) PoseSend(run.ps, q.f[i], ++frameNo);   // (the app saw the frame's pose before the compositor draws it)
        PoseGazeAt(i);   // (VRUPSCALE_TEST_GAZE)
        if (g_compMode) {   // [temporal] poseSource: SteamVR's own record of the frame, as its distortion shader reads it
            ++compFrame;
            g_compVsync += 2;
            const R3 hr = HeadRot(q.f[i]);
            for (int e = 0; e < 2; ++e) {
                CompEye &ce = g_compEye[e];
                const P3 p = P3Add(q.f[i].head, RMul(hr, { e ? 0.5 * g_poseIpd : -0.5 * g_poseIpd, 0.0, 0.0 }));   // (no stick)
                ce.valid = true;
                ce.frameId = compFrame;
                memcpy(ce.R, hr.m, sizeof(ce.R));
                memcpy(ce.Rc, hr.m, sizeof(ce.Rc));
                ce.p[0] = ce.pc[0] = p.x; ce.p[1] = ce.pc[1] = p.y; ce.p[2] = ce.pc[2] = p.z;
                for (int k = 0; k < 4; ++k) ce.proj[k] = kPoseProj[e][k];
            }
        }
        if (run.oracle) {   // where each output pixel's point was in the frame before (minus where it is), and whether it was seen
            orc.resize(size_t(q.ow) * q.oh * 4);
            for (int e = 0; e < 2; ++e) {
                const std::vector<float> &pp = run.prevAll[e][i];
                const std::vector<uint8_t> &sn = run.seen[e][i];
                for (size_t k = 0; k < size_t(q.ow) * q.oh; ++k) {
                    const bool ok = pp[k * 2] > -1e8f;
                    orc[k * 4] = ok ? pp[k * 2] - (float)(k % q.ow) : 0.0f;
                    orc[k * 4 + 1] = ok ? pp[k * 2 + 1] - (float)(k / q.ow) : 0.0f;
                    orc[k * 4 + 2] = sn[k] ? 1.0f : 0.0f;
                    orc[k * 4 + 3] = 0.0f;
                }
                g.ctx->UpdateSubresource(run.oracle, D3D11CalcSubresource(0, e, 1), nullptr, orc.data(), q.ow * 16, 0);
            }
        }
        if (g_forceFlow) g_forceFlow(run.jitFrames ? (float)q.f[i].jx : 0.0f, run.jitFrames ? (float)q.f[i].jy : 0.0f, 0);
        const std::vector<Image> *in = run.jitFrames ? q.inJ : q.in;
        UploadSlices(g, app, in[0][i], in[1][i]);
        if (run.window) {   // (a draw that doesn't tell the eye: its run waits for the eye's own draw where poses are read)
            static ViewWindow win;
            for (int e = 0; e < 2; ++e) DrawWindow(g, win, views[e], 640, 360, run.window != 2);
        }
        if (run.backdrop) DrawWindow(g, run.backdropWin, run.backdrop, 1024, 1024);   // (VRUPSCALE_TEST_BACKDROP)
        Image outs[2];
        for (int e = 0; e < 2; ++e) {
            Image out = DrawEye(g, tgt, views[e], e);
            {
                const uint8_t *hb = (const uint8_t *)out.px.data();
                for (size_t hi = 0, hn = out.px.size() * sizeof(out.px[0]); hi < hn; ++hi) res.hash = (res.hash ^ hb[hi]) * 16777619u;
            }
            if (run.dump > 0 && i >= q.frames - run.dump) {
                char path[MAX_PATH];
                snprintf(path, sizeof(path), "%s\\pose_%c_e%d_%03d.raw", run.outDir, run.tag, e, i);
                WriteRaw(out, path);
            }
            PoseMeasure(res, q, i, e, warm, out, cls[e][i], prevXY, st);
            if (i < warm) continue;
            outs[e] = std::move(out);
        }
        if (i >= warm) PoseBinocular(q, i, cls[0][i], cls[1][i], outs[0], outs[1], res);
        if (late && !paused) PoseSend(run.ps, q.f[i], ++frameNo);   // (only after: the compositor drew it with the frame before's)
        if (i >= warm) PoseFlow(q, i, measure, res, run.jitFrames);
        Sleep(4);   // > dedupeMs: the next draw of a texture is a new compositor frame
    }
    if (g_forceFlow) g_forceFlow(0.0f, 0.0f, 0);
    if (breaks) g_compTranspose = false;
    if (run.pauseAware) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double ms = resumedAt >= 0 ? (double)(resumedQpc.QuadPart - brokeQpc.QuadPart) * 1000.0 / (double)f.QuadPart : -1.0;
        printf("         %c: the app's poses not needed (VuPoseShare::paused) at %d of %d frames, from frame %d%s", run.tag - 32,
               pausedFrames, q.frames, firstPaused, breaks ? "" : "\n");
        if (breaks)
            printf("; the compositor's refused from frame %d (%s then), asked for again at frame %d (%.0f ms later)\n", run.breakAt,
                   pausedAtBreak ? "not needed" : "needed already", resumedAt, ms);
        res.pausedFrames = pausedFrames;
        res.resumeMs = pausedAtBreak ? ms : -2.0;
    }
    // [temporal] frames: what the DLL counted for each eye's stream (RingAdvance in temporal.hlsl)
    typedef int (*PFN_DebugFrames)(int, uint32_t *);
    static PFN_DebugFrames debugFrames = (PFN_DebugFrames)GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "VrUpscaleDebugFrames");
    for (int si = 0; debugFrames && si < 8; ++si) {
        uint32_t c[16] = {};
        const int rc = debugFrames(si, c);
        if (rc == 0) break;
        if (rc < 0 || c[0] == 0) continue;
        const double t = c[12] ? 1.0 / (256.0 * c[12]) : 0.0;
        printf("  frames (%c): %.1f kept beside each of %u; dropped %u times (the fit %u, a slide %u), %u without poses; poses "
               "against the picture's motion, px a frame (moving %.2f): as they come %.3f, a frame late %.3f, a frame early %.3f\n",
               run.tag, (double)c[1] / c[0], c[0], c[2] + c[3], c[2], c[3], c[4], c[13] * t, c[5] * t, c[6] * t, c[7] * t);
    }
    return res;
}

// Variants of the DLL's shaders (tools/ab/variant.sh): every <NAME>.cso in dir goes to the DLL in place of its
// shader NAME (on), or the DLL's own goes back (!on). Returns how many, and their names.
typedef int (*PFN_DebugShader)(int, const void *, unsigned);
typedef void (*PFN_DebugExtra)(ID3D11ShaderResourceView *);

static int PoseOverrides(PFN_DebugShader fn, const std::string &dir, bool on, std::string *names = nullptr)
{
    static const char *const kNames[] = {
#define VU_POSE_NAME(name, file, defs) #name,
        VU_SHADER_LIST(VU_POSE_NAME)
#undef VU_POSE_NAME
    };
    int n = 0;
    if (!fn || dir.empty()) return 0;
    for (int id = 0; id < (int)(sizeof(kNames) / sizeof(kNames[0])); ++id) {
        const std::string path = dir + "\\" + kNames[id] + ".cso";
        FILE *f = fopen(path.c_str(), "rb");
        if (!f) continue;
        std::vector<unsigned char> code;
        unsigned char buf[4096];
        for (size_t got; (got = fread(buf, 1, sizeof(buf), f)) > 0;) code.insert(code.end(), buf, buf + got);
        fclose(f);
        if (fn(id, on ? code.data() : nullptr, on ? (unsigned)code.size() : 0u)) {
            ++n;
            if (names) *names += std::string(names->empty() ? "" : ", ") + kNames[id];
        } else {
            printf("         !! the DLL did not take %s\n", path.c_str());
        }
    }
    return n;
}

static bool PoseWriteFile(const char *path, const void *data, size_t bytes)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    const bool ok = fwrite(data, 1, bytes, f) == bytes;
    fclose(f);
    return ok;
}

// What a game would hand an upscaler (VRUPSCALE_TEST_EXPORT; see the top of the file)
static void PoseExport(const PoseSeq &q, const char *dir)
{
    char path[MAX_PATH];
    const int W = q.w, H = q.h;
    snprintf(path, sizeof(path), "%s\\meta.txt", dir);
    FILE *m = fopen(path, "wb");
    if (!m) { printf("         !! cannot write to %s\n", dir); return; }
    fprintf(m, "%d %d %d %d %d\n", W, H, q.ow, q.oh, q.frames);
    for (int i = 0; i < q.frames; ++i)
        fprintf(m, "%.6f %.6f\n", g_poseJit == kJitCam ? q.f[i].jx : 0.0, g_poseJit == kJitCam ? q.f[i].jy : 0.0);
    fclose(m);
    std::vector<float> z(size_t(W) * H), mv(size_t(W) * H * 2);
    for (int i = 0; i < q.frames; ++i)
        for (int e = 0; e < 2; ++e) {
            const Image &c = g_poseJit == kJitCam ? q.inJ[e][i] : q.in[e][i];
            snprintf(path, sizeof(path), "%s\\c_e%d_%03d.raw", dir, e, i);
            WriteRaw(c, path);
            const PoseCam game = PoseCamera(q.f[i], e, true), cur = PoseCamera(q.f[i], e);
            PoseParallel(H, [&](int y) {
                for (int x = 0; x < W; ++x) {
                    const PHit h = PoseCast(game.p, RMul(game.r, PoseDirC(game, e, W, H, x + 0.5, y + 0.5)), q.f[i].objX);
                    z[size_t(y) * W + x] = (float)h.t;
                    float dx = 0, dy = 0;
                    double cx, cy, px, py;
                    // where the point is and was, as the cameras without the game's jitter see it
                    if (i > 0 && PoseProject(cur, e, W, H, h.x, cx, cy) && PosePrev(q.f[i], q.f[i - 1], e, W, H, h, px, py)) {
                        dx = (float)(px - cx);
                        dy = (float)(py - cy);
                    }
                    mv[(size_t(y) * W + x) * 2] = dx;
                    mv[(size_t(y) * W + x) * 2 + 1] = dy;
                }
            });
            snprintf(path, sizeof(path), "%s\\z_e%d_%03d.f32", dir, e, i);
            PoseWriteFile(path, z.data(), z.size() * sizeof(float));
            snprintf(path, sizeof(path), "%s\\m_e%d_%03d.f32", dir, e, i);
            PoseWriteFile(path, mv.data(), mv.size() * sizeof(float));
        }
    printf("         exported %d frames to %s\n", q.frames, dir);
}

// Outputs another upscaler made from the exported frames (VRUPSCALE_TEST_EVAL), measured like the runs' own
static bool PoseEvalDir(const PoseSeq &q, int warm, const char *dir, const std::vector<std::vector<int8_t>> cls[2],
                        const std::vector<std::vector<float>> &prevXY, PoseResult &res)
{
    PoseMeasureState st;
    std::vector<uint8_t> raw(size_t(q.ow) * q.oh * 4);
    for (int i = warm; i < q.frames; ++i) {
        Image outs[2];
        for (int e = 0; e < 2; ++e) {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%s\\o_e%d_%03d.raw", dir, e, i);
            FILE *f = fopen(path, "rb");
            if (!f) return false;
            const bool ok = fread(raw.data(), 1, raw.size(), f) == raw.size();
            fclose(f);
            if (!ok) return false;
            Image im;
            im.w = q.ow; im.h = q.oh;
            im.px.resize(raw.size());
            for (size_t k = 0; k < raw.size(); ++k) im.px[k] = raw[k] / 255.0f;
            PoseMeasure(res, q, i, e, warm, im, cls[e][i], prevXY, st);
            outs[e] = std::move(im);
        }
        PoseBinocular(q, i, cls[0][i], cls[1][i], outs[0], outs[1], res);
    }
    return true;
}

static void RunPoseTest(Gfx &g, const World &world, const char *iniBase, const char *reqShared, int W, int H, float F, UINT misc,
                        const char *extra, const char *outDir)
{
    const int OW = (int)lroundf(W * F), OH = (int)lroundf(H * F);
    const int frames = EnvStr("VRUPSCALE_TEST_FRAMES")[0] ? std::max(12, atoi(EnvStr("VRUPSCALE_TEST_FRAMES"))) : 24;
    const float measure = std::min(1.0f, std::max(0.1f, PoseEnvF("VRUPSCALE_TEST_MEASURE", 1.0f)));
    const std::string extra2 = EnvStr("VRUPSCALE_TEST_EXTRA2")[0] ? EnvStr("VRUPSCALE_TEST_EXTRA2") : "depth=alpha";
    const uint32_t seed = EnvStr("VRUPSCALE_TEST_SEED")[0] ? (uint32_t)strtoul(EnvStr("VRUPSCALE_TEST_SEED"), nullptr, 10) : 4242u;
    const float sharp = PoseEnvF("VRUPSCALE_TEST_SHARPNESS", 0.5f);
    const int dump = std::min(frames, std::max(0, (int)PoseEnvF("VRUPSCALE_TEST_DUMP", 0.0f)));
    const std::string ovA = EnvStr("VRUPSCALE_TEST_OVERRIDES_A"), ovB = EnvStr("VRUPSCALE_TEST_OVERRIDES");
    const bool wantOracle = EnvStr("VRUPSCALE_TEST_ORACLE")[0] == '1';
    const std::string jm = EnvStr("VRUPSCALE_TEST_JITTER_MODE");
    g_poseIpd = PoseEnvF("VRUPSCALE_TEST_IPD", 0.064f);
    g_poseJit = PoseEnvF("VRUPSCALE_TEST_JITTER", 0.0f) > 0.0f ? (jm == "proj" ? kJitProj : (jm == "cam" ? kJitCam : kJitRot)) : kJitNone;
    HMODULE dxgi = GetModuleHandleA("dxgi.dll");
    PFN_DebugShader debugShader = (PFN_DebugShader)GetProcAddress(dxgi, "VrUpscaleDebugShader");
    PFN_DebugExtra debugExtra = (PFN_DebugExtra)GetProcAddress(dxgi, "VrUpscaleDebugExtra");
    const DWORD t0 = GetTickCount();
    PoseSeq q = MakePoseSequence(world, W, H, OW, OH, frames, seed);
    printf("[pose: %dx%d -> %dx%d, %d frames, 2 eyes; turn %.2f deg/frame, sideways %.2f cm/frame, stick %.2f deg/frame; measured: %.0f%%]\n",
           W, H, OW, OH, frames, PoseEnvF("VRUPSCALE_TEST_TURN", 0.5f), PoseEnvF("VRUPSCALE_TEST_PARALLAX", 0.3f),
           PoseEnvF("VRUPSCALE_TEST_STICK", 0.0f), measure * 100.0f);
    if (seed != 4242u || PoseEnvF("VRUPSCALE_TEST_TREMOR", 1.0f) != 1.0f || sharp != 0.5f)
        printf("         seed %u, tremor x%.2f, sharpness %.2f\n", seed, PoseEnvF("VRUPSCALE_TEST_TREMOR", 1.0f), sharp);
    if (g_poseIpd != (double)0.064f) printf("         eyes %.3f m apart\n", g_poseIpd);
    if (g_poseJit != kJitNone)
        printf("         jitter: %.2f px over %d phases, %s\n", PoseEnvF("VRUPSCALE_TEST_JITTER", 0.0f),
               std::max(1, (int)PoseEnvF("VRUPSCALE_TEST_JITTER_N", 8.0f)),
               g_poseJit == kJitRot ? "by turning the head's pose" : (g_poseJit == kJitProj ? "by shifting the projection"
                                                                      : "of the game's camera, told to B only"));
    std::vector<std::vector<int8_t>> cls[2];
    std::vector<std::vector<float>> prevAll[2];
    std::vector<std::vector<uint8_t>> seen[2];
    for (int e = 0; e < 2; ++e) {
        cls[e].resize(frames);
        prevAll[e].resize(frames);
        seen[e].resize(frames);
        for (int i = 0; i < frames; ++i) {
            std::vector<float> pxy;
            PoseClassify(q, i, e, measure, cls[e][i], pxy, wantOracle ? &seen[e][i] : nullptr);
            if (e == 0 || wantOracle) prevAll[e][i] = std::move(pxy);
        }
    }
    const std::vector<std::vector<float>> &prevXY = prevAll[0];
    printf("         (scene rendered in %.1f s)\n", (GetTickCount() - t0) / 1000.0);
    std::vector<Image> blank = { q.in[0][0], q.in[1][0] };
    ID3D11Texture2D *app = MakeTexture(g, DXGI_FORMAT_R8G8B8A8_TYPELESS, blank, misc);
    ID3D11ShaderResourceView *views[2] = { MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0),
                                           MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1) };
    EyeTarget tgt;
    EnsureEyeTarget(g, tgt, OW, OH);
    // the truth for the DLL's oracle variants: a float texture of the output's size, a slice per eye
    ID3D11Texture2D *oracle = nullptr;
    ID3D11ShaderResourceView *oracleView = nullptr;
    if (wantOracle) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = OW; td.Height = OH; td.MipLevels = 1; td.ArraySize = 2; td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(g.dev->CreateTexture2D(&td, nullptr, &oracle))) g.dev->CreateShaderResourceView(oracle, nullptr, &oracleView);
        CHECK(oracleView != nullptr && debugExtra != nullptr, "pose scene: the truth can go to the DLL (VrUpscaleDebugExtra)");
        if (!oracleView || !debugExtra) { SafeRelease(oracleView); SafeRelease(oracle); }
    }
    // the head poses (VRUPSCALE_TEST_POSES=1), as the app sends them; the DLL needs the projection too
    HANDLE psMap = nullptr;
    VuPoseShare *ps = EnvStr("VRUPSCALE_TEST_POSES")[0] == '1' ? PoseOpenShare(&psMap) : nullptr;
    const int lag = EnvStr("VRUPSCALE_TEST_POSE_LAG")[0] == '1' ? 1 : 0;
    const float race = std::min(1.0f, std::max(0.0f, PoseEnvF("VRUPSCALE_TEST_POSE_RACE", 0.0f)));
    if (EnvStr("VRUPSCALE_TEST_POSES")[0] == '1') {
        CHECK(ps != nullptr && ps->magic == kVuPosesMagic, "pose scene: the DLL made the mapping for the head poses");
        if (race > 0.0f && !lag)
            printf("         head poses to the DLL, each frame's a frame late with a chance of %.2f\n", race);
        else
            printf("         head poses to the DLL%s\n", lag ? ", one frame late" : "");
    }
    {   // [temporal] poseSource: SteamVR's distortion shader's constant buffers at the eye draws (VRUPSCALE_TEST_CB)
        const std::string cbm = EnvStr("VRUPSCALE_TEST_CB");
        const int mode = cbm == "map" ? 1 : (cbm == "update" ? 2 : (cbm == "offset" ? 3 : (cbm == "copy" ? 4 : (cbm == "ring" ? 5 : (cbm == "hidden" ? 6 : 0)))));
        g_compFallback = EnvStr("VRUPSCALE_TEST_CB_FALLBACK")[0] == '1';
        g_compTranspose = EnvStr("VRUPSCALE_TEST_CB_TRANSPOSE")[0] == '1';
        if (mode) {
            const bool ok = CompInit(g, mode);
            CHECK(ok, "pose scene: the compositor's constant buffers (%s) made", cbm.c_str());
            printf("         the compositor's constant buffers at the eye draws: %s%s%s\n",
                   mode == 1 ? "Map(WRITE_DISCARD) on the recording context"
                   : mode == 2 ? "UpdateSubresource"
                   : mode == 3 ? "one buffer, windows by VSSetConstantBuffers1"
                   : mode == 4 ? "GPU copies (CopyResource) from upload buffers written by Map(WRITE_DISCARD)"
                   : mode == 5 ? "GPU copies (CopySubresourceRegion) from one upload buffer, at a place that moves on with every draw"
                               : "GPU copies (CopyResource) from upload buffers, cb2's written where the DLL doesn't see it, "
                                 "between command lists (the table of frames read on the GPU)",
                   g_compFallback ? ", the index stale and the fallback right" : "",
                   g_compTranspose ? ", every matrix transposed (the reader must refuse them)" : "");
        }
    }
    PoseGazeStart(g);   // (VRUPSCALE_TEST_GAZE)
    char eyes[256];
    snprintf(eyes, sizeof(eyes), "[eyes]\nprojection=%.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f\n%s", kPoseProj[0][0], kPoseProj[0][1],
             kPoseProj[0][2], kPoseProj[0][3], kPoseProj[1][0], kPoseProj[1][1], kPoseProj[1][2], kPoseProj[1][3], PoseGazeIni());
    char ini[4096];
    const int warm = 8;
    const bool noRun = EnvStr("VRUPSCALE_TEST_NORUN")[0] == '1';
    if (EnvStr("VRUPSCALE_TEST_EXPORT")[0]) PoseExport(q, EnvStr("VRUPSCALE_TEST_EXPORT"));
    PoseRun run;
    run.ps = ps; run.lag = lag; run.race = race; run.dump = dump; run.outDir = outDir;
    run.window = atoi(EnvStr("VRUPSCALE_TEST_POSE_WINDOW"));
    if (run.window) printf("         SteamVR's VR View first: both eyes over a window before each frame's eye draws%s\n",
                           run.window == 2 ? ", in the first eye draw's command list" : "");
    run.pauseAware = EnvStr("VRUPSCALE_TEST_POSE_PAUSE")[0] == '1' && ps != nullptr;
    run.breakAt = EnvStr("VRUPSCALE_TEST_CB_BREAK")[0] ? atoi(EnvStr("VRUPSCALE_TEST_CB_BREAK")) : -1;
    if (run.pauseAware)
        printf("         head poses sent as the app does since 2026-12-03: none while the DLL says the compositor's serve%s\n",
               run.breakAt >= 0 ? "; the compositor's refused in B from a frame on" : "");
    ID3D11Texture2D *backdropTex = nullptr;
    if (EnvStr("VRUPSCALE_TEST_BACKDROP")[0] == '1') {   // (the left eye's first frame, depth and all, in a texture of its own)
        std::vector<Image> one = { q.in[0][0] };
        backdropTex = MakeTexture(g, DXGI_FORMAT_R8G8B8A8_TYPELESS, one, misc);
        run.backdrop = MakeView(g, backdropTex, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0);
        printf("         and a texture of SteamVR's own (its backdrop) over a whole 1024 x 1024 target before each frame\n");
    }
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\nmode=fsr\nupscaleFactor=%.2f\nsharpness=%.2f\n[temporal]\ntemporalArea=1\n",
             iniBase, reqShared, eyes, F, sharp);
    WriteIni(ini);
    Pump(g);
    run.tag = 'f';
    PoseResult rf = noRun ? PoseResult() : RunPoseSequence(g, tgt, q, app, views, warm, measure, cls, prevXY, run);
    // (the extras before the defaults: Windows' ini reading takes a key's first line, so B's own come first)
    // VRUPSCALE_TEST_UPSCALE: [upscale] lines for A and B (fxaa=after, sharpness=1 ...), VRUPSCALE_TEST_UPSCALE2: more for B
    const std::string upA = EnvStr("VRUPSCALE_TEST_UPSCALE"), upB = std::string(EnvStr("VRUPSCALE_TEST_UPSCALE2")) + "\n" + upA;
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\n%s\nmode=temporal\nupscaleFactor=%.2f\nsharpness=%.2f\n[temporal]\n%s\ntemporalArea=1\n",
             iniBase, reqShared, eyes, upA.c_str(), F, sharp, extra);
    WriteIni(ini);
    Pump(g);
    // A and B: each with its variants of the DLL's shaders, if any, and then with the truth to read
    auto Variant = [&](char tag, const std::string &dir) {
        std::string names;
        const int n = PoseOverrides(debugShader, dir, true, &names);
        if (!dir.empty()) {
            CHECK(n > 0, "pose scene: the DLL took the shader variants");
            printf("         %c runs its own %s (%s)%s\n", tag - 32, names.c_str(), dir.c_str(), oracleView ? ", with the truth" : "");
        }
        if (oracleView && (n > 0 || tag == 'b')) {
            debugExtra(oracleView);
            run.oracle = oracle; run.prevAll = prevAll; run.seen = seen;
        }
        run.tag = tag;
        run.jitFrames = tag == 'b' && g_poseJit == kJitCam;
        const bool times = EnvStr("VRUPSCALE_TEST_PASSTIMES")[0] == '1' && g_passTimes;
        if (times) g_passTimes(nullptr, nullptr, 0, 1);   // (nothing older)
        PoseResult r = noRun ? PoseResult() : RunPoseSequence(g, tgt, q, app, views, warm, measure, cls, prevXY, run);
        if (times) {   // (frames come 4 ms apart here: the GPU may clock down between them; compare A with B, not with VR)
            double ms[32] = {};
            const char *names[32] = {};
            const int np = g_passTimes(ms, names, 32, 1);
            printf("         %c: GPU ms per eye and frame:", tag - 32);
            for (int k = 0; k < np; ++k) printf(" %s %.3f", names[k] ? names[k] : "?", ms[k]);
            printf("\n");
        }
        if (run.oracle) debugExtra(nullptr);
        run.oracle = nullptr;
        PoseOverrides(debugShader, dir, false);
        return r;
    };
    PoseResult ra = Variant('a', ovA);
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\n%s\nmode=temporal\nupscaleFactor=%.2f\nsharpness=%.2f\n[temporal]\n%s\n%s\ntemporalArea=1\n",
             iniBase, reqShared, eyes, upB.c_str(), F, sharp, extra2.c_str(), extra);
    WriteIni(ini);
    Pump(g);
    PoseResult rb = Variant('b', ovB);
    if (run.pauseAware && !noRun) {
        // the DLL says it doesn't need the app's poses while the compositor's own serve every run, and asks again soon
        // after they stop (POSE's counts are read every half second where the table is read on the GPU)
        if (g_compMode)
            CHECK(rb.pausedFrames > 0, "pose scene: the app's poses not needed while the compositor's serve (%d frames of B)", rb.pausedFrames);
        else
            CHECK(rb.pausedFrames == 0, "pose scene: without the compositor's poses the app's are always needed (%d frames paused)",
                  rb.pausedFrames);
        if (g_compMode && run.breakAt >= 0)   // (-2: they were needed already when the compositor's were refused)
            CHECK(rb.resumeMs >= 0.0 && rb.resumeMs < 1500.0, "pose scene: the app's poses asked for again %.0f ms after the "
                  "compositor's were refused", rb.resumeMs);
    }
    if (ps) UnmapViewOfFile(ps);
    if (psMap) CloseHandle(psMap);
    if (run.backdrop && !noRun) {
        // ... a stream that isn't an eye's keeps no frames ([temporal] frames: nothing there has poses; until 2026-12-03 each
        // such stream held a ring of them all the same: in the headset log six of SteamVR's backdrop's)
        typedef int (*PFN_DebugFrames)(int, uint32_t *);
        PFN_DebugFrames debugFrames = (PFN_DebugFrames)GetProcAddress(dxgi, "VrUpscaleDebugFrames");
        int eyes = 0, eyesKeeping = 0, others = 0, othersKeeping = 0;
        for (int si = 0; g_debugStream && debugFrames && si < 32; ++si) {
            uint32_t st[32] = {}, c[16] = {};
            if (si >= g_debugStream(si, st)) break;
            const bool keeps = debugFrames(si, c) > 0;
            if (st[25] == 0) { ++others; othersKeeping += keeps ? 1 : 0; }
            else { ++eyes; eyesKeeping += keeps ? 1 : 0; }
        }
        printf("         streams: %d an eye's (%d keeping frames), %d not (%d keeping frames)\n", eyes, eyesKeeping, others, othersKeeping);
        if (extra2.find("frames=") != std::string::npos)
            CHECK(others > 0 && othersKeeping == 0 && eyesKeeping == eyes, "pose scene: of the streams, the eyes' keep frames and "
                  "the one of SteamVR's backdrop doesn't (%d of %d; %d of %d)", eyesKeeping, eyes, othersKeeping, others);
    }
    const size_t total = ra.n[0] + ra.n[1] + ra.n[2] + ra.n[3] + ra.n[4];
    auto Share = [&](int k) { return total ? 100.0 * (double)ra.n[k] / (double)total : 0.0; };
    printf("         B adds: %s\n", extra2.c_str());
    printf("         region        FSR 1      A        B     (PSNR vs ground truth, dB; share of pixels)\n");
    printf("         room         %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.room.Psnr(), ra.room.Psnr(), rb.room.Psnr(), Share(0));
    printf("         panels       %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.panels.Psnr(), ra.panels.Psnr(), rb.panels.Psnr(), Share(1));
    printf("         edges        %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.edges.Psnr(), ra.edges.Psnr(), rb.edges.Psnr(), Share(2));
    printf("         revealed     %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.revealed.Psnr(), ra.revealed.Psnr(), rb.revealed.Psnr(), Share(3));
    printf("         object       %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.obj.Psnr(), ra.obj.Psnr(), rb.obj.Psnr(), Share(4));
    printf("         whole        %6.2f    %6.2f    %6.2f\n", rf.all.Psnr(), ra.all.Psnr(), rb.all.Psnr());
    printf("         steadiness   %6.2f    %6.2f    %6.2f   (room and panels: frame-to-frame error change, higher = less shimmer)\n",
           rf.flicker.Psnr(), ra.flicker.Psnr(), rb.flicker.Psnr());
    for (int k = 0; k < 2; ++k) {
        const PoseResult &r = k ? rb : ra;
        auto Fm = [&](int c) {
            static char b[3][128];
            snprintf(b[c], sizeof(b[c]), "err %.2f px (max %.1f; global cells %.2f), global %3.0f%%, conf %.2f", r.fN[c] ? r.fErr[c] / r.fN[c] : 0.0,
                     r.fErrMax[c], r.fGlob[c] > 0 ? r.fErrG[c] / r.fGlob[c] : 0.0, r.fN[c] ? 100.0 * r.fGlob[c] / r.fN[c] : 0.0,
                     r.fN[c] ? r.fConf[c] / r.fN[c] : 0.0);
            return b[c];
        };
        printf("         cells %s: room %s\n                  panels %s\n                  object %s\n", k ? "B" : "A", Fm(0), Fm(1), Fm(2));
    }
    printf("         two eyes     %6.2f    %6.2f    %6.2f   (room and panels both eyes see: the eyes' errors apart, higher = more alike;\n"
           "                      %6.2f    %6.2f    %6.2f    the left eye's own error there: unrelated errors would be 3 dB under it)\n",
           rf.BinoPsnr(), ra.BinoPsnr(), rb.BinoPsnr(), rf.BinoOwn(), ra.BinoOwn(), rb.BinoOwn());
    // (for a change meant to leave the picture alone: two builds give the same hashes, or a pixel differs somewhere)
    printf("         every picture drawn, hashed: FSR 1 %08x, A %08x, B %08x\n", rf.hash, ra.hash, rb.hash);
    // one line per run for scripts: region PSNRs, whole, steadiness, the two eyes apart and the left eye's own, cells' motion error
    const PoseResult *rs[3] = { &rf, &ra, &rb };
    for (int k = 0; k < 3; ++k) {
        const PoseResult &r = *rs[k];
        printf("#pose,%c,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n", "fab"[k], r.room.Psnr(), r.panels.Psnr(), r.edges.Psnr(),
               r.revealed.Psnr(), r.obj.Psnr(), r.all.Psnr(), r.flicker.Psnr(), r.BinoPsnr(), r.BinoOwn(),
               r.fN[0] ? r.fErr[0] / r.fN[0] : 0.0, r.fN[1] ? r.fErr[1] / r.fN[1] : 0.0);
    }
    // the reference: VRUPSCALE_TEST_IDEAL=N:sigma[:flags][,...] (frames put together, the Gaussian's sigma in output px)
    for (std::string list = EnvStr("VRUPSCALE_TEST_IDEAL"); !list.empty();) {
        const size_t comma = list.find(',');
        const std::string spec = list.substr(0, comma);
        list = comma == std::string::npos ? "" : list.substr(comma + 1);
        if (spec.empty()) continue;
        PoseIdealOpt o;
        o.N = std::max(1, atoi(spec.c_str()));
        const size_t c1 = spec.find(':'), c2 = c1 == std::string::npos ? c1 : spec.find(':', c1 + 1);
        if (c1 != std::string::npos) o.sigma = atof(spec.c_str() + c1 + 1);
        const std::string flags = c2 == std::string::npos ? "" : spec.substr(c2 + 1);
        o.depth8 = flags.find('d') != std::string::npos;
        o.cross = flags.find('x') != std::string::npos;
        o.crossNow = flags.find('s') != std::string::npos;
        const DWORD t1 = GetTickCount();
        const PoseResult r = RunPoseIdeal(q, warm, o, sharp, g_poseJit == kJitCam, cls, prevXY);
        printf("         reference %s: room %.2f panels %.2f edges %.2f revealed %.2f object %.2f whole %.2f "
               "steadiness %.2f two eyes %.2f (own %.2f)   (%.1f s)\n", spec.c_str(), r.room.Psnr(), r.panels.Psnr(), r.edges.Psnr(),
               r.revealed.Psnr(), r.obj.Psnr(), r.all.Psnr(), r.flicker.Psnr(), r.BinoPsnr(), r.BinoOwn(), (GetTickCount() - t1) / 1000.0);
        printf("#pose,i%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,0,0\n", spec.c_str(), r.room.Psnr(), r.panels.Psnr(), r.edges.Psnr(),
               r.revealed.Psnr(), r.obj.Psnr(), r.all.Psnr(), r.flicker.Psnr(), r.BinoPsnr(), r.BinoOwn());
    }
    // other upscalers' outputs: VRUPSCALE_TEST_EVAL=<folder>[,<folder>...]
    for (std::string list = EnvStr("VRUPSCALE_TEST_EVAL"); !list.empty();) {
        const size_t comma = list.find(',');
        const std::string dir = list.substr(0, comma);
        list = comma == std::string::npos ? "" : list.substr(comma + 1);
        if (dir.empty()) continue;
        PoseResult r;
        const size_t slash = dir.find_last_of("\\/");
        const std::string name = slash == std::string::npos ? dir : dir.substr(slash + 1);
        if (!PoseEvalDir(q, warm, dir.c_str(), cls, prevXY, r)) { printf("         !! no outputs (o_e<eye>_<frame>.raw) in %s\n", dir.c_str()); continue; }
        printf("         %s: room %.2f panels %.2f edges %.2f revealed %.2f object %.2f whole %.2f steadiness %.2f two eyes %.2f (own %.2f)\n",
               name.c_str(), r.room.Psnr(), r.panels.Psnr(), r.edges.Psnr(), r.revealed.Psnr(), r.obj.Psnr(), r.all.Psnr(), r.flicker.Psnr(),
               r.BinoPsnr(), r.BinoOwn());
        printf("#pose,x:%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,0,0\n", name.c_str(), r.room.Psnr(), r.panels.Psnr(), r.edges.Psnr(),
               r.revealed.Psnr(), r.obj.Psnr(), r.all.Psnr(), r.flicker.Psnr(), r.BinoPsnr(), r.BinoOwn());
    }
    if (!noRun) CHECK(AllFinite(rb.lastOut), "pose scene, B: output finite and in range");
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\pose_gt.ppm", outDir); SavePpm(ra.lastGt, path);
    snprintf(path, sizeof(path), "%s\\pose_a.ppm", outDir); SavePpm(ra.lastOut, path);
    snprintf(path, sizeof(path), "%s\\pose_b.ppm", outDir); SavePpm(rb.lastOut, path);
    snprintf(path, sizeof(path), "%s\\pose_input.ppm", outDir); SavePpm(q.in[0][q.frames - 1], path);
    for (int i = q.frames - dump; i < q.frames; ++i)   // the truth and the frames given, beside the runs' outputs
        for (int e = 0; e < 2; ++e) {
            snprintf(path, sizeof(path), "%s\\pose_gt_e%d_%03d.raw", outDir, e, i); WriteRaw(q.gt[e][i], path);
            snprintf(path, sizeof(path), "%s\\pose_in_e%d_%03d.raw", outDir, e, i); WriteRaw(q.in[e][i], path);
        }
    ClearAll(g);
    if (debugExtra) debugExtra(nullptr);
    SafeRelease(oracleView); SafeRelease(oracle);
    SafeRelease(views[0]); SafeRelease(views[1]); SafeRelease(app);
    SafeRelease(run.backdrop); SafeRelease(backdropTex);
    run.backdropWin.Release();
    tgt.Release();
    CompRelease();
    g_compEye[0].valid = g_compEye[1].valid = false;
}

// VRUPSCALE_TEST_DEV2=1 (after RunPoseTest on the harness's device, with the DLL's stats lines every second): the scene once
// more on a device made anew, as a compositor that makes its device again. The DLL makes all its state for that device
// anew, POSE's buffers among them, whose counts start from zero; the first device's stay as they were. What the DLL logs of
// POSE's counts must then be counts, not differences taken across the two devices' buffers (until 2026-12-03 one device's
// last counts were taken from the other's: about 4.29e9 runs in a stats line, and the verdict on the table, on which the
// depth warp is planned, from those).
static void RunPoseSecondDevice(Gfx &g, const World &world, const char *iniBase, const char *reqShared, int W, int H, float F,
                                UINT misc, const char *extra, const char *outDir)
{
    printf("[pose: once more on a device made anew]\n");
    Gfx g2;
    if (!InitGfx(g2) || !g2.dev) {
        CHECK(false, "pose scene: a second device made");
        return;
    }
    g2.rc = g2.ctx;
    if (g.deferred) {
        g2.deferred = SUCCEEDED(g2.dev->CreateDeferredContext(0, &g2.rc)) && g2.rc;
        if (!g2.deferred) g2.rc = g2.ctx;
    }
    RunPoseTest(g2, world, iniBase, reqShared, W, H, F, misc, extra, outDir);
    Sleep(1200);   // (a stats line after the last run)
    Pump(g2);
    // every number in the log's "compositor poses on the GPU" lines (counts of runs, frames, entries: thousands at most here)
    const char *logPath = EnvStr("VRUPSCALE_LOG");
    FILE *f = logPath[0] ? fopen(logPath, "rb") : nullptr;
    unsigned lines = 0;
    double most = 0.0;
    if (f) {
        char line[4096];
        while (fgets(line, sizeof(line), f)) {
            const char *at = strstr(line, "compositor poses on the GPU: ");
            if (!at) continue;
            ++lines;
            for (const char *p = at; *p; ++p)
                if (*p >= '0' && *p <= '9' && (p == at || !(p[-1] >= '0' && p[-1] <= '9') && p[-1] != '.')) most = std::max(most, strtod(p, nullptr));
        }
        fclose(f);
    }
    CHECK(f != nullptr && lines > 0 && most < 1e7, "pose scene on a device made anew: POSE's counts in the DLL's stats lines are counts "
          "(%u lines, the largest number %.0f)", lines, most);
    ClearAll(g2);
    if (g2.rc && g2.rc != g2.ctx) g2.rc->Release();
}
