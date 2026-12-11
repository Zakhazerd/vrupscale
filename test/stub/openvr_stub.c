// Stand-in for openvr_api.dll (self-test of the app's VRChat-resolution, start-with-SteamVR and
// dashboard features): records the calls vrupscale.exe makes. Env: STUB_LOG (file), STUB_INIT_ERR (VR_InitInternal2's error),
// STUB_VALUE (the value SteamVR "has"; absent = not set), STUB_VALUE_FILE (a value changed meanwhile).
// Build: gcc -O1 -shared -o openvr_api.dll test/stub/openvr_stub.c -static-libgcc
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

static int Env(const char *n, int def);
static void Log(const char *fmt, ...)   // STUB_LOG_TIME=1: each line starts with GetTickCount
{
    char path[512];
    if (!GetEnvironmentVariableA("STUB_LOG", path, sizeof(path))) return;
    FILE *f = fopen(path, "ab");
    if (!f) return;
    if (Env("STUB_LOG_TIME", 0)) fprintf(f, "%lu ", (unsigned long)GetTickCount());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}
static int Env(const char *n, int def)
{
    char b[64];
    return GetEnvironmentVariableA(n, b, sizeof(b)) ? atoi(b) : def;
}
static int g_init = 0, g_has = -1, g_value = 0;

static const char *__stdcall ErrName(int e) { return e == 2 ? "VRSettingsError_WriteFailed" : "VRSettingsError_?"; }
static void __stdcall SetInt32(const char *sec, const char *key, int32_t v, int *err)
{
    Log("SetInt32 %s %s %d", sec, key, v);
    int fail = Env("STUB_SET_ERR", 0);
    if (err) *err = fail;
    if (!fail) { g_has = 1; g_value = v; }
}
static int32_t __stdcall GetInt32(const char *sec, const char *key, int *err)
{
    if (g_has < 0) { g_has = Env("STUB_VALUE", -1) >= 0; g_value = Env("STUB_VALUE", 0); }
    {   // STUB_VALUE_FILE: the value the user sets meanwhile (a number in that file), if it exists
        char path[512];
        if (GetEnvironmentVariableA("STUB_VALUE_FILE", path, sizeof(path))) {
            FILE *f = fopen(path, "rb");
            int v;
            if (f) {
                if (fscanf(f, "%d", &v) == 1) { g_has = 1; g_value = v; }
                fclose(f);
            }
        }
    }
    Log("GetInt32 %s %s -> %s %d", sec, key, g_has ? "value" : "unset", g_value);
    if (err) *err = g_has ? 0 : 5;
    return g_has ? g_value : 0;
}
static void __stdcall RemoveKey(const char *sec, const char *key, int *err)
{
    Log("RemoveKeyInSection %s %s", sec, key);
    if (err) *err = 0;
    g_has = 0;
}
// SteamVR's global resolution ("steamvr" section): STUB_SCALE (default 1.0), STUB_MANUAL (default 1)
static int g_globInit = 0, g_manual = 1;
static float g_scale = 1.0f;
static void GlobInit(void)
{
    char b[64];
    if (g_globInit) return;
    g_globInit = 1;
    if (GetEnvironmentVariableA("STUB_SCALE", b, sizeof(b))) g_scale = (float)atof(b);
    g_manual = Env("STUB_MANUAL", 1);
}
static void __stdcall SetBool(const char *sec, const char *key, bool v, int *err)
{
    GlobInit();
    Log("SetBool %s %s %d", sec, key, (int)v);
    if (!strcmp(key, "supersampleManualOverride")) g_manual = v;
    if (err) *err = 0;
}
static bool __stdcall GetBool(const char *sec, const char *key, int *err)
{
    GlobInit();
    Log("GetBool %s %s -> %d", sec, key, g_manual);
    if (err) *err = 0;
    return g_manual != 0;
}
static void __stdcall SetFloat(const char *sec, const char *key, float v, int *err)
{
    GlobInit();
    Log("SetFloat %s %s %.4f", sec, key, v);
    if (!strcmp(key, "supersampleScale")) g_scale = v;
    if (err) *err = 0;
}
static float __stdcall GetFloat(const char *sec, const char *key, int *err)
{
    GlobInit();
    Log("GetFloat %s %s -> %.4f", sec, key, g_scale);
    if (err) *err = 0;
    return g_scale;
}
static void *g_table[11] = { (void *)ErrName, (void *)SetBool, (void *)SetInt32, (void *)SetFloat, 0, (void *)GetBool, (void *)GetInt32,
                             (void *)GetFloat, 0, 0, (void *)RemoveKey };
static void __stdcall ProjectionRaw(int eye, float *l, float *r, float *t, float *b)
{
    Log("GetProjectionRaw eye %d", eye);
    *l = eye ? -1.1f : -1.3f; *r = eye ? 1.3f : 1.1f; *t = -1.25f; *b = 1.2f;
}
// IVRSystem_026's events: STUB_QUIT_FILE, once it exists, delivers one VREvent_Quit (700) for
// STUB_QUIT_PID (default: the calling process).
static int g_quitSent = 0;
static bool __stdcall PollNextEvent(void *ev, uint32_t size)
{
    char path[512];
    if (size != 64) Log("PollNextEvent with size %u", size);
    if (g_quitSent || !GetEnvironmentVariableA("STUB_QUIT_FILE", path, sizeof(path)) || GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return false;
    g_quitSent = 1;
    memset(ev, 0, size);
    uint32_t type = 700, pid = (uint32_t)Env("STUB_QUIT_PID", (int)GetCurrentProcessId());
    memcpy(ev, &type, 4);
    memcpy((char *)ev + 16, &pid, 4);
    Log("PollNextEvent -> VREvent_Quit pid %s", pid == GetCurrentProcessId() ? "self" : "other");
    return true;
}
static void __stdcall AcknowledgeQuit(void) { Log("AcknowledgeQuit_Exiting"); }
// IVRSystem_026's eye-tracked foveation centre (slot 35, OpenVR SDK 2.15.6): STUB_FOVEATION ("x y", each eye's NDC; absent:
// no eye tracker, false), circling 0.05 round it once in 2 s. The headset's properties (slots 22 and 28): STUB_EYEGAZE=1
// claims Prop_SupportsXrEyeGazeInteraction_Bool. Each logged once.
static bool __stdcall FoveationCenter(float *left, float *right)
{
    static int logged = 0;
    char v[64];
    float x = 0, y = 0;
    const int has = GetEnvironmentVariableA("STUB_FOVEATION", v, sizeof(v)) > 0 && sscanf(v, "%f %f", &x, &y) == 2;
    if (!logged++) Log("GetEyeTrackedFoveationCenter -> %s", has ? "true" : "false");
    if (!has) return false;
    const float a = (float)(GetTickCount() % 2000) / 2000.0f * 6.2831853f;
    left[0] = right[0] = x + 0.05f * cosf(a);
    left[1] = right[1] = y + 0.05f * sinf(a);
    return true;
}
static bool __stdcall BoolProp(uint32_t device, int prop, int *err)
{
    Log("GetBoolTrackedDeviceProperty %u %d", device, prop);
    if (err) *err = 0;
    return prop == 6009 && Env("STUB_EYEGAZE", 0);
}
static uint32_t __stdcall StringProp(uint32_t device, int prop, char *buf, uint32_t size, int *err)
{
    const char *v = prop == 1000 ? "stub" : prop == 1001 ? "Stub Headset" : prop == 1005 ? "Stub" : prop == 1031 ? "1.0" : "";
    const uint32_t n = (uint32_t)strlen(v) + 1;
    Log("GetStringTrackedDeviceProperty %u %d", device, prop);
    if (err) *err = 0;
    if (buf && size >= n) memcpy(buf, v, n);
    return n;
}
// The eyes and the head, for the app's translation labels: the eyes 64 mm apart; the head at
// STUB_HEAD ("x y z yaw": metres and degrees turned to the left; default 0 1.6 0 0), standing space.
// STUB_SWING ("degrees ms") swings it that far to each side, once to and fro in that time, by the
// clock (GetTickCount), so that a scene drawn by another program can swing with it (test/text_scene.inc).
// STUB_RAW ("x y z yaw"): the raw tracking space is another than the standing one: a pose in it is that
// matrix (as the head's) times the pose in the standing space. Without it the two are one.
typedef struct { float m[3][4]; } Mat34;
typedef struct { Mat34 m; float v[3], w[3]; int result; bool valid, connected; } Pose;
// The head at a time (ms of GetTickCount); turn: degrees a second on top (GetFrameTiming's STUB_TURN).
// rate: how fast it turns then, radians a second.
static Mat34 HeadAt(double ms, double turn, float *rate)
{
    char b[128];
    float x = 0, y = 1.6f, z = 0, yaw = 0, swing = 0, period = 0;
    if (GetEnvironmentVariableA("STUB_HEAD", b, sizeof(b))) sscanf(b, "%f %f %f %f", &x, &y, &z, &yaw);
    if (GetEnvironmentVariableA("STUB_SWING", b, sizeof(b))) sscanf(b, "%f %f", &swing, &period);
    double a = yaw + fmod(turn * ms / 1000.0, 360.0), w = turn;
    if (period > 0) {
        a += swing * sin(ms * 6.283185307179586 / period);
        w += swing * 6283.185307179586 / period * cos(ms * 6.283185307179586 / period);
    }
    if (rate) *rate = (float)(w * 0.01745329252);
    const float c = (float)cos(a * 0.01745329252), s = (float)sin(a * 0.01745329252);
    Mat34 m = { { { c, 0, s, x }, { 0, 1, 0, y }, { -s, 0, c, z } } };
    return m;
}
static Mat34 __stdcall EyeToHead(int eye)
{
    Mat34 m = { { { 1, 0, 0, eye ? 0.032f : -0.032f }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } } };
    Log("GetEyeToHeadTransform eye %d", eye);
    return m;
}
static int g_poses = 0;
static void __stdcall DevicePoses(int origin, float seconds, Pose *poses, uint32_t count)
{
    if (g_poses++ < 3) Log("GetDeviceToAbsoluteTrackingPose origin %d seconds %.3f count %u", origin, seconds, count);
    if (!count) return;
    memset(poses, 0, sizeof(Pose) * count);
    poses[0].m = HeadAt((double)GetTickCount() + 1000.0 * seconds, 0, &poses[0].w[1]);
    char b[128];
    float rx, ry, rz, ryaw;
    if (origin == 2 && GetEnvironmentVariableA("STUB_RAW", b, sizeof(b)) && sscanf(b, "%f %f %f %f", &rx, &ry, &rz, &ryaw) == 4) {
        const float c = (float)cos(ryaw * 0.01745329252), s = (float)sin(ryaw * 0.01745329252);
        const Mat34 h = poses[0].m, r = { { { c, 0, s, rx }, { 0, 1, 0, ry }, { -s, 0, c, rz } } };
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j)
                poses[0].m.m[i][j] = r.m[i][0] * h.m[0][j] + r.m[i][1] * h.m[1][j] + r.m[i][2] * h.m[2][j] + (j == 3 ? r.m[i][3] : 0);
    }
    poses[0].result = 200;   // TrackingResult_Running_OK
    poses[0].valid = poses[0].connected = true;
}
static void *g_system[48] = { 0, 0, (void *)ProjectionRaw };

// IVRCompositor_029's frame timing, for the app's head poses (app/poses.cpp) and its translation labels: the pose the
// game rendered a frame with (the newest, or the one framesAgo before it), a game frame every STUB_FRAME_MS (default
// 45) by the clock, the head as above and turning STUB_TURN degrees a second to the left on top (default 30);
// SteamVR's frame index counts 11 ms frames. STUB_RECORDS_LATE=1: a frame's record comes when the next frame starts.
typedef struct {
    uint32_t size, frameIndex, presents, misPresented, dropped, reprojection;
    double systemSeconds;
    float ms[16];
    Pose hmd;
    uint32_t vsyncsReady, vsyncsToFirstView;
    float transferMs;
} FrameTiming;
static int g_timings = 0;
static bool __stdcall GetFrameTiming(FrameTiming *t, uint32_t framesAgo)
{
    if (!t || t->size != sizeof(FrameTiming)) {
        Log("GetFrameTiming: size %u, not %u", t ? t->size : 0, (unsigned)sizeof(FrameTiming));
        return false;
    }
    const int frameMs = Env("STUB_FRAME_MS", 45), turn = Env("STUB_TURN", 30);
    const DWORD now = GetTickCount(), game = now / (DWORD)frameMs - framesAgo - (DWORD)Env("STUB_RECORDS_LATE", 0);
    memset(t, 0, sizeof(*t));
    t->size = sizeof(*t);
    t->frameIndex = (uint32_t)((double)game * frameMs / 11.0);
    t->presents = 1;
    t->hmd.m = HeadAt((double)game * frameMs, turn, NULL);
    t->hmd.result = 200;
    t->hmd.valid = t->hmd.connected = true;
    if (g_timings++ < 3) Log("GetFrameTiming ago %u -> frame %u, game frame %lu", framesAgo, t->frameIndex, (unsigned long)game);
    return true;
}
static void *g_compositor[53];

// IVRApplications_008: one application (the app's), state in STUB_APP_FILE ("installed auto binary")
// so it lasts between runs; STUB_APP_FILE missing = not installed.
static char g_appBin[1024];
static int g_appInstalled = 0, g_appAuto = 0, g_appLoaded = 0;
static void AppLoad(void)
{
    char path[512];
    if (g_appLoaded) return;
    g_appLoaded = 1;
    if (!GetEnvironmentVariableA("STUB_APP_FILE", path, sizeof(path))) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fscanf(f, "%d %d ", &g_appInstalled, &g_appAuto) == 2 && fgets(g_appBin, sizeof(g_appBin), f)) {
        size_t n = strlen(g_appBin);
        while (n && (g_appBin[n - 1] == '\n' || g_appBin[n - 1] == '\r')) g_appBin[--n] = 0;
    }
    fclose(f);
}
static void AppSave(void)
{
    char path[512];
    if (!GetEnvironmentVariableA("STUB_APP_FILE", path, sizeof(path))) return;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "%d %d %s\n", g_appInstalled, g_appAuto, g_appBin);
    fclose(f);
}
static int __stdcall AddManifest(const char *path, bool temporary)
{
    AppLoad();
    char key[128] = "", bin[1024] = "";
    FILE *f = fopen(path, "rb");
    if (f) {   // log the manifest's key, binary and arguments
        char text[8192];
        size_t n = fread(text, 1, sizeof(text) - 1, f);
        text[n] = 0;
        fclose(f);
        const char *k = strstr(text, "\"app_key\" : \""), *b = strstr(text, "\"binary_path_windows\" : \"");
        if (k) sscanf(k + 13, "%127[^\"]", key);
        if (b) sscanf(b + 25, "%1023[^\"]", bin);
        Log("AddApplicationManifest %s temporary=%d key=%s binary=%s args=%s", path, (int)temporary, key, bin,
            strstr(text, "\"arguments\" : \"--from-steamvr\"") ? "--from-steamvr" : "?");
    } else {
        Log("AddApplicationManifest %s (unreadable)", path);
        return 101;
    }
    // binary: relative to the manifest's folder, or absolute (unescape the JSON's backslashes)
    char abs[1024] = "", plain[1024];
    size_t j = 0;
    for (size_t i = 0; bin[i] && j + 1 < sizeof(plain); ++i) {
        if (bin[i] == '\\' && bin[i + 1]) ++i;
        plain[j++] = bin[i];
    }
    plain[j] = 0;
    if (plain[1] == ':') snprintf(abs, sizeof(abs), "%s", plain);
    else {
        snprintf(abs, sizeof(abs), "%s", path);
        char *slash = strrchr(abs, '\\');
        if (slash) snprintf(slash + 1, sizeof(abs) - (slash + 1 - abs), "%s", plain);
    }
    g_appInstalled = 1;
    snprintf(g_appBin, sizeof(g_appBin), "%s", abs);
    AppSave();
    return 0;
}
static int __stdcall RemoveManifest(const char *path)
{
    AppLoad();
    Log("RemoveApplicationManifest %s", path);
    // removed if it is the one that names the registered binary's folder
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", g_appBin);
    char *slash = strrchr(dir, '\\');
    if (slash) *slash = 0;
    if (g_appInstalled && strncmp(path, dir, strlen(dir)) == 0) {
        g_appInstalled = 0;
        g_appAuto = 0;
        g_appBin[0] = 0;
        AppSave();
        return 0;
    }
    return 100;   // VRApplicationError_AppKeyAlreadyExists... (any error: not that manifest)
}
static bool __stdcall IsInstalled(const char *key)
{
    AppLoad();
    Log("IsApplicationInstalled %s -> %d", key, g_appInstalled);
    return g_appInstalled != 0;
}
static const char *__stdcall AppErrName(int e) { return e == 0 ? "VRApplicationError_None" : "VRApplicationError_Stub"; }
static uint32_t __stdcall GetPropString(const char *key, int prop, char *buf, uint32_t len, int *err)
{
    AppLoad();
    Log("GetApplicationPropertyString %s %d -> %s", key, prop, g_appInstalled ? g_appBin : "(none)");
    if (!g_appInstalled || prop != 13) {
        if (err) *err = 100;
        if (len) buf[0] = 0;
        return 0;
    }
    snprintf(buf, len, "%s", g_appBin);
    if (err) *err = 0;
    return (uint32_t)strlen(g_appBin) + 1;
}
static int __stdcall SetAutoLaunch(const char *key, bool on)
{
    AppLoad();
    Log("SetApplicationAutoLaunch %s %d", key, (int)on);
    if (!g_appInstalled) return 100;
    g_appAuto = on;
    AppSave();
    return 0;
}
static bool __stdcall GetAutoLaunch(const char *key)
{
    AppLoad();
    Log("GetApplicationAutoLaunch %s -> %d", key, g_appAuto);
    return g_appInstalled && g_appAuto;
}
static void *g_apps[40] = { (void *)AddManifest, (void *)RemoveManifest, (void *)IsInstalled };

// IVROverlay_028: the app's dashboard overlay. STUB_OVERLAY_ERR: CreateDashboardOverlay's error.
// STUB_OVERLAY_HIDDEN=1: the page isn't showing. STUB_DUMP_DIR: every picture the app sends is saved
// there (thumb.bmp, page_NNN.bmp). STUB_OVERLAY_EVENTS: a script of the laser's input in page pixels
// from the top left ("move x y", "down x y", "up x y", "leave", "scroll dy", "wait n": n polls
// without input), turned into OpenVR's events (y up from the bottom of the mouse scale).
typedef uint64_t Handle;
static const Handle kMain = 0x1001, kThumb = 0x1002, kLabel0 = 0x2000, kCaptions = 0x3000;
static float g_mouseW = 1, g_mouseH = 1;
static int g_pages = 0;
static const char *__stdcall OvErrName(int e) { return e == 12 ? "VROverlayError_PermissionDenied" : "VROverlayError_Stub"; }
// Overlays in the room (the app's translation labels, key "...label.N"): each call is logged as
// "label N"; their pictures go to STUB_DUMP_DIR as label_N_MMM.bmp. STUB_LABEL_ERR: CreateOverlay's error.
// The caption bar for speech (key "...captions") is logged as "captions"; its pictures are captions_MMM.bmp.
static int g_labelPics[64], g_captionPics;
static const char *Name(Handle h)
{
    static char b[4][24];
    static int k = 0;
    if (h == kMain) return "main";
    if (h == kThumb) return "thumbnail";
    if (h == kCaptions) return "captions";
    if (h < kLabel0 || h >= kLabel0 + 64) return "?";
    k = (k + 1) & 3;
    snprintf(b[k], sizeof(b[k]), "label %d", (int)(h - kLabel0));
    return b[k];
}
static int __stdcall CreateOverlay(const char *key, const char *name, Handle *h)
{
    const char *dot = strrchr(key, '.');
    const int n = dot ? atoi(dot + 1) : -1, e = Env("STUB_LABEL_ERR", 0);
    Log("CreateOverlay key=%s name=%s -> %d", key, name, e);
    if (!e && dot && strcmp(dot, ".captions") == 0) {
        *h = kCaptions;
        return 0;
    }
    if (e || n < 0 || n >= 64) return e ? e : 12;
    *h = kLabel0 + (Handle)n;
    return 0;
}
static int __stdcall DestroyOverlay(Handle h) { Log("DestroyOverlay %s", Name(h)); return 0; }
static int __stdcall ShowOverlay(Handle h) { Log("ShowOverlay %s", Name(h)); return 0; }
static int __stdcall HideOverlay(Handle h) { Log("HideOverlay %s", Name(h)); return 0; }
static int __stdcall SetTransformAbsolute(Handle h, int origin, Mat34 *m)
{
    Log("SetOverlayTransformAbsolute %s origin %d pos %.4f %.4f %.4f right %.4f %.4f %.4f up %.4f %.4f %.4f back %.4f %.4f %.4f", Name(h), origin,
        m->m[0][3], m->m[1][3], m->m[2][3], m->m[0][0], m->m[1][0], m->m[2][0], m->m[0][1], m->m[1][1], m->m[2][1], m->m[0][2], m->m[1][2],
        m->m[2][2]);
    return 0;
}
static int __stdcall SetTransformDevice(Handle h, uint32_t device, Mat34 *m)
{
    Log("SetOverlayTransformTrackedDeviceRelative %s device %u pos %.4f %.4f %.4f right %.4f %.4f %.4f up %.4f %.4f %.4f back %.4f %.4f %.4f", Name(h),
        device, m->m[0][3], m->m[1][3], m->m[2][3], m->m[0][0], m->m[1][0], m->m[2][0], m->m[0][1], m->m[1][1], m->m[2][1], m->m[0][2], m->m[1][2],
        m->m[2][2]);
    return 0;
}
static int __stdcall CreateDashboard(const char *key, const char *name, Handle *m, Handle *t)
{
    int e = Env("STUB_OVERLAY_ERR", 0);
    Log("CreateDashboardOverlay key=%s name=%s -> %d", key, name, e);
    if (e) return e;
    *m = kMain;
    *t = kThumb;
    return 0;
}
static int __stdcall SetWidth(Handle h, float w)
{
    if (h == kMain) Log("SetOverlayWidthInMeters main %.2f", w);
    else Log("SetOverlayWidthInMeters %s %.4f", Name(h), w);
    return 0;
}
static int __stdcall SetInputMethod(Handle h, int m) { Log("SetOverlayInputMethod %s %d", h == kMain ? "main" : "?", m); return 0; }
static int __stdcall SetMouseScale(Handle h, float *v)
{
    g_mouseW = v[0];
    g_mouseH = v[1];
    Log("SetOverlayMouseScale %s %.0f x %.0f", h == kMain ? "main" : "?", v[0], v[1]);
    return 0;
}
static int __stdcall SetFlag(Handle h, int flag, bool on) { Log("SetOverlayFlag %s %d %d", h == kMain ? "main" : "?", flag, (int)on); return 0; }
static bool __stdcall IsVisible(Handle h) { return h == kMain && !Env("STUB_OVERLAY_HIDDEN", 0); }
static void DumpBmp(ID3D11Texture2D *tex, const char *path)
{
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Texture2D *st = NULL;
    D3D11_TEXTURE2D_DESC d, s;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D_GetDevice(tex, &dev);
    ID3D11Device_GetImmediateContext(dev, &ctx);
    ID3D11Texture2D_GetDesc(tex, &d);
    s = d;
    s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.MiscFlags = 0;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &s, NULL, &st))) {
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)tex);
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
            FILE *f = fopen(path, "wb");
            if (f) {
                BITMAPFILEHEADER fh = { 0 };
                BITMAPINFOHEADER ih = { 0 };
                fh.bfType = 0x4d42;
                fh.bfOffBits = sizeof(fh) + sizeof(ih);
                fh.bfSize = fh.bfOffBits + d.Width * d.Height * 4;
                ih.biSize = sizeof(ih);
                ih.biWidth = (LONG)d.Width;
                ih.biHeight = -(LONG)d.Height;
                ih.biPlanes = 1;
                ih.biBitCount = 32;
                fwrite(&fh, sizeof(fh), 1, f);
                fwrite(&ih, sizeof(ih), 1, f);
                for (UINT y = 0; y < d.Height; ++y) {
                    uint32_t *row = (uint32_t *)((char *)m.pData + y * m.RowPitch);
                    for (UINT x = 0; x < d.Width; ++x) {   // the BMP is BGRA
                        uint32_t p = row[x];
                        if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) p = (p & 0xff00ff00u) | ((p >> 16) & 0xffu) | ((p & 0xffu) << 16);
                        fwrite(&p, 4, 1, f);
                    }
                }
                fclose(f);
            }
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
        }
        ID3D11Texture2D_Release(st);
    }
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
}
static int __stdcall SetTexture(Handle h, void **tex)   // Texture_t: handle, type, color space
{
    ID3D11Texture2D *t = (ID3D11Texture2D *)tex[0];
    int type = ((int *)tex)[2], space = ((int *)tex)[3];
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(t, &d);
    Log("SetOverlayTexture %s %ux%u format %d mips %u type %d colorspace %d", Name(h), d.Width, d.Height, (int)d.Format, d.MipLevels, type,
        space);
    char dir[400], path[512];
    if (GetEnvironmentVariableA("STUB_DUMP_DIR", dir, sizeof(dir))) {
        if (h == kThumb) snprintf(path, sizeof(path), "%s\\thumb.bmp", dir);
        else if (h == kCaptions) snprintf(path, sizeof(path), "%s\\captions_%03d.bmp", dir, g_captionPics++);
        else if (h >= kLabel0 && h < kLabel0 + 64)
            snprintf(path, sizeof(path), "%s\\label_%d_%03d.bmp", dir, (int)(h - kLabel0), g_labelPics[h - kLabel0]++);
        else snprintf(path, sizeof(path), "%s\\page_%03d.bmp", dir, g_pages++);
        DumpBmp(t, path);
    }
    return 0;
}
static FILE *g_script = NULL;
static int g_scriptDone = 0, g_wait = 0;
static bool __stdcall PollOverlayEvent(Handle h, void *ev, uint32_t size)
{
    char path[512], line[128];
    float x = 0, y = 0;
    if (size != 64) Log("PollNextOverlayEvent with size %u", size);
    if (Env("STUB_LOG_POLLS", 0)) Log("poll (wait %d)", g_wait);
    if (h != kMain || g_scriptDone) return false;
    if (!g_script) {
        if (!GetEnvironmentVariableA("STUB_OVERLAY_EVENTS", path, sizeof(path)) || !(g_script = fopen(path, "rb"))) {
            g_scriptDone = 1;
            return false;
        }
    }
    if (g_wait > 0) {
        --g_wait;
        return false;
    }
    for (;;) {
        if (!fgets(line, sizeof(line), g_script)) {
            g_scriptDone = 1;
            Log("events: end of script");
            return false;
        }
        uint32_t type = 0, button = 0;
        if (sscanf(line, "wait %d", &g_wait) == 1) return false;
        if (sscanf(line, "move %f %f", &x, &y) == 2) type = 300;
        else if (sscanf(line, "down %f %f", &x, &y) == 2) type = 301, button = 1;
        else if (sscanf(line, "up %f %f", &x, &y) == 2) type = 302, button = 1;
        else if (strncmp(line, "leave", 5) == 0) type = 304;
        else if (sscanf(line, "scroll %f", &y) == 1) type = 305;
        else continue;
        memset(ev, 0, size);
        memcpy(ev, &type, 4);
        if (type == 305) {   // VREvent_Scroll_t: xdelta, ydelta
            memcpy((char *)ev + 20, &y, 4);
        } else {             // VREvent_Mouse_t: x, y (up from the bottom), button
            float vy = g_mouseH - y;
            memcpy((char *)ev + 16, &x, 4);
            memcpy((char *)ev + 20, &vy, 4);
            memcpy((char *)ev + 24, &button, 4);
        }
        Log("events: %.*s", (int)strcspn(line, "\r\n"), line);
        return true;
    }
}
static void *g_overlay[82];
static void __stdcall DXGIOutputInfo(int32_t *adapter) { *adapter = Env("STUB_ADAPTER", 0); Log("GetDXGIOutputInfo -> %d", *adapter); }

__declspec(dllexport) uint32_t VR_InitInternal2(int *err, int type, const char *info)
{
    g_system[5] = (void *)EyeToHead;
    g_system[12] = (void *)DevicePoses;
    g_compositor[10] = (void *)GetFrameTiming;
    g_overlay[1] = (void *)CreateOverlay;
    g_overlay[3] = (void *)DestroyOverlay;
    g_overlay[33] = (void *)SetTransformAbsolute;
    g_overlay[35] = (void *)SetTransformDevice;
    g_overlay[43] = (void *)ShowOverlay;
    g_overlay[44] = (void *)HideOverlay;
    g_system[8] = (void *)DXGIOutputInfo;
    g_system[30] = (void *)PollNextEvent;
    g_system[22] = (void *)BoolProp;
    g_system[28] = (void *)StringProp;
    g_system[35] = (void *)FoveationCenter;
    g_system[47] = (void *)AcknowledgeQuit;
    g_overlay[8] = (void *)OvErrName;
    g_overlay[11] = (void *)SetFlag;
    g_overlay[22] = (void *)SetWidth;
    g_overlay[45] = (void *)IsVisible;
    g_overlay[48] = (void *)PollOverlayEvent;
    g_overlay[50] = (void *)SetInputMethod;
    g_overlay[52] = (void *)SetMouseScale;
    g_overlay[60] = (void *)SetTexture;
    g_overlay[67] = (void *)CreateDashboard;
    g_apps[13] = (void *)AppErrName;
    g_apps[14] = (void *)GetPropString;
    g_apps[17] = (void *)SetAutoLaunch;
    g_apps[18] = (void *)GetAutoLaunch;
    int e = Env("STUB_INIT_ERR", 0);
    Log("VR_InitInternal2 type=%d -> %d", type, e);
    if (err) *err = e;
    if (e) return 0;
    g_init = 1;
    return 1;
}
__declspec(dllexport) void VR_ShutdownInternal(void) { Log("VR_ShutdownInternal (init %d)", g_init); g_init = 0; }
__declspec(dllexport) void *VR_GetGenericInterface(const char *ver, int *err)
{
    Log("VR_GetGenericInterface %s", ver);
    if (err) *err = 0;
    if (!g_init) return NULL;
    if (strcmp(ver, "FnTable:IVRSettings_003") == 0) return (void *)g_table;
    if (strcmp(ver, "FnTable:IVRSystem_026") == 0) return (void *)g_system;
    if (strcmp(ver, "FnTable:IVRApplications_008") == 0) return (void *)g_apps;
    if (strcmp(ver, "FnTable:IVROverlay_028") == 0) return (void *)g_overlay;
    if (strcmp(ver, "FnTable:IVRCompositor_029") == 0) return (void *)g_compositor;
    if (err) *err = 105;   // VRInitError_Init_InterfaceNotFound
    return NULL;
}
