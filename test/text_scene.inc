// Signs with text, for the end-to-end test of the app's translation (tools/ab/translate.sh):
// VRUPSCALE_TEST_SERVE=<seconds> with VRUPSCALE_TEST_SERVE_TEXT=1 shows them like a running
// compositor, each eye in a texture of its own, placed in the two eyes as signs at their distances
// would be for the eyes test/stub/openvr_stub.c reports (so the app can tell the distances).
// Included by fake_compositor.cpp. Windows only: the text is drawn with GDI. Every frame both eyes
// are also drawn into a window, as SteamVR's VR View shows them (DrawWindow): nothing tells which
// eye such a draw shows, and no picture for the app may come of it.
//
// Five phases, each starting at a time in seconds (VRUPSCALE_TEST_TEXT_TIMES="t1 t2 t3 t4", default
// "12 18 23 29"): two signs; the second sign reads something else; no signs; the signs of the second
// phase again; and from t4, with those signs still up, Ctrl+F11 has been "pressed" (through the DLL's
// test export), which switches the translation off.
//
// VRUPSCALE_TEST_TEXT_SCENE=unsteady shows three other signs through the same phases (there, gone
// from t2, back from t3), each read differently from one capture to the next, as signs are in a
// headset; the app must ask for each text once all the same:
//   - one whose writing changes every 0.45 s: by a letter before t1; from t1 between that and a
//     reading five letters off, and 515 pixels further down in the picture (as when the user walks
//     with the stick: the world moves, the head's pose doesn't); after t3 it starts five letters off;
//   - a counter that goes up every 1.3 s;
//   - one that moves, every 0.7 s, between lying inside the part the app is handed and reaching up
//     to 200 pixels over its right edge, where its end is cut off;
//   - one whose writing is too faint to read for 1.4 s in every 4.2, and there all the while (as
//     Windows' recogniser returns nothing for a short word in many of the pictures of it): its
//     label must stay.
//
// VRUPSCALE_TEST_TEXT_SCENE=turning shows two signs that stand still in the world while the head
// swings to and fro, as the stub's head does (STUB_SWING "degrees ms", STUB_FRAME_MS, STUB_HEAD: by
// the clock, so this program and the stub agree on the head's pose at any moment). The "game" draws
// a frame every STUB_FRAME_MS, with the head's pose at that frame's start, into one of two textures
// per eye in turn (a swap chain); the "compositor" shows the newest about 80 times a second. The app
// must place its labels with the pose each captured frame was drawn with: then they stand still.
// The signs stay through the first four phases; from t4 Ctrl+F11 as above.
//
// VRUPSCALE_TEST_TEXT_ALPHA=1 (the first scene only) writes depth into the pictures' alpha, as an
// avatar's shader does for [temporal] depth=alpha (alpha = 0.25 / metres: the signs' own, the wall
// 5 m away), and takes the two eyes' word away: the first sign is missing from the right eye's
// picture, and the others sit in it where signs twice as far away would. The app must take the
// signs' distances from the alpha.
//
// The compositor's own record of each frame (VRUPSCALE_TEST_TEXT_CB=map, the default; update, offset, copy, ring, hidden:
// how the buffers are written, as temporal_tests.inc's CompBind says (hidden: the table of frames copied from a buffer
// the DLL doesn't see written, as in the headset; the DLL reads the captures' poses back from the GPU); 0: none): SteamVR's distortion
// shader's constant buffers are bound at the eye draws, holding the pose the frame shown was "rendered"
// with: the stub's head (STUB_HEAD, and its swing in the turning scene) and eyes. The DLL reads them at
// the draw a picture is taken at, and the app places that picture's texts with the pose.
// VRUPSCALE_TEST_TEXT_CB_LATE=1 (the turning scene): the buffers hold the frame before's, as a reader
// a frame off would have it; the app must find that out and leave them aside. STUB_RAW="x y z yaw"
// (the raw tracking space against the standing one, as the stub has it): the buffers' poses are in
// the raw space, and the app must bring them to the standing one.

struct TextSign {
    const wchar_t *text;
    int cx, cy;          // its centre in the left eye's picture (of kTextW x kTextH)
    float depth;         // metres
    int fontPx;
    COLORREF bg, ink;
};
static const int kTextW = 1400, kTextH = 1400;
// the stub's eyes (ProjectionRaw, EyeToHead)
static const float kTextL[2] = { -1.3f, -1.1f }, kTextR[2] = { 1.1f, 1.3f }, kTextEyeX[2] = { -0.032f, 0.032f };
static const float kTextTop = 1.2f, kTextBottom = -1.25f;   // the tangents at the picture's top and bottom edge

static const TextSign kSignWelcome = { L"Welcome to the quiet world", 620, 480, 2.0f, 34, RGB(28, 60, 110), RGB(240, 236, 228) };
static const TextSign kSignFeed = { L"Please do not feed\nthe sleeping avatars", 800, 860, 4.0f, 30, RGB(236, 232, 220), RGB(40, 36, 32) };
static const TextSign kSignExit = { L"Exit this way", 800, 860, 4.0f, 40, RGB(140, 30, 30), RGB(250, 250, 250) };

// The unsteady scene's signs.
static const wchar_t *const kShimmerText[4] = { L"Mind the gap between the worlds", L"Mind the gap between the words",
                                                L"Mind the gaps between the worlds", L"Mind a gap between two worlds" };
static const wchar_t kSlideText[] = L"Lanterns light the way home";
static const wchar_t kFaintText[] = L"Quiet hours begin at dusk";
static const int kSlideFont = 32;
static const float kSlideOver[6] = { -70, 60, 130, 200, 130, 60 };   // its writing's right end, from the part's right edge

static int TextWidth(const wchar_t *text, int fontPx)
{
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = CreateFontW(-fontPx, 0, 0, 0, 500, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, font);
    RECT r = { 0, 0, 1200, 0 };
    DrawTextW(dc, text, -1, &r, DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(font);
    DeleteDC(dc);
    return r.right - r.left;
}

// The right edge, in the left eye's picture, of the part the DLL hands the app: captureSize of the
// upscaled picture's pixels around straight ahead (the run's settings are in VRUPSCALE_TEST_SERVE_SET).
static float TextCaptureEdge()
{
    const char *set = EnvStr("VRUPSCALE_TEST_SERVE_SET");
    const char *f = strstr(set, "upscaleFactor="), *s = strstr(set, "captureSize=");
    const float factor = f ? (float)atof(f + 14) : 1.0f, size = s ? (float)atof(s + 12) : 1536.0f;
    const float ahead = -kTextL[0] / (kTextR[0] - kTextL[0]) * kTextW;
    return std::min((float)kTextW, ahead + 0.5f * size / std::max(0.5f, factor));
}

// Where a point of the left eye's picture at that depth is in the right eye's (the same row).
static float TextRightX(float leftX, float depth)
{
    const float t = kTextL[0] + leftX / kTextW * (kTextR[0] - kTextL[0]);
    const float x = kTextEyeX[0] + t * depth;                 // in the head
    const float tr = (x - kTextEyeX[1]) / depth;
    return (tr - kTextL[1]) / (kTextR[1] - kTextL[1]) * kTextW;
}

// A sign that stands where `s` is with the head straight (its centre in the left eye's picture, its
// depth), as an eye sees it with the head turned `yaw` radians to the left: its centre in that eye's picture.
static TextSign TextSignTurned(const TextSign &s, float yaw, int eye)
{
    const float tx = kTextL[0] + (float)s.cx / kTextW * (kTextR[0] - kTextL[0]), ty = kTextTop - (float)s.cy / kTextH * (kTextTop - kTextBottom);
    const float x0 = kTextEyeX[0] + tx * s.depth, y0 = ty * s.depth, z0 = -s.depth;   // in the head, straight
    const float c = cosf(yaw), sn = sinf(yaw);
    const float x = c * x0 - sn * z0, z = sn * x0 + c * z0;                            // in the head, turned
    TextSign t = s;
    t.cx = (int)lroundf(((x - kTextEyeX[eye]) / -z - kTextL[eye]) / (kTextR[eye] - kTextL[eye]) * kTextW);
    t.cy = (int)lroundf((kTextTop - y0 / -z) / (kTextTop - kTextBottom) * kTextH);
    return t;
}

// The compositor's record of the frame an eye's draw shows (temporal_tests.inc, g_compEye): the eye of the
// stub's head, turned `swing` degrees to the left on top of STUB_HEAD's, in the raw tracking space if
// STUB_RAW names one (else the standing one).
static void TextCompEye(int eye, float swing, uint32_t frameId)
{
    float x = 0, y = 1.6f, z = 0, yaw = 0, rx = 0, ry = 0, rz = 0, ryaw = 0;
    sscanf(EnvStr("STUB_HEAD"), "%f %f %f %f", &x, &y, &z, &yaw);
    const bool raw = sscanf(EnvStr("STUB_RAW"), "%f %f %f %f", &rx, &ry, &rz, &ryaw) == 4;
    const double a = (double)(yaw + swing) * 0.01745329252, c = cos(a), s = sin(a);
    double p[3] = { x + c * kTextEyeX[eye], y, z - s * kTextEyeX[eye] };   // the head's {c 0 s x; 0 1 0 y; -s 0 c z}, the eye at (+-0.032, 0, 0) in it
    double turn = a;
    if (raw) {   // raw from standing: the same kind of matrix
        const double b = (double)ryaw * 0.01745329252, cb = cos(b), sb = sin(b);
        const double q[3] = { cb * p[0] + sb * p[2] + rx, p[1] + ry, -sb * p[0] + cb * p[2] + rz };
        memcpy(p, q, sizeof(p));
        turn = a + b;
    }
    const double ct = cos(turn), st = sin(turn);
    const double Rm[9] = { ct, 0, st, 0, 1, 0, -st, 0, ct };
    CompEye &ce = g_compEye[eye];
    ce.valid = true;
    ce.frameId = frameId;
    memcpy(ce.R, Rm, sizeof(ce.R));
    memcpy(ce.Rc, Rm, sizeof(ce.Rc));
    memcpy(ce.p, p, sizeof(ce.p));
    memcpy(ce.pc, p, sizeof(ce.pc));
    ce.proj[0] = kTextL[eye]; ce.proj[1] = kTextR[eye];
    ce.proj[2] = kTextBottom; ce.proj[3] = kTextTop;   // (raw "top" is the tangent at the bottom edge, as the stub reports it)
}

// One eye's picture: a dark wall with the signs. 32-bit rows from the top, as R8G8B8A8. asGiven: each
// sign's centre is this eye's (else the left eye's, and the right eye's follows from the depth).
// depthAlpha: depth in the alpha, and a right eye's picture that misleads (VRUPSCALE_TEST_TEXT_ALPHA).
static std::vector<uint32_t> DrawTextScene(const TextSign *const *signs, int n, int eye, bool asGiven = false, bool depthAlpha = false)
{
    std::vector<RECT> boxes;
    std::vector<uint32_t> alphas;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kTextW;
    bi.bmiHeader.biHeight = -kTextH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(dc, bmp);
    RECT all = { 0, 0, kTextW, kTextH };
    HBRUSH wall = CreateSolidBrush(RGB(58, 62, 70));
    FillRect(dc, &all, wall);
    DeleteObject(wall);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < n; ++i) {
        const TextSign &s = *signs[i];
        if (depthAlpha && eye == 1 && i == 0) continue;   // (the right eye doesn't see the first sign)
        const int cx = eye == 0 || asGiven ? s.cx : (int)lroundf(TextRightX((float)s.cx, depthAlpha ? 2.0f * s.depth : s.depth));
        HFONT font = CreateFontW(-s.fontPx, 0, 0, 0, 500, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, font);
        RECT r = { 0, 0, 1200, 0 };
        DrawTextW(dc, s.text, -1, &r, DT_CALCRECT | DT_CENTER | DT_NOPREFIX);
        const int w = r.right - r.left, h = r.bottom - r.top, pad = s.fontPx;
        RECT box = { cx - w / 2 - pad, s.cy - h / 2 - pad / 2, cx + (w + 1) / 2 + pad, s.cy + (h + 1) / 2 + pad / 2 };
        HBRUSH bg = CreateSolidBrush(s.bg);
        FillRect(dc, &box, bg);
        DeleteObject(bg);
        boxes.push_back(box);
        alphas.push_back((uint32_t)lroundf(0.25f / s.depth * 255.0f));
        RECT tr = { cx - w / 2, s.cy - h / 2, cx + (w + 1) / 2, s.cy + (h + 1) / 2 };
        SetTextColor(dc, s.ink);
        DrawTextW(dc, s.text, -1, &tr, DT_CENTER | DT_NOPREFIX);
        SelectObject(dc, oldFont);
        DeleteObject(font);
    }
    GdiFlush();
    std::vector<uint32_t> px((size_t)kTextW * kTextH);
    const uint32_t *p = (const uint32_t *)bits;
    for (size_t i = 0; i < px.size(); ++i) px[i] = 0xff000000u | ((p[i] & 0xffu) << 16) | (p[i] & 0xff00u) | ((p[i] >> 16) & 0xffu);   // BGRA -> RGBA
    if (depthAlpha) {
        for (uint32_t &v : px) v = (v & 0xffffffu) | (13u << 24);   // the wall: 0.25 / 5 m
        for (size_t k = 0; k < boxes.size(); ++k)
            for (int y = std::max(0L, boxes[k].top); y < std::min((LONG)kTextH, boxes[k].bottom); ++y)
                for (int x = std::max(0L, boxes[k].left); x < std::min((LONG)kTextW, boxes[k].right); ++x)
                    px[(size_t)y * kTextW + x] = (px[(size_t)y * kTextW + x] & 0xffffffu) | (alphas[k] << 24);
    }
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
    return px;
}

static void ServeText(Gfx &g, int seconds, bool sharedOk)
{
    int at[4] = { 12, 18, 23, 29 };
    if (EnvStr("VRUPSCALE_TEST_TEXT_TIMES")[0]) sscanf(EnvStr("VRUPSCALE_TEST_TEXT_TIMES"), "%d %d %d %d", &at[0], &at[1], &at[2], &at[3]);
    typedef void (*PFN_Hotkey)(int);
    HMODULE dxgiMod = GetModuleHandleA("dxgi.dll");
    PFN_Hotkey hotkey = dxgiMod ? (PFN_Hotkey)GetProcAddress(dxgiMod, "VrUpscaleDebugHotkey") : nullptr;
    ID3D11Texture2D *tex[4] = {};              // [0], [1]: the eyes; [2], [3]: their second textures (the turning scene's)
    ID3D11ShaderResourceView *view[4] = {};
    const bool unsteady = !strcmp(EnvStr("VRUPSCALE_TEST_TEXT_SCENE"), "unsteady");
    const bool turning = !strcmp(EnvStr("VRUPSCALE_TEST_TEXT_SCENE"), "turning");
    for (int e = 0; e < (turning ? 4 : 2); ++e) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kTextW; td.Height = kTextH; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = sharedOk ? D3D11_RESOURCE_MISC_SHARED : 0;
        g.dev->CreateTexture2D(&td, nullptr, &tex[e]);
        view[e] = MakeView(g, tex[e], DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, -1);
    }
    EyeTarget tgt;
    EnsureEyeTarget(g, tgt, kTextW, kTextH);
    ViewWindow win;
    const bool depthAlpha = EnvStr("VRUPSCALE_TEST_TEXT_ALPHA")[0] == '1' && !unsteady && !turning;
    const bool vrView = EnvStr("VRUPSCALE_TEST_TEXT_VRVIEW")[0] != '0';   // (0: without the VR View's draws)
    // the compositor's own record of each frame, in its distortion shader's constant buffers at the eye draws
    const std::string cbm = EnvStr("VRUPSCALE_TEST_TEXT_CB");
    const int cbMode = cbm == "0" || cbm == "none" ? 0 : (cbm == "update" ? 2 : (cbm == "offset" ? 3 : (cbm == "copy" ? 4 :
                       (cbm == "ring" ? 5 : (cbm == "hidden" ? 6 : 1)))));
    if (cbMode == 6) LoadDebugExports();   // ("hidden": the DLL's hook that keeps the harness's write of the table from it)
    const bool cbLate = cbMode && EnvStr("VRUPSCALE_TEST_TEXT_CB_LATE")[0] == '1';
    const bool cbOk = cbMode && CompInit(g, cbMode);
    uint32_t cbFrame = 1000;
    float cbSwing[2] = { 0, 0 };   // the head's swing in the newest game frame, and in the one before
    float swing = 0, swingMs = 0;
    if (turning) sscanf(EnvStr("STUB_SWING"), "%f %f", &swing, &swingMs);
    const DWORD frameMs = (DWORD)std::max(5, EnvStr("STUB_FRAME_MS")[0] ? atoi(EnvStr("STUB_FRAME_MS")) : 45);
    DWORD game = 0;
    int cur = 0;   // which of the eyes' two textures the newest game frame is in
    const float slideW = unsteady ? (float)TextWidth(kSlideText, kSlideFont) : 0.0f;
    const float edge = TextCaptureEdge();
    printf("serving text for %d s (phases from %d, %d, %d and %d s)%s%s%s%s\n", seconds, at[0], at[1], at[2], at[3],
           unsteady ? ", the unsteady scene" : (turning ? ", the turning scene" : (depthAlpha ? ", depth in the alpha" : "")),
           !cbMode ? "" : (!cbOk ? ", the compositor's records: buffers not made" :
                           (cbMode == 1 ? ", the compositor's records: map" : (cbMode == 2 ? ", the compositor's records: update" :
                           (cbMode == 3 ? ", the compositor's records: offset" : (cbMode == 4 ? ", the compositor's records: copy" :
                           (cbMode == 5 ? ", the compositor's records: ring" : ", the compositor's records: hidden (the table read on the GPU)")))))),
           cbLate ? ", a frame off" : "", cbOk && EnvStr("STUB_RAW")[0] ? ", in the raw space" : "");
    fflush(stdout);
    const DWORD start = GetTickCount();
    int shown = -1, drawn = -1;
    uint32_t serial = 0;
    while ((int)(GetTickCount() - start) < seconds * 1000) {
        const int ms = (int)(GetTickCount() - start), age = ms / 1000;
        int phase = 0;
        while (phase < 4 && age >= at[phase]) ++phase;
        if (unsteady) {
            // which reading, which number, how far over the edge: each from the time alone
            const int sinceBack = ms - at[2] * 1000;
            const int flip = ms / 450 % 2;
            const int reading = phase == 0 ? flip : (phase == 1 ? (flip ? 3 : 1) : (sinceBack < 1500 || flip ? 3 : 2));
            const int count = 2040 + 2 * (ms / 1300 % 28);   // (no 1 in it: the recogniser takes one for an l now and then)
            const int step = ms / 700 % 6;
            const bool faint = ms % 4200 >= 2800;
            const int state = (faint ? 1 : 0) + 2 * (phase + 8 * (reading + 4 * (step + 6 * (ms / 1300 % 28))));
            if (state != drawn) {
                drawn = state;
                wchar_t number[64];
                swprintf(number, 64, L"Visitors today %d", count);
                const TextSign shimmer = { kShimmerText[reading], 760, phase == 0 ? 470 : 985, 2.5f, 32, RGB(32, 84, 60), RGB(236, 240, 228) };
                const TextSign counter = { number, 760, 640, 3.0f, 34, RGB(230, 226, 214), RGB(36, 36, 40) };
                const TextSign slide = { kSlideText, (int)lroundf(edge + kSlideOver[step] - 0.5f * slideW), 830, 3.5f, kSlideFont, RGB(96, 40, 110),
                                         RGB(245, 240, 250) };
                const TextSign quiet = { kFaintText, 760, 735, 3.0f, 32, RGB(52, 56, 96), faint ? RGB(64, 68, 108) : RGB(238, 236, 226) };
                const TextSign *signs[4] = { &shimmer, &counter, &slide, &quiet };
                for (int e = 0; e < 2; ++e) {
                    const std::vector<uint32_t> px = DrawTextScene(signs, phase == 2 ? 0 : 4, e);
                    g.ctx->UpdateSubresource(tex[e], 0, nullptr, px.data(), kTextW * 4, 0);
                }
            }
        }
        if (turning && GetTickCount() / frameMs != game) {   // the game's next frame: the head as it is at its start
            game = GetTickCount() / frameMs;
            cur ^= 1;
            const float yaw = swingMs > 0 ? swing * 0.01745329252f * (float)sin((double)game * frameMs * 6.283185307179586 / swingMs) : 0.0f;
            cbSwing[1] = cbSwing[0];
            cbSwing[0] = yaw * 57.29577951f;
            ++cbFrame;
            for (int e = 0; e < 2; ++e) {
                const TextSign a = TextSignTurned(kSignWelcome, yaw, e), b = TextSignTurned(kSignExit, yaw, e);
                const TextSign *signs[2] = { &a, &b };
                std::vector<uint32_t> px = DrawTextScene(signs, 2, e, true);
                // Two opposite corners that change with every game frame. The upscaler tells a new frame by a sparse
                // sample of the picture, which signs that have moved a few pixels on a plain wall need not change;
                // and it takes the part of a texture that changes for the picture a game renders into a larger
                // texture, which one corner and the signs would make 904 x 910 of this one.
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x)
                        px[(size_t)y * kTextW + x] = px[(size_t)(kTextH - 1 - y) * kTextW + (kTextW - 1 - x)] =
                            0xff000000u | (60u << 16) | ((64u + ((serial >> 7) & 31u)) << 8) | (64u + (serial & 31u));
                ++serial;
                g.ctx->UpdateSubresource(tex[e + 2 * cur], 0, nullptr, px.data(), kTextW * 4, 0);
            }
        }
        if (phase != shown) {
            shown = phase;
            const TextSign *first[2] = { &kSignWelcome, &kSignFeed }, *second[2] = { &kSignWelcome, &kSignExit };
            for (int e = 0; e < 2 && !unsteady && !turning; ++e) {
                const std::vector<uint32_t> px = DrawTextScene(phase == 0 ? first : second, phase == 2 ? 0 : 2, e, false, depthAlpha);
                g.ctx->UpdateSubresource(tex[e], 0, nullptr, px.data(), kTextW * 4, 0);
            }
            if (phase == 4 && hotkey) hotkey(10);   // Ctrl+F11
            printf("phase %d at %lu\n", phase, (unsigned long)GetTickCount());
            fflush(stdout);
        }
        for (UINT e = 0; e < 2 && !turning; ++e) {   // a corner that changes: every frame is a new one
            uint32_t px[256];
            for (auto &p : px) p = (depthAlpha ? 13u << 24 : 0xff000000u) | (60u << 16) | ((64u + ((serial >> 7) & 31u)) << 8) | (64u + (serial & 31u));
            ++serial;
            const D3D11_BOX box = { 0, 0, 0, 16, 16, 1 };
            g.ctx->UpdateSubresource(tex[e], 0, &box, px, 64, 0);
        }
        if (vrView) {
            DrawWindow(g, win, view[1 + 2 * cur]);   // SteamVR's VR View, both eyes over one another: the right eye's texture first
            DrawWindow(g, win, view[0 + 2 * cur]);
        }
        if (cbOk) {   // the record of the frame these draws show (every pass shows a new frame but in the turning scene)
            if (!turning) ++cbFrame;
            for (int e = 0; e < 2; ++e) TextCompEye(e, cbSwing[cbLate ? 1 : 0], cbFrame - (cbLate ? 1u : 0u));
        }
        DrawEye(g, tgt, view[0 + 2 * cur], 0, nullptr, false);
        DrawEye(g, tgt, view[1 + 2 * cur], 1, nullptr, false);
        g.ctx->Flush();
        Sleep(12);
    }
    ClearAll(g);
    for (int e = 0; e < 4; ++e) { SafeRelease(view[e]); SafeRelease(tex[e]); }
    win.Release();
    tgt.Release();
    CompRelease();
    g_compEye[0].valid = g_compEye[1].valid = false;
    printf("served\n");
}
