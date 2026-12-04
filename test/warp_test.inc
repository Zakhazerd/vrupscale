// The warp scene (VRUPSCALE_TEST_ONLY=warp, tools/ab/warp.sh): [temporal] depthWarp. The pose scene's room, shown as a
// headset shows it: a display that refreshes VRUPSCALE_TEST_HZ times a second (75) and a game that renders
// VRUPSCALE_TEST_FPS frames a second (45), each frame shown from the refresh it was rendered for until the next one comes
// (at 45 on 75: twice, twice, once). The game renders each frame with the head's pose at that refresh (its prediction
// exact). At every refresh SteamVR turns the frame on show from the pose it was rendered with to the head's pose at the
// refresh (its rotation-only warp, done here on the CPU from what the eye draw sampled), and that is compared with the
// truth: the room rendered from the head's pose at the refresh. The turn is all SteamVR corrects, so at a refresh that
// shows a frame again everything near jumps back by the head's movement since; the warp moves it by its depth.
//
// The DLL gets each draw's poses as SteamVR's distortion shader has them (CompBind: the frame's render pose and the
// display's pose, [temporal] poseSource). A runs with the settings given (VRUPSCALE_TEST_EXTRA), B with those and its own
// on top (VRUPSCALE_TEST_EXTRA2, default depthWarp=1). Both need depth=alpha and headModel=pose for the warp.
//
// Head movement in cm and degrees a second as on the headset (2740 px per eye): this scene's pictures are W px wide, so
// every movement is scaled by 2740 / W, which moves the pictures by as many px as the headset's would.
//   VRUPSCALE_TEST_MOVE="x y z" (cm/s, steady; x right, y up, z back), VRUPSCALE_TEST_SWAY (cm: sideways and back, at
//   0.5 Hz), VRUPSCALE_TEST_TURN (deg/s), VRUPSCALE_TEST_TREMOR (times the usual, 1), VRUPSCALE_TEST_STICK (deg/s turned
//   with the stick), VRUPSCALE_TEST_WALK (cm/s walked forward with the stick), VRUPSCALE_TEST_OBJV (the object, cm/s; 0),
//   VRUPSCALE_TEST_REFRESHES (60; the first 15 are not measured), VRUPSCALE_TEST_SEED (the tremor's path),
//   VRUPSCALE_TEST_DEPTH_BITS (8: the alpha's bits; fewer: coarser depth), VRUPSCALE_TEST_NODEPTH (all, edge or toggle:
//   alpha 255, no depth, in every frame, in a band round the picture, or in game frames 8 to 15; near: 254 everywhere, as
//   the avatar shader writes where the camera's depth texture is missing), VRUPSCALE_TEST_OBJZ (the object's distance, m;
//   1.25: it covers the same part of the picture at any distance, and with OBJV the head's speed it moves along with the
//   head, like the user's body; nearer than 0.25 m its alpha is 254, as the shader's), VRUPSCALE_TEST_CB (map;
//   update, offset, copy, ring as in pose.sh; none: no poses),
//   VRUPSCALE_TEST_CB_PLANE (m: SteamVR's warp puts every point this far, not turning only; it is done so here too),
//   VRUPSCALE_TEST_CB1=init (cb1 made with its bytes and never written, one for both eyes, as SteamVR's in the headset:
//   the DLL can only read it from the GPU),
//   VRUPSCALE_TEST_SHARPNESS (0.5), VRUPSCALE_TEST_OVERRIDES (a folder of <SHADER>.cso, tools/ab/variant.sh: B runs them in
//   place of the DLL's own), VRUPSCALE_TEST_GAZE=1 (the temporal area follows a gaze that wanders over the picture, as in
//   pose_test.inc).
//
// Measured over the display pixels whose point SteamVR's turn finds in the frame on show (the rest is the picture's own
// border), per region at the display pose: room, panels (the near things), edges (2 px round a change of surface),
// revealed (a point the frame on show doesn't see: hidden there behind something nearer), the object (moving on its
// own). Separately for refreshes that show a frame again (where the warp works) and first showings; the worst 1% of the
// pixels' errors (8-bit levels) per region at the repeated showings; steadiness (eye 0: the change of the error at a
// point from one refresh to the next; higher = less judder). And what the DLL did at each refresh and eye: warped with
// the true movement, warped with another, or not.

struct WarpSeq {
    int w = 0, h = 0, ow = 0, oh = 0, R = 0, K = 0, warm = 15;
    double hz = 75, fps = 45, kS = 1;
    std::vector<PoseFrame> disp;              // per refresh: the head and the world then
    std::vector<int> frameOf;                 // per refresh: the game frame on show
    std::vector<int> first;                   // per game frame: its first refresh (the pose it is rendered with)
    std::vector<Image> in[2];                 // per game frame: its picture (alpha: the inverse depth)
    std::vector<std::vector<uint8_t>> gt[2];  // per refresh: the truth at the display pose (RGBA8, output size)
    std::vector<std::vector<int8_t>> cls[2];  // per refresh: each display pixel's region (-1: not measured)
    std::vector<std::vector<float>> prevXY;   // eye 0, per refresh: where each display pixel's point was at the refresh before
};

// The eye's pose as SteamVR has it (the head's, without the stick's turning and walking, which move the playspace)
static void WarpEyePose(const PoseFrame &f, int eye, R3 &r, P3 &p)
{
    r = HeadRot(f);
    p = P3Add(f.head, RMul(r, { eye ? 0.5 * g_poseIpd : -0.5 * g_poseIpd, 0.0, 0.0 }));
}

// SteamVR's warp at refresh r for eye e: from the display's eye to the eye the frame on show was rendered with, every point
// at one depth along the display's axis: g_compPlane m, or turning only at the depth of NDC z 0.99999 in the display's
// projection (CompBind's: near 0.1, far 50: 49.75 m), as its shader does
struct WarpTurn { R3 m; P3 off; double plane; };   // render eye <- display eye: d' = m d plane + off (off = Rk^T (pd - pk))

static WarpTurn WarpTurnOf(const WarpSeq &q, int r, int e)
{
    R3 rd, rk;
    P3 pd, pk;
    WarpEyePose(q.disp[r], e, rd, pd);
    WarpEyePose(q.disp[q.first[q.frameOf[r]]], e, rk, pk);
    R3 rkT;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) rkT.m[i * 3 + j] = rk.m[j * 3 + i];
    const double nr = 0.1, fr = 50.0;
    return { RMulR(rkT, rd), RTMul(rk, P3Sub(pd, pk)), g_compPlane > 0.0 ? g_compPlane : nr * fr / (fr - 0.99999 * (fr - nr)) };
}

// Where SteamVR's warp (WarpTurnOf) takes display pixel (x, y) (output px): its place in the frame on show (output px).
// False: outside that picture.
static bool WarpTurnAt(const WarpSeq &q, const WarpTurn &turn, int e, double x, double y, double &sx, double &sy)
{
    const double rr = (double)q.w / q.ow;
    P3 d = RMul(turn.m, PoseDir(e, q.w, q.h, (x + 0.5) * rr, (y + 0.5) * rr));
    d = P3Add(P3Mul(d, turn.plane), turn.off);
    if (d.z > -1e-6) return false;
    const double u = d.x / -d.z, v = d.y / -d.z, *pj = kPoseProj[e];
    sx = (u - pj[0]) / (pj[1] - pj[0]) * q.w / rr - 0.5;
    sy = (pj[3] - v) / (pj[3] - pj[2]) * q.h / rr - 0.5;
    return sx >= 1.0 && sy >= 1.0 && sx <= q.ow - 2.0 && sy <= q.oh - 2.0;
}

static WarpSeq MakeWarpSequence(const World &Wd, int W, int H, int OW, int OH, int R, double hz, double fps, uint32_t seed)
{
    WarpSeq q;
    q.w = W; q.h = H; q.ow = OW; q.oh = OH; q.R = R; q.hz = hz; q.fps = fps;
    q.kS = 2740.0 / W;
    const double kDeg = 3.14159265358979 / 180.0, dt = 1.0 / hz;
    double mv[3] = {};
    if (EnvStr("VRUPSCALE_TEST_MOVE")[0]) sscanf(EnvStr("VRUPSCALE_TEST_MOVE"), "%lf %lf %lf", &mv[0], &mv[1], &mv[2]);
    const double turn = PoseEnvF("VRUPSCALE_TEST_TURN", 0.0f) * kDeg, tremor = PoseEnvF("VRUPSCALE_TEST_TREMOR", 1.0f),
                 stick = PoseEnvF("VRUPSCALE_TEST_STICK", 0.0f) * kDeg, sway = PoseEnvF("VRUPSCALE_TEST_SWAY", 0.0f) * 0.01 * q.kS,
                 walk = PoseEnvF("VRUPSCALE_TEST_WALK", 0.0f) * 0.01 * q.kS, objv = PoseEnvF("VRUPSCALE_TEST_OBJV", 0.0f) * 0.01 * q.kS;
    Rng rng(seed);
    // VRUPSCALE_TEST_OBJZ: the object at another distance, covering the same part of the picture (pose_test.inc)
    const double objS = PoseObjAt(PoseEnvF("VRUPSCALE_TEST_OBJZ", 1.25f));
    PoseFrame cur = { 0.0, -0.05, 0.0, { 0.0, 0.0, 0.0 }, 0.0, -0.9 * objS };
    for (int r = 0; r < R; ++r) {
        PoseFrame f = cur;
        f.head.x += sway * sin(6.2831853 * 0.5 * r * dt);
        q.disp.push_back(f);
        // a head held still still moves: about 0.016 degrees and 0.1 mm a refresh at random (as on the headset; the
        // position scaled like every movement here)
        cur.yaw += turn * dt + tremor * 0.016 * kDeg * rng.N();
        cur.pitch += tremor * 0.016 * kDeg * rng.N();
        cur.roll += tremor * 0.01 * kDeg * rng.N();
        cur.head.x += mv[0] * 0.01 * q.kS * dt + tremor * 0.0001 * q.kS * rng.N();
        cur.head.y += mv[1] * 0.01 * q.kS * dt + tremor * 0.0001 * q.kS * rng.N();
        cur.head.z += mv[2] * 0.01 * q.kS * dt + tremor * 0.0001 * q.kS * rng.N();
        cur.stick += stick * dt;
        cur.walk += walk * dt;
        cur.objX += objv * dt;
    }
    for (int k = 0;; ++k) {   // the game's frames: frame k for the first refresh at or after k / fps
        const int r = (int)ceil(k * hz / fps - 1e-9);
        if (r >= R) break;
        q.first.push_back(r);
    }
    q.K = (int)q.first.size();
    q.frameOf.assign(R, 0);
    for (int r = 0, k = 0; r < R; ++r) {
        while (k + 1 < q.K && q.first[k + 1] <= r) ++k;
        q.frameOf[r] = k;
    }
    const int bits = std::min(8, std::max(2, (int)PoseEnvF("VRUPSCALE_TEST_DEPTH_BITS", 8.0f)));
    const std::string nd = EnvStr("VRUPSCALE_TEST_NODEPTH");
    for (int k = 0; k < q.K; ++k)
        for (int e = 0; e < 2; ++e) {
            Image im = PoseRender(Wd, q.disp[q.first[k]], e, W, H, W, H, true);
            if (bits < 8) {   // coarser depth: the alpha to `bits` bits, then back to 8
                const float lv = (float)((1 << bits) - 1);
                for (size_t i = 3; i < im.px.size(); i += 4) im.px[i] = roundf(roundf(im.px[i] * lv) / lv * 255.0f) / 255.0f;
            }
            const bool all = nd == "all" || (nd == "toggle" && k >= 8 && k < 16), edge = nd == "edge", nearAll = nd == "near";
            if (all || edge || nearAll) {   // VRUPSCALE_TEST_NODEPTH: alpha 255 (no depth) everywhere, or in a band round the picture;
                                         // near: 254 everywhere, as the avatar shader writes where the depth texture is missing
                const int bx = W * 12 / 100, by = H * 12 / 100;
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x)
                        if (all || nearAll || x < bx || y < by || x >= W - bx || y >= H - by) im.at(x, y)[3] = nearAll ? 254.0f / 255.0f : 1.0f;
            }
            q.in[e].push_back(std::move(im));
        }
    const double rr = (double)W / OW;
    for (int e = 0; e < 2; ++e) {
        q.gt[e].resize(R);
        q.cls[e].resize(R);
    }
    q.prevXY.resize(R);
    for (int r = 0; r < R; ++r)
        for (int e = 0; e < 2; ++e) {
            const Image g = PoseRender(Wd, q.disp[r], e, W, H, OW, OH, false);
            std::vector<uint8_t> &gb = q.gt[e][r];
            gb.resize(size_t(OW) * OH * 4);
            for (size_t i = 0; i < gb.size(); ++i) gb[i] = (uint8_t)lroundf(std::min(1.0f, std::max(0.0f, g.px[i])) * 255.0f);
            if (r < q.warm) continue;
            // regions at the display pose; revealed: not seen by the camera the frame on show was rendered with
            const PoseFrame &fd = q.disp[r], &fk = q.disp[q.first[q.frameOf[r]]];
            const PoseCam cd = PoseCamera(fd, e), ck = PoseCamera(fk, e);
            std::vector<int8_t> ids(size_t(OW) * OH);
            std::vector<PHit> hits(size_t(OW) * OH);
            PoseParallel(OH, [&](int y) {
                for (int x = 0; x < OW; ++x) {
                    const PHit h = PoseCast(cd.p, RMul(cd.r, PoseDir(e, W, H, (x + 0.5) * rr, (y + 0.5) * rr)), fd.objX);
                    hits[size_t(y) * OW + x] = h;
                    ids[size_t(y) * OW + x] = (int8_t)PoseId(h);
                }
            });
            std::vector<int8_t> &c = q.cls[e][r];
            c.assign(size_t(OW) * OH, -1);
            const WarpTurn turn = WarpTurnOf(q, r, e);
            if (e == 0) q.prevXY[r].assign(size_t(OW) * OH * 2, -1e9f);
            PoseParallel(OH, [&](int y) {
                if (y < 8 || y >= OH - 8) return;
                for (int x = 8; x < OW - 8; ++x) {
                    const size_t at = size_t(y) * OW + x;
                    double sx, sy;
                    if (!WarpTurnAt(q, turn, e, x, y, sx, sy)) continue;   // (SteamVR's turn finds nothing of the frame there)
                    const int id = ids[at];
                    bool edge = false;
                    for (int k = -2; k <= 2 && !edge; ++k) edge = ids[at + k] != id || ids[size_t(y + k) * OW + x] != id;
                    P3 X = hits[at].x;
                    if (hits[at].id == -2) X.x -= fd.objX - fk.objX;   // (the object where it was when the frame was rendered)
                    double px, py, z;
                    bool revealed = !PoseProject(ck, e, W, H, X, px, py, &z) || px < 0 || py < 0 || px >= W || py >= H;
                    if (!revealed) {
                        const PHit hk = PoseCast(ck.p, RMul(ck.r, PoseDir(e, W, H, px, py)), fk.objX);
                        revealed = PoseId(hk) != id || fabs(hk.t - z) > 0.01 * z;
                    }
                    c[at] = (int8_t)(edge ? 2 : (revealed ? 3 : (id == kPoseObjId ? 4 : (id == 0 ? 0 : 1))));
                    if (e == 0 && r > q.warm) {   // the point at the refresh before (steadiness)
                        P3 Xp = hits[at].x;
                        if (hits[at].id == -2) Xp.x -= fd.objX - q.disp[r - 1].objX;
                        if (PoseProject(PoseCamera(q.disp[r - 1], 0), 0, W, H, Xp, px, py)) {
                            q.prevXY[r][at * 2] = (float)(px / rr - 0.5);
                            q.prevXY[r][at * 2 + 1] = (float)(py / rr - 0.5);
                        }
                    }
                }
            });
        }
    return q;
}

// VRUPSCALE_TEST_STRESS=1: a third run with B's settings in which settings change while it runs (RunWarpTest): called at the
// start of each refresh
static std::function<void(int)> g_warpHook;

struct WarpResult {
    Acc reg[2][5], all[2], flicker;   // [0] repeated showings, [1] first showings
    size_t n[2][5] = {};
    std::vector<uint32_t> hist[5];    // repeated showings: each pixel's error (mean over RGB, 8-bit levels) in quarter levels
    uint32_t warpedRight = 0, warpedWrong = 0, copied = 0, notPlanned = 0, unread = 0, repeats = 0;
    uint32_t tailRight = 0, tailChecks = 0, notFinite = 0;   // (the last 8 refreshes' checks; refreshes whose picture wasn't finite)
    uint32_t hash = 2166136261u;      // of every measured refresh's two pictures as drawn (FNV-1a): equal runs, equal hashes
    Acc tail;                         // ... and the whole picture there, shown again
    uint32_t why[8] = {};             // the GPU's reasons for a copy
    double maxDeltaErr = 0, corrSum = 0, corrMax = 0;
    Image last, lastGt;
    WarpResult() { for (auto &h : hist) h.assign(1025, 0); }
    double Worst1(int k) const        // the mean of the worst 1% (8-bit levels)
    {
        uint64_t total = 0;
        for (uint32_t v : hist[k]) total += v;
        if (!total) return 0.0;
        const double want = std::max(1.0, total * 0.01);
        double got = 0, sum = 0;
        for (int b = 1024; b >= 0 && got < want; --b) {
            const double take = std::min((double)hist[k][b], want - got);
            got += take;
            sum += take * (b + 0.5) * 0.25;
        }
        return sum / got;
    }
};

// SteamVR's turn of what the eye draw sampled (bilinear), measured against the truth
static void WarpMeasure(const WarpSeq &q, int r, int e, const Image &out, WarpResult &res, Image &prevD, std::vector<uint8_t> &prevGt)
{
    const int OW = q.ow, OH = q.oh;
    const bool repeat = q.first[q.frameOf[r]] != r;
    Image D;
    D.w = OW; D.h = OH;
    D.px.assign(size_t(OW) * OH * 4, 0.0f);
    const WarpTurn turn = WarpTurnOf(q, r, e);
    PoseParallel(OH, [&](int y) {
        for (int x = 0; x < OW; ++x) {
            double sx, sy;
            if (!WarpTurnAt(q, turn, e, x, y, sx, sy)) continue;
            const int x0 = (int)floor(sx), y0 = (int)floor(sy);
            const float fx = (float)(sx - x0), fy = (float)(sy - y0);
            float *d = D.at(x, y);
            for (int ch = 0; ch < 3; ++ch)
                d[ch] = (out.at(x0, y0)[ch] * (1 - fx) + out.at(x0 + 1, y0)[ch] * fx) * (1 - fy) +
                        (out.at(x0, y0 + 1)[ch] * (1 - fx) + out.at(x0 + 1, y0 + 1)[ch] * fx) * fy;
        }
    });
    const std::vector<int8_t> &c = q.cls[e][r];
    const std::vector<uint8_t> &gt = q.gt[e][r];
    const int s = repeat ? 0 : 1;
    if (repeat) ++res.repeats;
    for (size_t at = 0; at < c.size(); ++at) {
        const int k = c[at];
        if (k < 0) continue;
        const float *a = &D.px[at * 4];
        const float b[3] = { gt[at * 4] / 255.0f, gt[at * 4 + 1] / 255.0f, gt[at * 4 + 2] / 255.0f };
        res.reg[s][k].Add(a, b);
        res.all[s].Add(a, b);
        res.n[s][k]++;
        if (repeat) {
            const double err = (fabs(a[0] - b[0]) + fabs(a[1] - b[1]) + fabs(a[2] - b[2])) / 3.0 * 255.0;
            res.hist[k][std::min(1024, (int)(err * 4.0))]++;
        }
    }
    if (e != 0) return;
    if (r > q.warm && prevD.w == OW) {   // steadiness: the error's change at each point of room and panels since the refresh before
        const std::vector<float> &pp = q.prevXY[r];
        for (int y = 8; y < OH - 8; ++y)
            for (int x = 8; x < OW - 8; ++x) {
                const size_t at = size_t(y) * OW + x;
                if (c[at] != 0 && c[at] != 1) continue;
                const float px = pp[at * 2], py = pp[at * 2 + 1];
                const int x0 = (int)floorf(px), y0 = (int)floorf(py);
                if (x0 < 1 || y0 < 1 || x0 >= OW - 2 || y0 >= OH - 2) continue;
                bool ok = true;   // (the four round it measured at the refresh before: inside what SteamVR's turn showed)
                for (int j = 0; j < 4 && ok; ++j) ok = q.cls[0][r - 1][size_t(y0 + (j >> 1)) * OW + x0 + (j & 1)] >= 0;
                if (!ok) continue;
                const float fx = px - x0, fy = py - y0;
                float e1[3], zero[3] = { 0, 0, 0 };
                for (int ch = 0; ch < 3; ++ch) {
                    auto E = [&](int xx, int yy) { return prevD.at(xx, yy)[ch] - prevGt[(size_t(yy) * OW + xx) * 4 + ch] / 255.0f; };
                    const float pe = (E(x0, y0) * (1 - fx) + E(x0 + 1, y0) * fx) * (1 - fy) + (E(x0, y0 + 1) * (1 - fx) + E(x0 + 1, y0 + 1) * fx) * fy;
                    e1[ch] = (D.at(x, y)[ch] - gt[at * 4 + ch] / 255.0f) - pe;
                }
                res.flicker.Add(e1, zero);
            }
    }
    prevD = D;
    prevGt = gt;
    if (repeat) {   // (the pictures saved: the last refresh that shows a frame again)
        res.last = D;
        res.lastGt.w = OW; res.lastGt.h = OH;
        res.lastGt.px.resize(gt.size());
        for (size_t i = 0; i < gt.size(); ++i) res.lastGt.px[i] = gt[i] / 255.0f;
    }
}

// The DLL's warp at the refresh just drawn (VrUpscaleDebugWarp): warped with the true movement, another, or not
typedef int (*PFN_DebugWarp)(int, uint32_t *);

static void WarpCheck(const WarpSeq &q, int r, PFN_DebugWarp dw, WarpResult &res)
{
    if (!dw) return;
    for (int e = 0; e < 2; ++e) {
        uint32_t v[64];
        int found = 0;
        for (int si = 0; si < 8 && !found; ++si) {
            const int rc = dw(si, v);
            if (rc == 0) break;
            if (rc > 0 && (int)v[35] == e + 1) found = 1;
        }
        if (!found) { res.unread++; continue; }
        if (!v[32]) { res.notPlanned++; continue; }   // (the CPU didn't plan it: less than warpMin, or no poses)
        const uint32_t why = v[0];
        if (why != 0) {
            res.copied++;
            res.why[std::min(why, 7u)]++;
            continue;
        }
        R3 rk, rd;
        P3 pk, pd;
        WarpEyePose(q.disp[q.first[q.frameOf[r]]], e, rk, pk);
        WarpEyePose(q.disp[r], e, rd, pd);
        const P3 t = RTMul(rk, P3Sub(pd, pk));   // the eye's movement in the frame's eye space
        float d[3], corr;
        memcpy(d, &v[1], 12);
        memcpy(&corr, &v[15], 4);
        const double err = sqrt((d[0] - t.x) * (d[0] - t.x) + (d[1] - t.y) * (d[1] - t.y) + (d[2] - t.z) * (d[2] - t.z));
        res.maxDeltaErr = std::max(res.maxDeltaErr, err / q.kS);
        if (err < 1e-4 * q.kS) res.warpedRight++; else res.warpedWrong++;
        res.corrSum += corr;
        res.corrMax = std::max(res.corrMax, (double)corr);
    }
}

// app3, views3 (VRUPSCALE_TEST_TEXTURES=3): each frame into the texture of its table entry (its id mod 3), all three bound at
// t0..t2 at every eye draw and the one shown sampled, as SteamVR's compositor binds them
static WarpResult RunWarpSequence(Gfx &g, EyeTarget &tgt, const WarpSeq &q, ID3D11Texture2D *app, ID3D11ShaderResourceView *views[2],
                                  bool cb, PFN_DebugWarp dw, ID3D11Texture2D *const *app3 = nullptr,
                                  ID3D11ShaderResourceView *(*views3)[2] = nullptr)
{
    WarpResult res;
    Image prevD;
    std::vector<uint8_t> prevGt;
    static uint32_t frameBase = 0;
    // VRUPSCALE_TEST_EARLY (with three textures): a game frame's pixels are in its texture a refresh before it is first shown.
    // 1: before the compositor's table lists the frame too (the game's GPU work done just before the compositor learns of
    // it); 2: the table lists it at that refresh already, for the next one (g_compNext: its index names the frame, whose
    // predicted vsync is the next refresh's, and the shader takes the fallback, the frame on show).
    // VRUPSCALE_TEST_EARLY_LEAD=n: n refreshes before (1; at the earliest when the frame before it is first shown).
    const int earlyMode = app3 ? atoi(EnvStr("VRUPSCALE_TEST_EARLY")) : 0;
    const bool early = earlyMode != 0;
    const int lead = std::max(1, atoi(EnvStr("VRUPSCALE_TEST_EARLY_LEAD")));
    for (int r = 0; r < q.R; ++r) {
        if (g_warpHook) g_warpHook(r);
        PoseGazeAt(r);   // (VRUPSCALE_TEST_GAZE)
        const int k = q.frameOf[r];
        const uint32_t fid = frameBase + k + 1;   // (the table's frame id: its entry fid % 3)
        if (!early || r == 0) {
            if (q.first[k] == r) UploadSlices(g, app3 ? app3[fid % 3] : app, q.in[0][k], q.in[1][k]);
        }
        const int nextAt = (early && k + 1 < q.K) ? std::max(q.first[k + 1] - lead, q.first[k]) : -1;
        if (nextAt == r) UploadSlices(g, app3[(fid + 1) % 3], q.in[0][k + 1], q.in[1][k + 1]);
        const bool nextNow = nextAt >= 0 && r >= nextAt;   // (the next frame is in its texture)
        if (cb) {   // SteamVR's record of the frame on show and the pose it turns it to
            g_compVsync += 2;
            for (int e = 0; e < 2; ++e) {
                CompEye &ce = g_compEye[e];
                R3 rk, rd;
                P3 pk, pd;
                WarpEyePose(q.disp[q.first[k]], e, rk, pk);
                WarpEyePose(q.disp[r], e, rd, pd);
                ce.valid = true;
                ce.frameId = fid;
                memcpy(ce.R, rk.m, sizeof(ce.R));
                memcpy(ce.Rc, rd.m, sizeof(ce.Rc));
                ce.p[0] = pk.x; ce.p[1] = pk.y; ce.p[2] = pk.z;
                ce.pc[0] = pd.x; ce.pc[1] = pd.y; ce.pc[2] = pd.z;
                for (int j = 0; j < 4; ++j) ce.proj[j] = kPoseProj[e][j];
                CompEye &cn = g_compNext[e];
                cn.valid = earlyMode == 2 && nextNow;
                if (cn.valid) {
                    g_compNextStep = 2u * (uint32_t)(q.first[k + 1] - r);   // (its predicted vsync: the refresh it is first shown at)
                    WarpEyePose(q.disp[q.first[k + 1]], e, rk, pk);
                    cn.frameId = fid + 1;
                    memcpy(cn.R, rk.m, sizeof(cn.R));
                    cn.p[0] = pk.x; cn.p[1] = pk.y; cn.p[2] = pk.z;
                    for (int j = 0; j < 4; ++j) cn.proj[j] = kPoseProj[e][j];
                }
            }
        }
        Image outs[2];
        for (int e = 0; e < 2; ++e) {
            if (app3) {
                ID3D11ShaderResourceView *const v3[3] = { views3[0][e], views3[1][e], views3[2][e] };
                outs[e] = DrawEye3(g, tgt, v3, e, fid % 3);
            } else {
                outs[e] = DrawEye(g, tgt, views[e], e);
            }
        }
        if (r >= q.warm) {
            const uint32_t right0 = res.warpedRight;
            if (q.first[k] != r) WarpCheck(q, r, dw, res);
            if (q.first[k] != r && r >= q.R - 8) {   // (the run's end apart: what a stress run has come back to)
                res.tailRight += res.warpedRight - right0;
                res.tailChecks += 2;
            }
            const Acc all0 = res.all[0];
            for (int e = 0; e < 2; ++e) {
                const uint8_t *hb = (const uint8_t *)outs[e].px.data();
                for (size_t hi = 0, hn = outs[e].px.size() * sizeof(outs[e].px[0]); hi < hn; ++hi) res.hash = (res.hash ^ hb[hi]) * 16777619u;
                if (!AllFinite(outs[e])) res.notFinite++;
                WarpMeasure(q, r, e, outs[e], res, prevD, prevGt);
            }
            if (q.first[k] != r && r >= q.R - 8) {
                res.tail.se += res.all[0].se - all0.se;
                res.tail.n += res.all[0].n - all0.n;
            }
        }
        Sleep(4);   // > dedupeMs: the next draw of a texture is the next refresh
    }
    frameBase += q.K + 16;   // (the next run's frames are new ones)
    return res;
}

static void RunWarpTest(Gfx &g, const World &world, const char *iniBase, const char *reqShared, int W, int H, float F, UINT misc,
                        const char *extra, const char *outDir)
{
    const int OW = (int)lroundf(W * F), OH = (int)lroundf(H * F);
    const int R = std::max(30, (int)PoseEnvF("VRUPSCALE_TEST_REFRESHES", 60.0f));
    const double hz = PoseEnvF("VRUPSCALE_TEST_HZ", 75.0f), fps = std::min((double)PoseEnvF("VRUPSCALE_TEST_FPS", 45.0f), hz);
    const std::string extra2 = EnvStr("VRUPSCALE_TEST_EXTRA2")[0] ? EnvStr("VRUPSCALE_TEST_EXTRA2") : "depthWarp=1";
    const uint32_t seed = EnvStr("VRUPSCALE_TEST_SEED")[0] ? (uint32_t)strtoul(EnvStr("VRUPSCALE_TEST_SEED"), nullptr, 10) : 4242u;
    const float sharp = PoseEnvF("VRUPSCALE_TEST_SHARPNESS", 0.5f);
    const std::string cbm = EnvStr("VRUPSCALE_TEST_CB")[0] ? EnvStr("VRUPSCALE_TEST_CB") : "map";
    // VRUPSCALE_TEST_WARP_STATS=1: the DLL's stats lines every second (its depthWarp line among them), with GPU timing
    std::string base = iniBase;
    if (EnvStr("VRUPSCALE_TEST_WARP_STATS")[0] == '1') {
        const size_t at = base.find("statsIntervalSec=0");
        if (at != std::string::npos) base.replace(at, 18, "statsIntervalSec=1\ngpuTiming=1");
    }
    iniBase = base.c_str();
    g_poseIpd = PoseEnvF("VRUPSCALE_TEST_IPD", 0.064f);
    g_poseJit = kJitNone;
    g_compPlane = PoseEnvF("VRUPSCALE_TEST_CB_PLANE", 0.0f);
    const DWORD t0 = GetTickCount();
    const WarpSeq q = MakeWarpSequence(world, W, H, OW, OH, R, hz, fps, seed);
    printf("[warp: %dx%d -> %dx%d, %d refreshes at %.0f Hz (from %d), a game at %.0f fps (%d frames); move \"%s\" cm/s, sway %.1f cm, "
           "turn %.1f deg/s, stick %.1f deg/s, walk %.1f cm/s, object %.1f cm/s (as on a 2740 px headset: x%.2f here)]\n",
           W, H, OW, OH, R, hz, q.warm, fps, q.K, EnvStr("VRUPSCALE_TEST_MOVE")[0] ? EnvStr("VRUPSCALE_TEST_MOVE") : "0 0 0",
           PoseEnvF("VRUPSCALE_TEST_SWAY", 0.0f), PoseEnvF("VRUPSCALE_TEST_TURN", 0.0f), PoseEnvF("VRUPSCALE_TEST_STICK", 0.0f),
           PoseEnvF("VRUPSCALE_TEST_WALK", 0.0f), PoseEnvF("VRUPSCALE_TEST_OBJV", 0.0f), q.kS);
    if (seed != 4242u || PoseEnvF("VRUPSCALE_TEST_TREMOR", 1.0f) != 1.0f || sharp != 0.5f || PoseEnvF("VRUPSCALE_TEST_DEPTH_BITS", 8.0f) != 8.0f)
        printf("         seed %u, tremor x%.2f, sharpness %.2f, depth %d bits\n", seed, PoseEnvF("VRUPSCALE_TEST_TREMOR", 1.0f), sharp,
               (int)PoseEnvF("VRUPSCALE_TEST_DEPTH_BITS", 8.0f));
    printf("         (scene rendered in %.1f s)\n", (GetTickCount() - t0) / 1000.0);
    std::vector<Image> blank = { q.in[0][0], q.in[1][0] };
    ID3D11Texture2D *app = MakeTexture(g, DXGI_FORMAT_R8G8B8A8_TYPELESS, blank, misc);
    ID3D11ShaderResourceView *views[2] = { MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0),
                                           MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1) };
    // VRUPSCALE_TEST_TEXTURES=3: an eye's last three frames in three textures, bound at t0..t2, as SteamVR binds them
    const bool three = EnvStr("VRUPSCALE_TEST_TEXTURES")[0] == '3';
    ID3D11Texture2D *app3[3] = {};
    ID3D11ShaderResourceView *views3[3][2] = {};
    if (three) {
        for (int t = 0; t < 3; ++t) {
            app3[t] = MakeTexture(g, DXGI_FORMAT_R8G8B8A8_TYPELESS, blank, misc);
            for (int e = 0; e < 2; ++e) views3[t][e] = MakeView(g, app3[t], DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, e);
        }
        printf("         three textures per eye, bound at t0..t2 at every eye draw and the one shown sampled, as SteamVR binds them\n");
        if (EnvStr("VRUPSCALE_TEST_EARLY")[0] == '1')
            printf("         each game frame's pixels are in its texture a refresh before the table lists it and it is first shown\n");
        if (EnvStr("VRUPSCALE_TEST_EARLY")[0] == '2')
            printf("         each game frame's pixels are in its texture, and the frame in the table (its index), a refresh before it is first shown\n");
    }
    EyeTarget tgt;
    EnsureEyeTarget(g, tgt, OW, OH);
    const int mode = cbm == "map" ? 1 : (cbm == "update" ? 2 : (cbm == "offset" ? 3 : (cbm == "copy" ? 4 : (cbm == "ring" ? 5 :
                     (cbm == "hidden" ? 6 : 0)))));
    if (mode) CHECK(CompInit(g, mode), "warp scene: the compositor's constant buffers (%s) made", cbm.c_str());
    else printf("         no compositor buffers: no poses for the DLL\n");
    if (mode && three && EnvStr("VRUPSCALE_TEST_EARLY")[0] == '2') g_compVr = true;   // (a frame's ids once: when it is listed)
    if (g_compPlane > 0.0) printf("         SteamVR's warp puts every point %.2f m away (not turning only)\n", g_compPlane);
    PFN_DebugWarp dw = (PFN_DebugWarp)GetProcAddress(GetModuleHandleA("dxgi.dll"), "VrUpscaleDebugWarp");
    PoseGazeStart(g);   // (VRUPSCALE_TEST_GAZE)
    char eyes[256];
    snprintf(eyes, sizeof(eyes), "[eyes]\nprojection=%.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f\n%s", kPoseProj[0][0], kPoseProj[0][1],
             kPoseProj[0][2], kPoseProj[0][3], kPoseProj[1][0], kPoseProj[1][1], kPoseProj[1][2], kPoseProj[1][3], PoseGazeIni());
    char ini[4096];
    // (the extras before the defaults: Windows' ini reading takes a key's first line, so B's own come first)
    // VRUPSCALE_TEST_UPSCALE: [upscale] lines for A and B (fxaa=after, sharpness=1 ...), VRUPSCALE_TEST_UPSCALE2: more for B
    const std::string upA = EnvStr("VRUPSCALE_TEST_UPSCALE"), upB = std::string(EnvStr("VRUPSCALE_TEST_UPSCALE2")) + "\n" + upA;
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\n%s\nmode=temporal\nupscaleFactor=%.2f\nsharpness=%.2f\n[temporal]\n%s\ntemporalArea=1\n",
             iniBase, reqShared, eyes, upA.c_str(), F, sharp, extra);
    WriteIni(ini);
    Pump(g);
    const WarpResult ra = RunWarpSequence(g, tgt, q, app, views, mode != 0, dw, three ? app3 : nullptr, three ? views3 : nullptr);
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\n%s\nmode=temporal\nupscaleFactor=%.2f\nsharpness=%.2f\n[temporal]\n%s\n%s\ntemporalArea=1\n",
             iniBase, reqShared, eyes, upB.c_str(), F, sharp, extra2.c_str(), extra);
    WriteIni(ini);
    Pump(g);
    const PFN_DebugShader debugShader = (PFN_DebugShader)GetProcAddress(GetModuleHandleA("dxgi.dll"), "VrUpscaleDebugShader");
    const std::string ov = EnvStr("VRUPSCALE_TEST_OVERRIDES");
    if (!ov.empty()) {
        std::string names;
        const int nov = PoseOverrides(debugShader, ov, true, &names);
        CHECK(nov > 0, "warp scene: the DLL took the shader variants");
        printf("         B runs its own %s (%s)\n", names.c_str(), ov.c_str());
    }
    const WarpResult rb = RunWarpSequence(g, tgt, q, app, views, mode != 0, dw, three ? app3 : nullptr, three ? views3 : nullptr);
    if (!ov.empty()) PoseOverrides(debugShader, ov, false);
    printf("         B adds: %s\n", extra2.c_str());
    const char *names[5] = { "room", "panels", "edges", "revealed", "object" };
    size_t tot[2] = {};
    for (int s = 0; s < 2; ++s)
        for (int k = 0; k < 5; ++k) tot[s] += ra.n[s][k];
    printf("         region       shown again (%u)            first showing\n", ra.repeats / 2);
    printf("                      A        B      share     A        B     (PSNR vs the truth at the display pose, dB)\n");
    for (int k = 0; k < 5; ++k)
        printf("         %-9s   %6.2f   %6.2f   %4.1f%%   %6.2f   %6.2f\n", names[k], ra.reg[0][k].Psnr(), rb.reg[0][k].Psnr(),
               tot[0] ? 100.0 * ra.n[0][k] / tot[0] : 0.0, ra.reg[1][k].Psnr(), rb.reg[1][k].Psnr());
    printf("         whole       %6.2f   %6.2f            %6.2f   %6.2f\n", ra.all[0].Psnr(), rb.all[0].Psnr(), ra.all[1].Psnr(), rb.all[1].Psnr());
    printf("         steadiness  %6.2f   %6.2f   (eye 0, room and panels: the error's change from refresh to refresh, all refreshes)\n",
           ra.flicker.Psnr(), rb.flicker.Psnr());
    printf("         worst 1%%, shown again (mean error of the worst 1%% of the pixels, 8-bit levels):");
    for (int k = 0; k < 5; ++k) printf(" %s %.1f -> %.1f", names[k], ra.Worst1(k), rb.Worst1(k));
    printf("\n");
    for (int k = 0; k < 2; ++k) {
        const WarpResult &x = k ? rb : ra;
        printf("         %c at the refreshes shown again (per eye): warped with the true movement %u, with another %u (largest "
               "error %.2f mm), copied by the GPU %u (reasons 1..7: %u %u %u %u %u %u %u), not planned %u, not read %u; correction "
               "mean %.2f px, largest %.2f\n", 'A' + k, x.warpedRight, x.warpedWrong, x.maxDeltaErr * 1000.0, x.copied, x.why[1], x.why[2],
               x.why[3], x.why[4], x.why[5], x.why[6], x.why[7], x.notPlanned, x.unread,
               (x.warpedRight + x.warpedWrong) ? x.corrSum / (x.warpedRight + x.warpedWrong) : 0.0, x.corrMax);
    }
    // (for a change meant to leave the picture alone: two builds give the same hashes, or a pixel differs somewhere)
    printf("         every picture measured, hashed: A %08x, B %08x\n", ra.hash, rb.hash);
    // one line per run for scripts: shown again (room, panels, edges, revealed, object, whole), first showings' whole,
    // steadiness, the worst 1% (room, panels, edges, revealed, object), warped right, wrong, copied, not planned
    for (int k = 0; k < 2; ++k) {
        const WarpResult &x = k ? rb : ra;
        printf("#warp,%c,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%u\n", 'a' + k, x.reg[0][0].Psnr(),
               x.reg[0][1].Psnr(), x.reg[0][2].Psnr(), x.reg[0][3].Psnr(), x.reg[0][4].Psnr(), x.all[0].Psnr(), x.all[1].Psnr(),
               x.flicker.Psnr(), x.Worst1(0), x.Worst1(1), x.Worst1(2), x.Worst1(3), x.Worst1(4), x.warpedRight, x.warpedWrong, x.copied,
               x.notPlanned);
    }
    CHECK(AllFinite(rb.last), "warp scene, B: output finite and in range");
    if (EnvStr("VRUPSCALE_TEST_STRESS")[0] == '1') {
        // A third run with B's settings in which things change while it runs, as they do in a session: the depth warp off
        // and on by its shortcut, frames off and on, the upscale factor (every texture planned anew, new streams), FSR 1
        // and back, depth=alpha off and on. Nothing may break: every picture finite, the D3D11 debug layer (if on) quiet,
        // and at the end the warp works as in B's own run.
        auto With = [&](const char *up, const char *tp) {
            snprintf(ini, sizeof(ini), "%srequireShared=%s\n%s[upscale]\n%s\n%s\nmode=temporal\nupscaleFactor=%.2f\nsharpness=%.2f\n[temporal]\n%s\n%s\n%s\ntemporalArea=1\n",
                     iniBase, reqShared, eyes, up, upB.c_str(), F, sharp, tp, extra2.c_str(), extra);
            WriteIni(ini);
            Pump(g);
        };
        g_warpHook = [&](int r) {
            switch (r) {
            case 18: case 22: if (g_hotkey) { g_hotkey(11); Pump(g); } break;   // Ctrl+F12: the depth warp off, on
            case 26: With("", "frames=0"); break;
            case 30: With("", ""); break;
            case 34: With("upscaleFactor=1.00", ""); break;
            case 36: With("", ""); break;
            case 40: With("mode=fsr", ""); break;
            case 42: With("", ""); break;
            case 44: With("", "depth=off"); break;
            case 46: With("", ""); break;
            }
        };
        With("", "");
        const WarpResult rc = RunWarpSequence(g, tgt, q, app, views, mode != 0, dw, three ? app3 : nullptr, three ? views3 : nullptr);
        g_warpHook = nullptr;
        printf("         stress (B's settings; depthWarp off at refresh 18, on at 22; frames=0 at 26, back at 30; factor 1.0 at 34, "
               "back at 36; FSR 1 at 40, back at 42; depth off at 44, back at 46): the last 8 refreshes shown again: whole %.2f dB "
               "(B's own run there %.2f), warped with the true movement %u of %u (B %u of %u); all run: warped right %u, wrong %u, "
               "copied %u, not planned %u, not read %u; pictures not finite %u\n",
               rc.tail.Psnr(), rb.tail.Psnr(), rc.tailRight, rc.tailChecks, rb.tailRight, rb.tailChecks, rc.warpedRight,
               rc.warpedWrong, rc.copied, rc.notPlanned, rc.unread, rc.notFinite);
        CHECK(rc.notFinite == 0, "warp scene, stress: every refresh's picture finite and in range");
        CHECK(rc.tailChecks > 0 && rc.tailRight + 2 >= rb.tailRight && rc.tail.Psnr() > rb.tail.Psnr() - 3.0,
              "warp scene, stress: after the changes the warp works as in B's own run");
    }
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\warp_gt.ppm", outDir); SavePpm(ra.lastGt, path);
    snprintf(path, sizeof(path), "%s\\warp_a.ppm", outDir); SavePpm(ra.last, path);
    snprintf(path, sizeof(path), "%s\\warp_b.ppm", outDir); SavePpm(rb.last, path);
    ClearAll(g);
    SafeRelease(views[0]); SafeRelease(views[1]); SafeRelease(app);
    for (int t = 0; t < 3; ++t) { SafeRelease(views3[t][0]); SafeRelease(views3[t][1]); SafeRelease(app3[t]); }
    tgt.Release();
    CompRelease();
    g_compEye[0].valid = g_compEye[1].valid = false;
    g_compPlane = 0.0;
}
