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
// and the DLL's motion per refinement cell of eye 0 against the true motion.
//
// Environment: VRUPSCALE_TEST_TURN (the head's turn per frame, degrees: 0.5 is about 11 degrees a second
// at 22 fps), VRUPSCALE_TEST_PARALLAX (its sideways movement per frame, cm), VRUPSCALE_TEST_STICK (turning
// with the stick per frame, degrees: the camera turns, the head's pose doesn't), VRUPSCALE_TEST_MEASURE
// (the centred part of the output measured, a fraction of its width and height; 1 = all), W, H, FACTOR,
// FRAMES (default 640 x 640 at 1.3, 24 frames).
//
// The poses (VRUPSCALE_TEST_POSES=1): each frame's head pose (without the stick's turning, as SteamVR
// reports it) goes to the DLL as the app would send it; VRUPSCALE_TEST_POSE_LAG=1 sends it one frame late.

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
static const double kPoseIpd = 0.064;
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
static const double kPoseObjZ = -1.25, kPoseObjW = 0.35, kPoseObjY0 = -0.2, kPoseObjY1 = 0.15, kPoseObjV = 0.012;   // m, m per frame

struct PoseFrame {
    double yaw, pitch, roll;   // the head's turn (radians)
    P3 head;                   // its position (m)
    double stick;              // turning with the stick so far (radians, about the vertical through the start)
    double objX;               // the object's left edge (m)
};

struct PoseCam { R3 r; P3 p; };   // world from camera, the eye's position

static R3 HeadRot(const PoseFrame &f) { return RMulR(RotY(f.yaw), RMulR(RotX(f.pitch), RotZ(f.roll))); }

static PoseCam PoseCamera(const PoseFrame &f, int eye)
{
    const R3 hr = HeadRot(f), sr = RotY(f.stick);
    PoseCam c;
    c.r = RMulR(sr, hr);
    c.p = RMul(sr, P3Add(f.head, RMul(hr, { eye ? 0.5 * kPoseIpd : -0.5 * kPoseIpd, 0.0, 0.0 })));
    return c;
}

// screen (input px, pixel centres at +0.5) <-> the direction (u, v, -1) in the eye's camera
static P3 PoseDir(int eye, int W, int H, double sx, double sy)
{
    const double *p = kPoseProj[eye];
    return { p[0] + sx / W * (p[1] - p[0]), p[3] - sy / H * (p[3] - p[2]), -1.0 };
}
static bool PoseProject(const PoseCam &c, int eye, int W, int H, P3 X, double &sx, double &sy, double *zOut = nullptr)
{
    const P3 x = RTMul(c.r, P3Sub(X, c.p));
    if (x.z > -1e-6) return false;
    const double u = x.x / -x.z, v = x.y / -x.z, *p = kPoseProj[eye];
    sx = (u - p[0]) / (p[1] - p[0]) * W;
    sy = (p[3] - v) / (p[3] - p[2]) * H;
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

static V3 PoseColor(const World &Wd, const PHit &h, double objX)
{
    if (h.id == -2) {
        const float u = (float)((h.x.x - objX) / kPoseObjW * 64.0), v = (float)((kPoseObjY1 - h.x.y) / kPoseObjW * 64.0);
        return ObjectColor(u, v);
    }
    if (h.id < 0) return { 0.0f, 0.0f, 0.0f };
    const PQuad &q = kPoseQuads[h.id];
    const double a = q.axis == 0 ? h.x.z : h.x.x, b = q.axis == 1 ? h.x.z : h.x.y;
    if (q.id != 0 && std::min(std::min(a - q.a0, q.a1 - a), std::min(b - q.b0, q.b1 - b)) < 0.006) return { 0.05f, 0.05f, 0.06f };
    float wx = fmodf((float)(a * q.scale) + q.offA, (float)Wd.w), wy = fmodf((float)(-b * q.scale) + q.offB, (float)Wd.h);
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
// pixel's centre when `depth`.
static Image PoseRender(const World &Wd, const PoseFrame &f, int eye, int W, int H, int w, int h, bool depth)
{
    Image im;
    im.w = w; im.h = h;
    im.px.resize(size_t(w) * h * 4);
    const PoseCam c = PoseCamera(f, eye);
    const double scale = (double)W / w;
    PoseParallel(h, [&](int y) {
        for (int x = 0; x < w; ++x) {
            float r = 0, g = 0, b = 0;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) {
                    const P3 d = RMul(c.r, PoseDir(eye, W, H, (x + (i + 0.5) / 4.0) * scale, (y + (j + 0.5) / 4.0) * scale));
                    const PHit hit = PoseCast(c.p, d, f.objX);
                    const V3 col = PoseColor(Wd, hit, f.objX);
                    r += col.r; g += col.g; b += col.b;
                }
            float *p = im.at(x, y);
            p[0] = r / 16; p[1] = g / 16; p[2] = b / 16; p[3] = 1.0f;
            if (depth) {
                const PHit hit = PoseCast(c.p, RMul(c.r, PoseDir(eye, W, H, (x + 0.5) * scale, (y + 0.5) * scale)), f.objX);
                p[3] = (float)std::min(1.0, kPoseDepthC / std::max(hit.t, 1e-3));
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
};

struct PoseResult {
    Acc room, panels, edges, revealed, obj, all, flicker;
    size_t n[5] = {};
    Image lastOut, lastGt;
    double fErr[3] = {}, fConf[3] = {}, fGlob[3] = {}, fErrG[3] = {}, fErrMax[3] = {};
    size_t fN[3] = {};
};

static float PoseEnvF(const char *name, float def) { return EnvStr(name)[0] ? (float)atof(EnvStr(name)) : def; }

static PoseSeq MakePoseSequence(const World &Wd, int W, int H, int OW, int OH, int frames, uint32_t seed)
{
    PoseSeq q;
    q.w = W; q.h = H; q.ow = OW; q.oh = OH; q.frames = frames;
    const double kDeg = 3.14159265358979 / 180.0;
    const double turn = PoseEnvF("VRUPSCALE_TEST_TURN", 0.5f) * kDeg, par = PoseEnvF("VRUPSCALE_TEST_PARALLAX", 0.3f) * 0.01,
                 stick = PoseEnvF("VRUPSCALE_TEST_STICK", 0.0f) * kDeg;
    Rng rng(seed);
    PoseFrame cur = { 0.0, -0.05, 0.0, { 0.0, 0.0, 0.0 }, 0.0, -0.9 };
    for (int i = 0; i < frames; ++i) {
        q.f.push_back(cur);
        // the turn's speed varies (it speeds up and slows down), with a little tremor; tilting less
        cur.yaw += turn * (0.75 + 0.25 * sin(6.2831853 * i / 16.0)) + 0.03 * kDeg * rng.N();
        cur.pitch += 0.35 * turn * sin(6.2831853 * i / 20.0 + 1.0) + 0.03 * kDeg * rng.N();
        cur.roll += 0.1 * turn * sin(6.2831853 * i / 12.0) + 0.02 * kDeg * rng.N();
        cur.head.x += par * (0.5 + 0.9 * rng.N());
        cur.head.y += par * (0.15 + 0.6 * rng.N());
        cur.head.z += par * 0.3 * rng.N();
        cur.stick += stick;
        cur.objX += kPoseObjV;
    }
    for (int i = 0; i < frames; ++i)
        for (int e = 0; e < 2; ++e) {
            q.in[e].push_back(PoseRender(Wd, q.f[i], e, W, H, W, H, true));
            q.gt[e].push_back(PoseRender(Wd, q.f[i], e, W, H, OW, OH, false));
        }
    return q;
}

// Per output pixel of frame i, eye e: 0 room, 1 panels, 2 edges, 3 revealed, 4 object; -1 outside the measured
// part. Also each pixel's position in the frame before (output px), for steadiness.
static void PoseClassify(const PoseSeq &q, int i, int e, float measure, std::vector<int8_t> &cls, std::vector<float> &prevXY)
{
    const int ow = q.ow, oh = q.oh;
    const double r = (double)q.w / ow;
    std::vector<int8_t> ids(size_t(ow) * oh);
    std::vector<PHit> hits(size_t(ow) * oh);
    const PoseCam c = PoseCamera(q.f[i], e);
    PoseParallel(oh, [&](int y) {
        for (int x = 0; x < ow; ++x) {
            const PHit h = PoseCast(c.p, RMul(c.r, PoseDir(e, q.w, q.h, (x + 0.5) * r, (y + 0.5) * r)), q.f[i].objX);
            hits[size_t(y) * ow + x] = h;
            ids[size_t(y) * ow + x] = (int8_t)PoseId(h);
        }
    });
    cls.assign(size_t(ow) * oh, -1);
    prevXY.assign(size_t(ow) * oh * 2, -1e9f);
    const int mx0 = std::max(8, (int)lround(ow * 0.5 * (1.0 - measure))), my0 = std::max(8, (int)lround(oh * 0.5 * (1.0 - measure)));
    PoseParallel(oh, [&](int y) {
        if (y < my0 || y >= oh - my0) return;
        for (int x = mx0; x < ow - mx0; ++x) {
            const int id = ids[size_t(y) * ow + x];
            bool edge = false;
            for (int k = -2; k <= 2 && !edge; ++k)
                edge = ids[size_t(y) * ow + x + k] != id || ids[size_t(y + k) * ow + x] != id;
            // back through the last frames: hidden behind something nearer in any of them?
            bool revealed = false;
            PHit h = hits[size_t(y) * ow + x];
            for (int k = i; k > 0 && k > i - 4 && !revealed; --k) {
                double px, py, z;
                P3 X = h.x;
                if (h.id == -2) X.x -= q.f[k].objX - q.f[k - 1].objX;
                const PoseCam cp = PoseCamera(q.f[k - 1], e);
                if (!PoseProject(cp, e, q.w, q.h, X, px, py, &z)) { revealed = true; break; }
                if (k == i) {
                    prevXY[(size_t(y) * ow + x) * 2] = (float)(px / r - 0.5);
                    prevXY[(size_t(y) * ow + x) * 2 + 1] = (float)(py / r - 0.5);
                }
                if (px < 0 || py < 0 || px >= q.w || py >= q.h) { revealed = true; break; }
                const PHit hp = PoseCast(cp.p, RMul(cp.r, PoseDir(e, q.w, q.h, px, py)), q.f[k - 1].objX);
                if (PoseId(hp) != id || fabs(hp.t - z) > 0.01 * z) revealed = true;
                h = hp;
                h.x = X;
            }
            cls[size_t(y) * ow + x] = edge ? 2 : (revealed ? 3 : (id == kPoseObjId ? 4 : (id == 0 ? 0 : 1)));
        }
    });
}

static void PoseFlow(const PoseSeq &q, int i, float measure, PoseResult &res)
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
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) {
            const float *v = &fl[((size_t)y * gw + x) * 4];
            const double sx = (x + 0.5) * 4.0, sy = (y + 0.5) * 4.0;
            if (sx < mx || sy < my || sx > q.w - mx || sy > q.h - my) continue;
            auto Cast = [&](double ax, double ay) { return PoseCast(c.p, RMul(c.r, PoseDir(0, q.w, q.h, ax, ay)), q.f[i].objX); };
            const PHit h = Cast(sx, sy);
            const int id = PoseId(h);
            bool edge = false;
            for (int k = -4; k <= 4 && !edge; k += 2)
                edge = PoseId(Cast(sx + k, sy)) != id || PoseId(Cast(sx, sy + k)) != id;
            if (edge) continue;
            double px, py;
            if (!PosePrev(q.f[i], q.f[i - 1], 0, q.w, q.h, h, px, py)) continue;
            const int k = id == kPoseObjId ? 2 : (id == 0 ? 0 : 1);
            const double err = hypot(v[0] - (px - sx), v[1] - (py - sy));
            res.fErr[k] += err;
            res.fErrMax[k] = std::max(res.fErrMax[k], err);
            res.fConf[k] += v[2];
            res.fGlob[k] += v[3];
            if (v[3] > 0.5) res.fErrG[k] += err;
            res.fN[k]++;
        }
}

// The head poses, as the app sends them (control_shared.h): the mapping beside this process's test channel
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
        m[3] = (float)(e ? 0.5 * kPoseIpd : -0.5 * kPoseIpd);
    }
    ps->ring[ps->count % kVuPoseRing] = v;
    ps->count = ps->count + 1;
    MemoryBarrier();
    InterlockedIncrement((volatile LONG *)&ps->seq);
}

static PoseResult RunPoseSequence(Gfx &g, EyeTarget &tgt, const PoseSeq &q, ID3D11Texture2D *app, ID3D11ShaderResourceView *views[2],
                                  int warm, float measure, const std::vector<std::vector<int8_t>> cls[2],
                                  const std::vector<std::vector<float>> &prevXY, VuPoseShare *ps, int lag)
{
    PoseResult res;
    Image prevOut, prevGt;
    static uint32_t frameNo = 0;
    for (int i = 0; i < q.frames; ++i) {
        if (lag == 0) PoseSend(ps, q.f[i], ++frameNo);   // (the app saw the frame's pose before the compositor draws it)
        UploadSlices(g, app, q.in[0][i], q.in[1][i]);
        for (int e = 0; e < 2; ++e) {
            Image out = DrawEye(g, tgt, views[e], e);
            if (i < warm) continue;
            const Image &gt = q.gt[e][i];
            const std::vector<int8_t> &c = cls[e][i];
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
            if (e == 0 && i > warm && prevOut.w == out.w) {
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
                            auto E = [&](int xx, int yy) { return prevOut.at(xx, yy)[ch] - prevGt.at(xx, yy)[ch]; };
                            const float pe = (E(x0, y0) * (1 - fx) + E(x0 + 1, y0) * fx) * (1 - fy) +
                                             (E(x0, y0 + 1) * (1 - fx) + E(x0 + 1, y0 + 1) * fx) * fy;
                            e1[ch] = (out.at(x, y)[ch] - gt.at(x, y)[ch]) - pe;
                        }
                        res.flicker.Add(e1, zero);
                    }
            }
            if (e == 0) { prevOut = out; prevGt = gt; }
            if (i == q.frames - 1 && e == 0) { res.lastOut = out; res.lastGt = gt; }
        }
        if (lag != 0) PoseSend(ps, q.f[i], ++frameNo);   // (only after: the compositor drew it with the frame before's)
        if (i >= warm) PoseFlow(q, i, measure, res);
        Sleep(4);   // > dedupeMs: the next draw of a texture is a new compositor frame
    }
    return res;
}

static void RunPoseTest(Gfx &g, const World &world, const char *iniBase, const char *reqShared, int W, int H, float F, UINT misc,
                        const char *extra, const char *outDir)
{
    const int OW = (int)lroundf(W * F), OH = (int)lroundf(H * F);
    const int frames = EnvStr("VRUPSCALE_TEST_FRAMES")[0] ? std::max(12, atoi(EnvStr("VRUPSCALE_TEST_FRAMES"))) : 24;
    const float measure = std::min(1.0f, std::max(0.1f, PoseEnvF("VRUPSCALE_TEST_MEASURE", 1.0f)));
    const std::string extra2 = EnvStr("VRUPSCALE_TEST_EXTRA2")[0] ? EnvStr("VRUPSCALE_TEST_EXTRA2") : "depth=alpha";
    const DWORD t0 = GetTickCount();
    PoseSeq q = MakePoseSequence(world, W, H, OW, OH, frames, 4242);
    printf("[pose: %dx%d -> %dx%d, %d frames, 2 eyes; turn %.2f deg/frame, sideways %.2f cm/frame, stick %.2f deg/frame; measured: %.0f%%]\n",
           W, H, OW, OH, frames, PoseEnvF("VRUPSCALE_TEST_TURN", 0.5f), PoseEnvF("VRUPSCALE_TEST_PARALLAX", 0.3f),
           PoseEnvF("VRUPSCALE_TEST_STICK", 0.0f), measure * 100.0f);
    std::vector<std::vector<int8_t>> cls[2];
    std::vector<std::vector<float>> prevXY(frames);
    for (int e = 0; e < 2; ++e) {
        cls[e].resize(frames);
        for (int i = 0; i < frames; ++i) {
            std::vector<float> pxy;
            PoseClassify(q, i, e, measure, cls[e][i], pxy);
            if (e == 0) prevXY[i] = std::move(pxy);
        }
    }
    printf("         (scene rendered in %.1f s)\n", (GetTickCount() - t0) / 1000.0);
    std::vector<Image> blank = { q.in[0][0], q.in[1][0] };
    ID3D11Texture2D *app = MakeTexture(g, DXGI_FORMAT_R8G8B8A8_TYPELESS, blank, misc);
    ID3D11ShaderResourceView *views[2] = { MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0),
                                           MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1) };
    EyeTarget tgt;
    EnsureEyeTarget(g, tgt, OW, OH);
    // the head poses (VRUPSCALE_TEST_POSES=1), as the app sends them; the DLL needs the projection too
    HANDLE psMap = nullptr;
    VuPoseShare *ps = EnvStr("VRUPSCALE_TEST_POSES")[0] == '1' ? PoseOpenShare(&psMap) : nullptr;
    const int lag = EnvStr("VRUPSCALE_TEST_POSE_LAG")[0] == '1' ? 1 : 0;
    if (EnvStr("VRUPSCALE_TEST_POSES")[0] == '1') {
        CHECK(ps != nullptr && ps->magic == kVuPosesMagic, "pose scene: the DLL made the mapping for the head poses");
        printf("         head poses to the DLL%s\n", lag ? ", one frame late" : "");
    }
    char eyes[256];
    snprintf(eyes, sizeof(eyes), "[eyes]\nprojection=%.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f\n", kPoseProj[0][0], kPoseProj[0][1],
             kPoseProj[0][2], kPoseProj[0][3], kPoseProj[1][0], kPoseProj[1][1], kPoseProj[1][2], kPoseProj[1][3]);
    char ini[4096];
    const int warm = 8;
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\nmode=fsr\nupscaleFactor=%.2f\nsharpness=0.5\n[temporal]\ntemporalArea=1\n",
             iniBase, reqShared, eyes, F);
    WriteIni(ini);
    Pump(g);
    PoseResult rf = RunPoseSequence(g, tgt, q, app, views, warm, measure, cls, prevXY, ps, lag);
    // (the extras before the defaults: Windows' ini reading takes a key's first line, so B's own come first)
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\nmode=temporal\nupscaleFactor=%.2f\nsharpness=0.5\n[temporal]\n%s\ntemporalArea=1\n",
             iniBase, reqShared, eyes, F, extra);
    WriteIni(ini);
    Pump(g);
    PoseResult ra = RunPoseSequence(g, tgt, q, app, views, warm, measure, cls, prevXY, ps, lag);
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\nmode=temporal\nupscaleFactor=%.2f\nsharpness=0.5\n[temporal]\n%s\n%s\ntemporalArea=1\n",
             iniBase, reqShared, eyes, F, extra2.c_str(), extra);
    WriteIni(ini);
    Pump(g);
    PoseResult rb = RunPoseSequence(g, tgt, q, app, views, warm, measure, cls, prevXY, ps, lag);
    if (ps) UnmapViewOfFile(ps);
    if (psMap) CloseHandle(psMap);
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
    CHECK(AllFinite(rb.lastOut), "pose scene, B: output finite and in range");
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\pose_gt.ppm", outDir); SavePpm(ra.lastGt, path);
    snprintf(path, sizeof(path), "%s\\pose_a.ppm", outDir); SavePpm(ra.lastOut, path);
    snprintf(path, sizeof(path), "%s\\pose_b.ppm", outDir); SavePpm(rb.lastOut, path);
    snprintf(path, sizeof(path), "%s\\pose_input.ppm", outDir); SavePpm(q.in[0][q.frames - 1], path);
    ClearAll(g);
    SafeRelease(views[0]); SafeRelease(views[1]); SafeRelease(app);
    tgt.Release();
}
