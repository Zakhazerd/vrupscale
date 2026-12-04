// Depth from alpha (VRUPSCALE_TEST_ONLY=depth, tools/ab/depth.sh): what the temporal upscaler gains when
// each pixel's inverse depth comes in the eye texture's alpha, as an avatar shader could put it there in
// VRChat. The depth scene (SceneAtD in temporal_tests.inc) has panels at several distances in front of
// the world and a head that moves sideways as well as turning, so nearer things move further and
// uncover what is behind them. FSR 1, temporal as it is, and temporal with [temporal] depth=alpha run
// over the same frames; the table compares them against ground truth per region:
//   far       the background, away from edges and from anything just uncovered
//   near      the panels, likewise (parallax: they move differently from the background)
//   edges     within 2 output px of where one layer meets another
//   revealed  points hidden behind something nearer in any of the last 4 frames (disocclusion)
//   object    the moving object (its own motion, which depth says nothing about)
//   steadiness  far and near: how much a point's error changes from one frame to the next
// VRUPSCALE_TEST_SEED: the head's path (777): one path repeats exactly, the spread over several is the noise floor.

struct DepthResult {
    Acc farL, nearL, edges, revealed, obj, all, flicker;
    size_t n[5] = {};
    Image lastOut, lastGt;
    // the DLL's motion per refinement cell (eye 0) against the true motion: far, near, object (cells away from edges)
    double fErr[3] = {}, fConf[3] = {}, fGlob[3] = {}, fErrG[3] = {};
    size_t fN[3] = {};
};

static int DepthIdAt(const World &Wd, const SceneFrame &f, int eye, float sx, float sy)
{
    int id = 0;
    SceneAtD(Wd, f, eye, sx, sy, nullptr, &id);
    return id;
}

// Where the point of layer `id` at screen (sx, sy) in frame a was in frame b, the frame before.
static void DepthPrevPos(const SceneFrame &a, const SceneFrame &b, int id, float &sx, float &sy)
{
    if (id == kObjId) {   // the object moves on its own, in screen space
        sx -= a.objX - b.objX;
        sy -= a.objY - b.objY;
        return;
    }
    const float w = LayerW(id);   // (screen + turn + head movement * w is fixed for a point of the layer)
    sx += (a.ox - b.ox) + (a.tx - b.tx) * w;
    sy += (a.oy - b.oy) + (a.ty - b.ty) * w;
}

// Per output pixel of frame i, eye e: 0 far, 1 near, 2 edges, 3 revealed, 4 object; -1 outside the
// measured part. Also each pixel's position in the frame before (output px), for steadiness.
static void DepthClassify(const World &Wd, const Sequence &q, int i, int e, std::vector<int8_t> &cls, std::vector<float> &prevXY)
{
    const float r = (float)q.w / (float)q.ow;   // input px per output px
    const int ow = q.ow, oh = q.oh;
    std::vector<int8_t> ids(size_t(ow) * oh);
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x) ids[size_t(y) * ow + x] = (int8_t)DepthIdAt(Wd, q.f[i], e, (x + 0.5f) * r, (y + 0.5f) * r);
    cls.assign(size_t(ow) * oh, -1);
    prevXY.assign(size_t(ow) * oh * 2, -1e9f);
    for (int y = 8; y < oh - 8; ++y)
        for (int x = 8; x < ow - 8; ++x) {
            const int id = ids[size_t(y) * ow + x];
            bool edge = false;
            for (int k = -2; k <= 2 && !edge; ++k)
                edge = ids[size_t(y) * ow + x + k] != id || ids[size_t(y + k) * ow + x] != id;
            float sx = (x + 0.5f) * r, sy = (y + 0.5f) * r;
            bool revealed = false;
            for (int k = i; k > 0 && k > i - 4 && !revealed; --k) {
                DepthPrevPos(q.f[k], q.f[k - 1], id, sx, sy);
                if (k == i) {
                    prevXY[(size_t(y) * ow + x) * 2] = sx / r - 0.5f;
                    prevXY[(size_t(y) * ow + x) * 2 + 1] = sy / r - 0.5f;
                }
                if (sx < 0 || sy < 0 || sx >= q.w || sy >= q.h || DepthIdAt(Wd, q.f[k - 1], e, sx, sy) != id) revealed = true;
            }
            cls[size_t(y) * ow + x] = edge ? 2 : (revealed ? 3 : (id == kObjId ? 4 : (id == 0 ? 0 : 1)));
        }
}

static void DepthFlow(const World &Wd, const Sequence &q, int i, DepthResult &res)
{
    if (!g_debugFlow || i == 0) return;
    int dims[3] = {};
    const int need = g_debugFlow(0, nullptr, 0, dims);
    if (need <= 0) return;
    std::vector<float> fl(need);
    if (g_debugFlow(0, fl.data(), need, dims) != need) return;
    const int gw = dims[0], gh = dims[1];
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) {
            const float *v = &fl[((size_t)y * gw + x) * 4];
            const float sx = (x + 0.5f) * 4.0f, sy = (y + 0.5f) * 4.0f;   // the cell's centre (screen: pixel centres at +0.5)
            if (sx < 12 || sy < 12 || sx > q.w - 12 || sy > q.h - 12) continue;
            const int id = DepthIdAt(Wd, q.f[i], 0, sx, sy);
            bool edge = false;
            for (int k = -4; k <= 4 && !edge; k += 2)
                edge = DepthIdAt(Wd, q.f[i], 0, sx + k, sy) != id || DepthIdAt(Wd, q.f[i], 0, sx, sy + k) != id;
            if (edge) continue;
            float px = sx, py = sy;
            DepthPrevPos(q.f[i], q.f[i - 1], id, px, py);
            const int c = id == kObjId ? 2 : (id == 0 ? 0 : 1);
            res.fErr[c] += hypot(v[0] - (px - sx), v[1] - (py - sy));
            res.fConf[c] += v[2];
            res.fGlob[c] += v[3];
            if (v[3] > 0.5) res.fErrG[c] += hypot(v[0] - (px - sx), v[1] - (py - sy));
            res.fN[c]++;
        }
}

static DepthResult RunDepthSequence(Gfx &g, EyeTarget &tgt, const World &Wd, const Sequence &q, ID3D11Texture2D *app,
                                    ID3D11ShaderResourceView *views[2], int warm,
                                    const std::vector<std::vector<int8_t>> cls[2], const std::vector<std::vector<float>> &prevXY)
{
    DepthResult res;
    Image prevOut, prevGt;
    for (int i = 0; i < q.frames; ++i) {
        UploadSlices(g, app, q.in[0][i], q.in[1][i]);
        for (int e = 0; e < 2; ++e) {
            Image out = DrawEye(g, tgt, views[e], e);
            if (i < warm) continue;
            const Image &gt = q.gt[e][i];
            const std::vector<int8_t> &c = cls[e][i];
            Acc *acc[5] = { &res.farL, &res.nearL, &res.edges, &res.revealed, &res.obj };
            for (int y = 8; y < q.oh - 8; ++y)
                for (int x = 8; x < q.ow - 8; ++x) {
                    const float *a = out.at(x, y), *b = gt.at(x, y);
                    res.all.Add(a, b);
                    const int k = c[size_t(y) * q.ow + x];
                    if (k >= 0) { acc[k]->Add(a, b); res.n[k]++; }
                }
            if (e == 0 && i > warm && prevOut.w == out.w) {   // steadiness: a point's error now and a frame ago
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
        if (i >= warm) DepthFlow(Wd, q, i, res);
        Sleep(4);   // > dedupeMs: the next draw of a texture is a new compositor frame
    }
    return res;
}

static void RunDepthTest(Gfx &g, const World &world, const char *iniBase, const char *reqShared, int W, int H, float F, UINT misc,
                         const char *extra, const char *outDir)
{
    const int OW = (int)lroundf(W * F), OH = (int)lroundf(H * F);
    const int frames = EnvStr("VRUPSCALE_TEST_FRAMES")[0] ? std::max(12, atoi(EnvStr("VRUPSCALE_TEST_FRAMES"))) : 24;
    g_depthScene = true;
    g_depthW = (float)W;
    g_depthH = (float)H;
    const uint32_t seed = EnvStr("VRUPSCALE_TEST_SEED")[0] ? (uint32_t)strtoul(EnvStr("VRUPSCALE_TEST_SEED"), nullptr, 10) : 777u;
    Sequence q = MakeSequence(world, W, H, OW, OH, frames, true, seed);
    printf("[depth: %dx%d -> %dx%d, %d frames, 2 eyes; head movement x%s, turn x%s]\n", W, H, OW, OH, frames,
           EnvStr("VRUPSCALE_TEST_PARALLAX")[0] ? EnvStr("VRUPSCALE_TEST_PARALLAX") : "1",
           EnvStr("VRUPSCALE_TEST_MOTION")[0] ? EnvStr("VRUPSCALE_TEST_MOTION") : "1");
    std::vector<std::vector<int8_t>> cls[2];
    std::vector<std::vector<float>> prevXY(frames);
    for (int e = 0; e < 2; ++e) {
        cls[e].resize(frames);
        for (int i = 0; i < frames; ++i) {
            std::vector<float> pxy;
            DepthClassify(world, q, i, e, cls[e][i], pxy);
            if (e == 0) prevXY[i] = std::move(pxy);
        }
    }
    std::vector<Image> blank = { q.in[0][0], q.in[1][0] };
    ID3D11Texture2D *app = MakeTexture(g, DXGI_FORMAT_R8G8B8A8_TYPELESS, blank, misc);
    ID3D11ShaderResourceView *views[2] = { MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0),
                                           MakeView(g, app, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1) };
    EyeTarget tgt;
    EnsureEyeTarget(g, tgt, OW, OH);
    char ini[2048];
    const int warm = 8;
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n[upscale]\nmode=fsr\nupscaleFactor=%.2f\nsharpness=0.5\n[temporal]\ntemporalArea=1\n",
             iniBase, reqShared, F);
    WriteIni(ini);
    Pump(g);
    DepthResult rf = RunDepthSequence(g, tgt, world, q, app, views, warm, cls, prevXY);
    snprintf(ini, sizeof(ini), "%srequireShared=%s\n[upscale]\nmode=temporal\nupscaleFactor=%.2f\nsharpness=0.5\n[temporal]\ntemporalArea=1\n%s\n",
             iniBase, reqShared, F, extra);
    WriteIni(ini);
    Pump(g);
    DepthResult rt = RunDepthSequence(g, tgt, world, q, app, views, warm, cls, prevXY);
    snprintf(ini, sizeof(ini),
             "%srequireShared=%s\n[upscale]\nmode=temporal\nupscaleFactor=%.2f\nsharpness=0.5\n[temporal]\ntemporalArea=1\n%s\ndepth=alpha\n",
             iniBase, reqShared, F, extra);
    WriteIni(ini);
    Pump(g);
    DepthResult rd = RunDepthSequence(g, tgt, world, q, app, views, warm, cls, prevXY);
    const size_t total = rt.n[0] + rt.n[1] + rt.n[2] + rt.n[3] + rt.n[4];
    auto Share = [&](int k) { return total ? 100.0 * (double)rt.n[k] / (double)total : 0.0; };
    printf("         region        FSR 1    temporal   +depth   (PSNR vs ground truth, dB; share of pixels)\n");
    printf("         far          %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.farL.Psnr(), rt.farL.Psnr(), rd.farL.Psnr(), Share(0));
    printf("         near         %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.nearL.Psnr(), rt.nearL.Psnr(), rd.nearL.Psnr(), Share(1));
    printf("         edges        %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.edges.Psnr(), rt.edges.Psnr(), rd.edges.Psnr(), Share(2));
    printf("         revealed     %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.revealed.Psnr(), rt.revealed.Psnr(), rd.revealed.Psnr(), Share(3));
    printf("         object       %6.2f    %6.2f    %6.2f   %4.1f%%\n", rf.obj.Psnr(), rt.obj.Psnr(), rd.obj.Psnr(), Share(4));
    printf("         whole frame  %6.2f    %6.2f    %6.2f\n", rf.all.Psnr(), rt.all.Psnr(), rd.all.Psnr());
    printf("         steadiness   %6.2f    %6.2f    %6.2f   (far and near: frame-to-frame error change, higher = less shimmer)\n",
           rf.flicker.Psnr(), rt.flicker.Psnr(), rd.flicker.Psnr());
    for (int k = 0; k < 2; ++k) {
        const DepthResult &r = k ? rd : rt;
        auto F = [&](int c) {
            static char b[4][96];
            snprintf(b[c], sizeof(b[c]), "err %.2f px (global cells %.2f), global %3.0f%%, conf %.2f", r.fN[c] ? r.fErr[c] / r.fN[c] : 0.0,
                     r.fGlob[c] > 0 ? r.fErrG[c] / r.fGlob[c] : 0.0,
                     r.fN[c] ? 100.0 * r.fGlob[c] / r.fN[c] : 0.0, r.fN[c] ? r.fConf[c] / r.fN[c] : 0.0);
            return b[c];
        };
        printf("         cells (%s): far %s | near %s | object %s\n", k ? "+depth" : "temporal", F(0), F(1), F(2));
    }
    CHECK(AllFinite(rd.lastOut), "temporal with depth: output finite and in range");
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\depth_gt.ppm", outDir); SavePpm(rt.lastGt, path);
    snprintf(path, sizeof(path), "%s\\depth_temporal.ppm", outDir); SavePpm(rt.lastOut, path);
    snprintf(path, sizeof(path), "%s\\depth_depth.ppm", outDir); SavePpm(rd.lastOut, path);
    snprintf(path, sizeof(path), "%s\\depth_input.ppm", outDir); SavePpm(q.in[0][q.frames - 1], path);
    ClearAll(g);
    SafeRelease(views[0]); SafeRelease(views[1]); SafeRelease(app);
    tgt.Release();
    g_depthScene = false;
}
