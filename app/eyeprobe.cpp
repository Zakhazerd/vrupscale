// --probe-eyes (eyeprobe.h).
#include "eyeprobe.h"
#include "core.h"
#include "vrlink.h"

#include <windows.h>
#include <tlhelp32.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wctype.h>
#include <algorithm>
#include <set>
#include <string>

namespace app {

namespace {

struct Vec2 {
    float x, y;
};
// IVRSystem_026 by slot (openvr_capi.h's VR_IVRSystem_FnTable; the same in every SDK that has IVRSystem_026)
typedef void(__stdcall *PFN_ProjectionRaw)(int eye, float *l, float *r, float *t, float *b);                // 2
typedef bool(__stdcall *PFN_BoolProp)(uint32_t device, int prop, int *err);                                    // 22
typedef uint32_t(__stdcall *PFN_StringProp)(uint32_t device, int prop, char *buf, uint32_t size, int *err);   // 28
typedef bool(__stdcall *PFN_FoveationCenter)(Vec2 *left, Vec2 *right);                                         // 35

struct SharedGaze {   // Bigscreen's SharedGazeData, its first 64 bytes, as gaze.cpp reads them
    float lx, ly, lz, rx, ry, rz, cx, cy, cz;
    float confidence;
    int64_t timestamp;
    int32_t valid;
    float leftClosed, rightClosed;
};
static_assert(sizeof(SharedGaze) == 64, "the layout of Bigscreen's shared gaze data");

// a direction as tangents (x right, y up), whichever sign the tracker gives forward (gaze.cpp's Tangents)
bool Tangents(float x, float y, float z, float *tx, float *ty)
{
    const float len = sqrtf(x * x + y * y + z * z);
    if (!(len > 1e-4f)) return false;
    const float fz = fabsf(z) / len;
    if (fz < 0.3f) return false;
    *tx = (x / len) / fz;
    *ty = (y / len) / fz;
    return true;
}

struct Proj {   // GetProjectionRaw: left, right, top (the negative one: the picture's bottom edge), bottom
    float l = 0, r = 0, t = 0, b = 0;
    bool ok = false;
};

// NDC as SteamVR's projection matrix makes it (x right, y up, -1..1 across the picture)
bool ToNdc(const Proj &p, float tx, float ty, Vec2 *n)
{
    if (!p.ok || p.r == p.l || p.b == p.t) return false;
    n->x = (2.0f * tx - (p.r + p.l)) / (p.r - p.l);
    n->y = (2.0f * ty - (p.b + p.t)) / (p.b - p.t);
    return true;
}

struct Range {
    float lo = 1e9f, hi = -1e9f;
    void Add(float v)
    {
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    float Span() const { return hi >= lo ? hi - lo : 0.0f; }
};

struct Corr {
    double n = 0, a = 0, b = 0, ab = 0, aa = 0, bb = 0;
    void Add(double x, double y)
    {
        n += 1;
        a += x;
        b += y;
        ab += x * y;
        aa += x * x;
        bb += y * y;
    }
    bool Get(double *r) const
    {
        if (n < 10) return false;
        const double va = aa - a * a / n, vb = bb - b * b / n;
        if (!(va > 1e-9 && vb > 1e-9)) return false;
        *r = (ab - a * b / n) / sqrt(va * vb);
        return true;
    }
};

struct Second {
    int samples = 0, steam = 0, big = 0, bothL = 0, bothR = 0;
    double s[4] = {}, g[4] = {}, open[2] = {}, diffL = 0, diffR = 0;
    Range steamX, bigX;
};

struct Minute {
    int samples = 0, steam = 0, big = 0, both = 0;
    double diffL = 0, diffR = 0;
    int bothR = 0;
    Corr x, y;
};

FILE *g_out = nullptr;

void Line(const std::wstring &text)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    const std::wstring w = Fmt(L"%02u:%02u:%02u  ", st.wHour, st.wMinute, st.wSecond) + text + L"\r\n";
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &u[0], n, nullptr, nullptr);
    fwrite(u.data(), 1, u.size(), g_out);
    fflush(g_out);
}

// The eye tracking programs (and SteamVR's and VRChat's) that run now, by name.
std::set<std::wstring> Programs(bool *vrserver)
{
    static const wchar_t *const kParts[] = { L"eye",          L"bigscreen", L"beyond",    L"baballonia", L"faballonia", L"facetracking",
                                             L"vrchat",       L"vrserver",  L"vrcompositor", L"virtualdesktop", L"steamlink" };
    std::set<std::wstring> out;
    *vrserver = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        std::wstring low = pe.szExeFile;
        for (auto &c : low) c = (wchar_t)towlower(c);
        if (low == L"vrserver.exe") *vrserver = true;
        for (const wchar_t *p : kParts)
            if (low.find(p) != std::wstring::npos) {
                out.insert(pe.szExeFile);
                break;
            }
    }
    CloseHandle(snap);
    return out;
}

std::wstring StringProp(void **sys, int prop)
{
    PFN_StringProp f = (PFN_StringProp)sys[28];
    if (!f) return L"?";
    char buf[256] = {};
    int err = 0;
    f(0, prop, buf, sizeof(buf), &err);   // device 0: the headset
    return err ? Fmt(L"(error %d)", err) : Widen(buf);
}

} // namespace

int EyeProbe(const std::wstring &report, int minutes)
{
    if (minutes <= 0) minutes = 120;
    g_out = _wfopen(report.c_str(), L"ab");
    if (!g_out) return 1;
    const std::wstring stopFile = report + L".stop";
    wchar_t tmp[256];
    const bool stub = GetEnvironmentVariableW(L"VRUPSCALE_TEST_OPENVR", tmp, 256) > 0;   // (no vrserver.exe then)
    std::wstring mapName = L"VRCFTMemmapData";
    {
        const DWORD n = GetEnvironmentVariableW(L"VRUPSCALE_GAZE_MAP", tmp, 256);
        if (n > 0 && n < 256) mapName = tmp;
    }
    Line(Fmt(L"probe: SteamVR's eye tracking (IVRSystem_026 GetEyeTrackedFoveationCenter) next to Bigscreen's gaze (%ls), "
             L"in each eye's NDC (x right, y up); for %d minutes, or until %ls exists",
             mapName.c_str(), minutes, stopFile.c_str()));
    const ULONGLONG end = GetTickCount64() + (ULONGLONG)minutes * 60000ull;
    HANDLE map = nullptr;
    const SharedGaze *big = nullptr;
    SharedGaze last = {};
    ULONGLONG lastChange = 0;
    Proj proj[2];
    void **sys = nullptr;
    unsigned gen = 0;
    bool connected = false, firstPrograms = true;
    std::set<std::wstring> programs;
    Second sec;
    Minute min;
    ULONGLONG nextSecond = 0, nextMinute = 0;
    int waits = 0;
    while (GetTickCount64() < end && GetFileAttributesW(stopFile.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextSecond) {   // once a second: the programs, the line for the second, the minute's summary
            nextSecond = now + 1000;
            bool vrserver = false;
            const std::set<std::wstring> p = Programs(&vrserver);
            if (firstPrograms || p != programs) {
                std::wstring list;
                for (const auto &n : p) list += (list.empty() ? L"" : L", ") + n;
                Line(L"programs: " + (list.empty() ? std::wstring(L"(none of interest)") : list));
                programs = p;
                firstPrograms = false;
            }
            if (connected && !stub && !vrserver) {
                VrLinkClose();
                connected = false;
                Line(L"SteamVR is gone (no vrserver.exe): disconnected");
            }
            if (connected && sec.samples) {
                std::wstring s = Fmt(L"steamvr %2d/%2d", sec.steam, sec.samples);
                if (sec.steam)
                    s += Fmt(L"  L %6.3f %6.3f  R %6.3f %6.3f  moved %.3f", sec.s[0] / sec.steam, sec.s[1] / sec.steam,
                             sec.s[2] / sec.steam, sec.s[3] / sec.steam, sec.steamX.Span());
                if (!big)
                    s += L"   bigscreen: no block";
                else {
                    s += Fmt(L"   bigscreen %2d/%2d", sec.big, sec.samples);
                    if (sec.big)
                        s += Fmt(L"  L %6.3f %6.3f  R %6.3f %6.3f  open %.2f %.2f  moved %.3f", sec.g[0] / sec.big, sec.g[1] / sec.big,
                                 sec.g[2] / sec.big, sec.g[3] / sec.big, sec.open[0] / sec.big, sec.open[1] / sec.big, sec.bigX.Span());
                }
                if (sec.bothL) s += Fmt(L"   diff L %.3f", sec.diffL / sec.bothL);
                if (sec.bothR) s += Fmt(L" R %.3f", sec.diffR / sec.bothR);
                Line(s);
            }
            sec = Second();
            if (connected && now >= nextMinute && min.samples) {
                double rx = 0, ry = 0;
                const bool hx = min.x.Get(&rx), hy = min.y.Get(&ry);
                Line(Fmt(L"minute: steamvr valid %.0f%%, bigscreen live %.0f%%; both at %d samples: mean diff L %.3f R %.3f, "
                         L"correlation of the left eye's x %ls, y %ls",
                         100.0 * min.steam / min.samples, 100.0 * min.big / min.samples, min.both, min.both ? min.diffL / min.both : 0.0,
                         min.bothR ? min.diffR / min.bothR : 0.0, hx ? Fmt(L"%.2f", rx).c_str() : L"n/a", hy ? Fmt(L"%.2f", ry).c_str() : L"n/a"));
                min = Minute();
            }
            if (connected && now >= nextMinute) nextMinute = now + 60000;
            if (!big) {
                map = OpenFileMappingW(FILE_MAP_READ, FALSE, mapName.c_str());
                big = map ? (const SharedGaze *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(SharedGaze)) : nullptr;
                if (big)
                    Line(L"Bigscreen's gaze block is there");
                else if (map) {
                    CloseHandle(map);
                    map = nullptr;
                }
            }
        }
        if (!connected) {
            std::wstring e;
            if (!VrLinkOpen(e)) {   // (as a background app: never starts SteamVR)
                if (waits++ % 30 == 0) Line(L"waiting for SteamVR (" + e + L")");
                Sleep(2000);
                continue;
            }
            connected = true;
            waits = 0;
            nextMinute = GetTickCount64() + 60000;
            min = Minute();
            VrLinkUse u;
            sys = (void **)u.Interface("FnTable:IVRSystem_026");
            gen = u.generation();
            if (!sys) {
                Line(L"connected, but SteamVR offers no IVRSystem_026");
            } else {
                for (int eye = 0; eye < 2; ++eye) {
                    Proj &p = proj[eye];
                    if (sys[2]) {
                        ((PFN_ProjectionRaw)sys[2])(eye, &p.l, &p.r, &p.t, &p.b);
                        p.ok = p.r != p.l && p.b != p.t;
                    }
                }
                int err = 0;
                const bool claims = sys[22] && ((PFN_BoolProp)sys[22])(0, 6009, &err);   // Prop_SupportsXrEyeGazeInteraction_Bool
                Line(Fmt(L"connected: headset \"%ls\" by \"%ls\" (driver %ls, version %ls); eye gaze for OpenXR: %ls; projection "
                         L"L %.4f %.4f %.4f %.4f, R %.4f %.4f %.4f %.4f",
                         StringProp(sys, 1001).c_str(), StringProp(sys, 1005).c_str(), StringProp(sys, 1000).c_str(),
                         StringProp(sys, 1031).c_str(), err ? Fmt(L"(error %d)", err).c_str() : claims ? L"yes" : L"no", proj[0].l,
                         proj[0].r, proj[0].t, proj[0].b, proj[1].l, proj[1].r, proj[1].t, proj[1].b));
            }
        }
        if (VrLinkPollQuit()) {
            VrLinkClose();
            connected = false;
            Line(L"SteamVR is closing: disconnected");
            continue;
        }
        // one sample: SteamVR's answer
        Vec2 sl = {}, sr = {};
        bool steam = false;
        {
            VrLinkUse u;
            if (u.ok()) {
                if (u.generation() != gen) {
                    sys = (void **)u.Interface("FnTable:IVRSystem_026");
                    gen = u.generation();
                }
                if (sys && sys[35]) steam = ((PFN_FoveationCenter)sys[35])(&sl, &sr);
            }
        }
        // ... and Bigscreen's
        bool live = false, gl = false, gr = false;
        Vec2 bl = {}, br = {};
        SharedGaze g = {};
        if (big) {
            memcpy(&g, (const void *)big, sizeof(g));
            if (memcmp(&g, &last, sizeof(g)) != 0) {
                last = g;
                lastChange = GetTickCount64();
            }
            live = g.valid == 1 && GetTickCount64() - lastChange < 500;
            float tx, ty;
            if (live && Tangents(g.lx, g.ly, g.lz, &tx, &ty)) gl = ToNdc(proj[0], tx, ty, &bl);
            if (live && Tangents(g.rx, g.ry, g.rz, &tx, &ty)) gr = ToNdc(proj[1], tx, ty, &br);
        }
        ++sec.samples;
        ++min.samples;
        if (steam) {
            ++sec.steam;
            ++min.steam;
            sec.s[0] += sl.x;
            sec.s[1] += sl.y;
            sec.s[2] += sr.x;
            sec.s[3] += sr.y;
            sec.steamX.Add(sl.x);
        }
        if (live && gl && gr) {
            ++sec.big;
            ++min.big;
            sec.g[0] += bl.x;
            sec.g[1] += bl.y;
            sec.g[2] += br.x;
            sec.g[3] += br.y;
            sec.open[0] += 1.0f - g.leftClosed;
            sec.open[1] += 1.0f - g.rightClosed;
            sec.bigX.Add(bl.x);
        }
        if (steam && live && !(g.leftClosed > 0.7f) && !(g.rightClosed > 0.7f)) {   // both, eyes open
            if (gl) {
                const double d = hypot(sl.x - bl.x, sl.y - bl.y);
                ++sec.bothL;
                sec.diffL += d;
                ++min.both;
                min.diffL += d;
                min.x.Add(sl.x, bl.x);
                min.y.Add(sl.y, bl.y);
            }
            if (gr) {
                const double d = hypot(sr.x - br.x, sr.y - br.y);
                ++sec.bothR;
                sec.diffR += d;
                ++min.bothR;
                min.diffR += d;
            }
        }
        Sleep(50);
    }
    if (connected) VrLinkClose();
    if (big) UnmapViewOfFile((const void *)big);
    if (map) CloseHandle(map);
    Line(L"probe ends");
    fclose(g_out);
    g_out = nullptr;
    return 0;
}

} // namespace app
