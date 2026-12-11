// The VRCFaceTracking relay (relay.h).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>

#include "relay.h"
#include "core.h"
#include "../src/control_shared.h"

#include <windows.h>
#include <math.h>
#include <string.h>
#include <algorithm>
#include <initializer_list>
#include <vector>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace app {

// ---- VRCFaceTracking's OSC --------------------------------------------------------------------------------------

OscEyes::OscEyes()
{
    for (auto &f : at)
        for (double &t : f) t = -1;
}

namespace {

const float kMaxTan = 5.67f;   // 80 degrees: anything beyond is no gaze

uint32_t Be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3]; }

float BeFloat(const uint8_t *p)
{
    const uint32_t u = Be32(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

// An OSC string at p, n bytes left: its size with the 0 and the padding to 4, or 0 if it doesn't end within n.
size_t OscStr(const uint8_t *p, size_t n)
{
    const uint8_t *z = (const uint8_t *)memchr(p, 0, n);
    if (!z) return 0;
    const size_t s = ((size_t)(z - p) + 4) & ~(size_t)3;
    return s <= n ? s : 0;
}

bool EndsWith(const char *s, size_t len, const char *suffix)
{
    const size_t k = strlen(suffix);
    return len >= k && memcmp(s + len - k, suffix, k) == 0;
}

// The avatar parameters VRCFaceTracking sends the eyes in (VRCFaceTracking.Core: UnifiedExpressionsParameters and the
// legacy EyeTrackingParams). How a value reads: 0 a tangent, 1 openness, 2 closedness, 3 v2's eyelid (openness x 0.75
// + widening x 0.25), 4 the legacy expanded eyelid (openness x 0.8 + widening x 0.2).
struct AvParam {
    const char *suffix;
    int field, kind;
};
const AvParam kAvParams[] = {
    { "v2/EyeLeftX", OscEyes::kLx, 0 },  { "v2/EyeLeftY", OscEyes::kLy, 0 },  { "v2/EyeRightX", OscEyes::kRx, 0 },
    { "v2/EyeRightY", OscEyes::kRy, 0 }, { "v2/EyeX", OscEyes::kCx, 0 },      { "v2/EyeY", OscEyes::kCy, 0 },
    { "LeftEyeX", OscEyes::kLx, 0 },     { "LeftEyeY", OscEyes::kLy, 0 },     { "RightEyeX", OscEyes::kRx, 0 },
    { "RightEyeY", OscEyes::kRy, 0 },    { "EyesX", OscEyes::kCx, 0 },        { "EyesY", OscEyes::kCy, 0 },
    { "v2/EyeOpenLeft", OscEyes::kClosedL, 1 },   { "v2/EyeOpenRight", OscEyes::kClosedR, 1 },   { "v2/EyeOpen", OscEyes::kClosedC, 1 },
    { "v2/EyeClosedLeft", OscEyes::kClosedL, 2 }, { "v2/EyeClosedRight", OscEyes::kClosedR, 2 }, { "v2/EyeClosed", OscEyes::kClosedC, 2 },
    { "v2/EyeLidLeft", OscEyes::kClosedL, 3 },    { "v2/EyeLidRight", OscEyes::kClosedR, 3 },    { "v2/EyeLid", OscEyes::kClosedC, 3 },
    { "LeftEyeLid", OscEyes::kClosedL, 1 },       { "RightEyeLid", OscEyes::kClosedR, 1 },       { "CombinedEyeLid", OscEyes::kClosedC, 1 },
    { "LeftEyeLidExpanded", OscEyes::kClosedL, 4 }, { "RightEyeLidExpanded", OscEyes::kClosedR, 4 }, { "EyeLidExpanded", OscEyes::kClosedC, 4 },
    { "LeftEyeLidExpandedSqueeze", OscEyes::kClosedL, 4 }, { "RightEyeLidExpandedSqueeze", OscEyes::kClosedR, 4 },
    { "EyeLidExpandedSqueeze", OscEyes::kClosedC, 4 },
};

float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

bool Tangent(float v, float *t)
{
    if (!(v == v) || fabsf(v) > kMaxTan) return false;
    *t = v;
    return true;
}

bool FromDegrees(float deg, float *t) { return (deg == deg) && fabsf(deg) < 80.0f && Tangent(tanf(deg * 0.0174532925f), t); }

void Set(OscEyes &e, int kind, int field, float v, double now)
{
    e.v[kind][field] = v;
    e.at[kind][field] = now;
    if (field <= OscEyes::kCy) e.dirAt[kind] = now;
}

// One message: its eyes into e. True if it held any.
bool Message(OscEyes &e, const uint8_t *p, size_t n, double now)
{
    const size_t a = OscStr(p, n);
    if (!a || a >= n || p[a] != ',') return false;   // (no type tags: no arguments)
    const size_t t = OscStr(p + a, n - a);
    if (!t) return false;
    const char *addr = (const char *)p, *tags = (const char *)p + a + 1;
    const size_t alen = strlen(addr), count = strlen(tags);
    if (count == 0 || count > 4 || n - a - t < 4 * count) return false;
    for (size_t i = 0; i < count; ++i)
        if (tags[i] != 'f') return false;   // (the eyes come as floats; a bool or int parameter is something else)
    float f[4];
    for (size_t i = 0; i < count; ++i) f[i] = BeFloat(p + a + t + 4 * i);

    if (strcmp(addr, "/tracking/eye/LeftRightPitchYaw") == 0 && count == 4) {   // degrees: pitch down, yaw right
        float lx, ly, rx, ry;
        if (!FromDegrees(f[1], &lx) || !FromDegrees(-f[0], &ly) || !FromDegrees(f[3], &rx) || !FromDegrees(-f[2], &ry)) return false;
        Set(e, 0, OscEyes::kLx, lx, now);
        Set(e, 0, OscEyes::kLy, ly, now);
        Set(e, 0, OscEyes::kRx, rx, now);
        Set(e, 0, OscEyes::kRy, ry, now);
        return true;
    }
    if (strcmp(addr, "/tracking/eye/CenterPitchYaw") == 0 && count == 2) {
        float cx, cy;
        if (!FromDegrees(f[1], &cx) || !FromDegrees(-f[0], &cy)) return false;
        Set(e, 0, OscEyes::kCx, cx, now);
        Set(e, 0, OscEyes::kCy, cy, now);
        return true;
    }
    if (strcmp(addr, "/tracking/eye/EyesClosedAmount") == 0 && count == 1) {
        if (!(f[0] == f[0])) return false;
        Set(e, 0, OscEyes::kClosedC, Clamp01(f[0]), now);
        return true;
    }
    static const char kAv[] = "/avatar/parameters/";
    if (count != 1 || strncmp(addr, kAv, sizeof(kAv) - 1) != 0) return false;
    const AvParam *best = nullptr;   // the longest name it ends with ("LeftEyeLidExpanded" before "EyeLidExpanded")
    for (const AvParam &q : kAvParams)
        if (EndsWith(addr, alen, q.suffix) && (!best || strlen(q.suffix) > strlen(best->suffix))) best = &q;
    if (!best || !(f[0] == f[0])) return false;
    float v = f[0];
    switch (best->kind) {
    case 0:
        if (!Tangent(v, &v)) return false;
        break;
    case 1: v = 1.0f - Clamp01(v); break;
    case 2: v = Clamp01(v); break;
    case 3: v = 1.0f - Clamp01(v / 0.75f); break;
    default: v = 1.0f - Clamp01(v / 0.8f); break;
    }
    Set(e, 1, best->field, v, now);
    return true;
}

bool Packet(OscEyes &e, const uint8_t *p, size_t n, double now, int depth)
{
    if (n >= 16 && memcmp(p, "#bundle", 8) == 0) {
        if (depth > 8) return false;
        bool any = false;
        size_t i = 16;   // "#bundle", its 0, and the time tag
        while (n - i >= 4) {
            const uint32_t size = Be32(p + i);
            i += 4;
            if (size > n - i) break;
            any = Packet(e, p + i, size, now, depth + 1) || any;
            i += size;
        }
        return any;
    }
    return n >= 8 && p[0] == '/' && Message(e, p, n, now);
}

} // namespace

bool OscEyesFeed(OscEyes &e, const uint8_t *p, size_t n, double now) { return p && Packet(e, p, n, now, 0); }

bool OscEyesSample(const OscEyes &e, double now, VuGazeSample &out)
{
    memset(&out, 0, sizeof(out));
    const double kDirFresh = 1.0;    // a direction older than this, next to newer ones, is an avatar's that is gone
    const double kLidFresh = 10.0;   // (openness can rest at 1 for long: it is sent only when it changes)
    auto has = [&](int kind, int f, double fresh) { return e.at[kind][f] >= 0 && now - e.at[kind][f] <= fresh; };
    // the directions: of the kind that sent one last (the avatar's parameters or VRChat's addresses)
    const int k = e.dirAt[0] >= 0 && e.dirAt[0] >= e.dirAt[1] ? 0 : (e.dirAt[1] >= 0 ? 1 : -1);
    if (k < 0) return false;
    auto dir = [](float x, float y, float *o) {
        const float s = 1.0f / sqrtf(1.0f + x * x + y * y);
        o[0] = x * s;
        o[1] = y * s;
        o[2] = s;
    };
    const bool hcx = has(k, OscEyes::kCx, kDirFresh), hcy = has(k, OscEyes::kCy, kDirFresh);
    bool any = false;
    // an eye's own, with the combined y (or x) where the avatar has only that one (EyeLeftX, EyeRightX, EyeY)
    auto eye = [&](int fx, int fy, float *o) {
        const bool hx = has(k, fx, kDirFresh), hy = has(k, fy, kDirFresh);
        if (!hx && !hy) return;
        dir(hx ? e.v[k][fx] : hcx ? e.v[k][OscEyes::kCx] : 0.0f, hy ? e.v[k][fy] : hcy ? e.v[k][OscEyes::kCy] : 0.0f, o);
        any = true;
    };
    eye(OscEyes::kLx, OscEyes::kLy, &out.lx);
    eye(OscEyes::kRx, OscEyes::kRy, &out.rx);
    if (hcx && hcy) {   // the combined one only as such (one coordinate alone would put the other at 0)
        dir(e.v[k][OscEyes::kCx], e.v[k][OscEyes::kCy], &out.cx);
        any = true;
    }
    if (!any) return false;
    // closed: an eye's own; else the newer combined one (an avatar's, or VRChat's EyesClosedAmount, which
    // VRCFaceTracking sends for an avatar without eyelid parameters, whatever the gaze is sent in)
    auto closed = [&](int f) {
        if (has(1, f, kLidFresh)) return e.v[1][f];
        const bool a = has(1, OscEyes::kClosedC, kLidFresh), n = has(0, OscEyes::kClosedC, kLidFresh);
        if (a && (!n || e.at[1][OscEyes::kClosedC] >= e.at[0][OscEyes::kClosedC])) return e.v[1][OscEyes::kClosedC];
        return n ? e.v[0][OscEyes::kClosedC] : 0.0f;
    };
    out.leftClosed = closed(OscEyes::kClosedL);
    out.rightClosed = closed(OscEyes::kClosedR);
    out.confidence = 1.0f;
    out.valid = 1;
    return true;
}

// ---- the relay --------------------------------------------------------------------------------------------------

namespace {

struct Want {
    bool on = false;
    int port = kRelayPort, to = kRelayToPort;
};

SRWLOCK g_lock = SRWLOCK_INIT;
Want g_want;
RelayStatus g_status;
volatile LONG g_stop = 0;
HANDLE g_thread = nullptr, g_wake = nullptr;

double Seconds()
{
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}

void NoConnReset(SOCKET s)   // (a datagram to a closed port must not break the socket for what follows)
{
    BOOL off = FALSE;
    DWORD got = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &got, nullptr, nullptr);
}

SOCKET Listen(int port, std::wstring &error)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error = Fmt(L"no socket (%d)", WSAGetLastError());
        return s;
    }
    BOOL excl = TRUE;   // (no other program can take the port over while the relay has it)
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof(excl));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (const sockaddr *)&a, sizeof(a)) != 0) {
        const int e = WSAGetLastError();
        error = e == WSAEADDRINUSE || e == WSAEACCES ? Fmt(L"port %d is in use by another program", port)
                                                     : Fmt(L"port %d can't be opened (%d)", port, e);
        closesocket(s);
        return INVALID_SOCKET;
    }
    DWORD ms = 200;   // (the thread looks at the settings between packets)
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms));
    int buffer = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&buffer, sizeof(buffer));
    NoConnReset(s);
    return s;
}

void Publish(const RelayStatus &st)
{
    AcquireSRWLockExclusive(&g_lock);
    g_status = st;
    ReleaseSRWLockExclusive(&g_lock);
}

DWORD WINAPI RelayThread(LPVOID)
{
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);   // (VRChat's face tracking waits on it)
    SOCKET in = INVALID_SOCKET, out = INVALID_SOCKET;
    int inPort = 0;
    HANDLE map = nullptr;
    VuGazeShare *share = nullptr;
    DWORD lastOpen = 0, lastBind = 0, rateTick = GetTickCount();
    LONG packets = 0, samples = 0;
    OscEyes eyes;
    std::vector<uint8_t> buf(65536);
    RelayStatus st;
    auto closeShare = [&]() {
        if (share) UnmapViewOfFile(share);
        if (map) CloseHandle(map);
        share = nullptr;
        map = nullptr;
    };
    while (!g_stop) {
        AcquireSRWLockShared(&g_lock);
        const Want w = g_want;
        ReleaseSRWLockShared(&g_lock);
        st.on = w.on;
        st.port = w.port;
        st.to = w.to;
        if (!w.on) {
            if (in != INVALID_SOCKET) closesocket(in);
            in = INVALID_SOCKET;
            closeShare();
            eyes = OscEyes();
            lastBind = 0;
            st.listening = st.shared = false;
            st.packetsPerSec = st.eyesPerSec = 0;
            st.error.clear();
            Publish(st);
            WaitForSingleObject(g_wake, 1000);
            continue;
        }
        if (w.port == w.to) {   // (it would pass every packet back to itself, for ever)
            if (in != INVALID_SOCKET) closesocket(in);
            in = INVALID_SOCKET;
            lastBind = 0;
            st.listening = false;
            st.error = Fmt(L"relayPort and relayTo are both %d", w.port);
            Publish(st);
            WaitForSingleObject(g_wake, 1000);
            continue;
        }
        if (in != INVALID_SOCKET && inPort != w.port) {
            closesocket(in);
            in = INVALID_SOCKET;
            lastBind = 0;
        }
        if (in == INVALID_SOCKET) {
            if (lastBind && GetTickCount() - lastBind < 2000) {   // (a port in use: tried again every 2 s)
                WaitForSingleObject(g_wake, 250);
                continue;
            }
            lastBind = GetTickCount();
            std::wstring error;
            in = Listen(w.port, error);
            inPort = w.port;
            st.listening = in != INVALID_SOCKET;
            st.error = error;
            Publish(st);
            if (in == INVALID_SOCKET) continue;
        }
        if (out == INVALID_SOCKET) {
            out = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (out != INVALID_SOCKET) NoConnReset(out);
        }
        if (!share && GetTickCount() - lastOpen > 1000) {   // the DLL's mapping (made when SteamVR starts the compositor)
            lastOpen = GetTickCount();
            map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (g_channelName + VU_GAZE_SUFFIX).c_str());
            share = map ? (VuGazeShare *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VuGazeShare)) : nullptr;
            if (share && (share->magic != kVuGazeMagic || share->size < sizeof(VuGazeShare))) closeShare();
            if (!share) closeShare();
        }
        const int n = recv(in, (char *)buf.data(), (int)buf.size(), 0);
        if (n > 0) {
            if (out != INVALID_SOCKET) {   // first: VRChat waits for it
                sockaddr_in to = {};
                to.sin_family = AF_INET;
                to.sin_port = htons((u_short)w.to);
                to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                sendto(out, (const char *)buf.data(), n, 0, (const sockaddr *)&to, sizeof(to));
            }
            ++packets;
            const double now = Seconds();
            VuGazeSample s;
            if (OscEyesFeed(eyes, buf.data(), (size_t)n, now) && OscEyesSample(eyes, now, s)) {
                ++samples;
                if (share) {
                    s.timestamp = (int64_t)GetTickCount64();
                    InterlockedIncrement((volatile LONG *)&share->seq);   // (a seqlock, as the DLL reads it)
                    MemoryBarrier();
                    memcpy((void *)&share->sample, &s, sizeof(s));
                    MemoryBarrier();
                    InterlockedIncrement((volatile LONG *)&share->seq);
                }
            }
        } else if (n == SOCKET_ERROR) {
            const int e = WSAGetLastError();
            if (e != WSAETIMEDOUT && e != WSAECONNRESET && e != WSAEMSGSIZE && e != WSAEINTR) {
                closesocket(in);   // (opened again at once)
                in = INVALID_SOCKET;
                lastBind = 0;
                Sleep(50);
            }
        }
        const DWORD now = GetTickCount();
        if (now - rateTick >= 1000) {
            st.packetsPerSec = (float)packets * 1000.0f / (float)(now - rateTick);
            st.eyesPerSec = (float)samples * 1000.0f / (float)(now - rateTick);
            st.shared = share != nullptr;
            packets = samples = 0;
            rateTick = now;
            Publish(st);
        }
    }
    if (in != INVALID_SOCKET) closesocket(in);
    if (out != INVALID_SOCKET) closesocket(out);
    closeShare();
    WSACleanup();
    return 0;
}

} // namespace

void RelayStart()
{
    if (g_thread) return;
    g_stop = 0;
    if (!g_wake) g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, RelayThread, nullptr, 0, nullptr);
}

void RelayConfigure(bool on, int port, int to)
{
    AcquireSRWLockExclusive(&g_lock);
    g_want.on = on;
    g_want.port = port > 0 && port < 65536 ? port : kRelayPort;
    g_want.to = to > 0 && to < 65536 ? to : kRelayToPort;
    ReleaseSRWLockExclusive(&g_lock);
    if (g_wake) SetEvent(g_wake);
}

void RelayStop()
{
    if (!g_thread) return;
    g_stop = 1;
    if (g_wake) SetEvent(g_wake);
    WaitForSingleObject(g_thread, 3000);
    CloseHandle(g_thread);
    g_thread = nullptr;
}

RelayStatus RelayGetStatus()
{
    AcquireSRWLockShared(&g_lock);
    RelayStatus s = g_status;
    ReleaseSRWLockShared(&g_lock);
    return s;
}

// ---- self-test --------------------------------------------------------------------------------------------------

namespace {

void PutStr(std::vector<uint8_t> &b, const char *s)
{
    b.insert(b.end(), s, s + strlen(s));
    do b.push_back(0);
    while (b.size() % 4);
}

void PutBe32(std::vector<uint8_t> &b, uint32_t u)
{
    b.push_back((uint8_t)(u >> 24));
    b.push_back((uint8_t)(u >> 16));
    b.push_back((uint8_t)(u >> 8));
    b.push_back((uint8_t)u);
}

std::vector<uint8_t> Msg(const char *addr, std::initializer_list<float> args)
{
    std::vector<uint8_t> b;
    PutStr(b, addr);
    std::string tags = ",";
    tags.append(args.size(), 'f');
    PutStr(b, tags.c_str());
    for (float f : args) {
        uint32_t u;
        memcpy(&u, &f, 4);
        PutBe32(b, u);
    }
    return b;
}

std::vector<uint8_t> Bundle(std::initializer_list<std::vector<uint8_t>> parts)
{
    std::vector<uint8_t> b;
    PutStr(b, "#bundle");
    PutBe32(b, 0);
    PutBe32(b, 1);   // (the time tag "immediately")
    for (const auto &p : parts) {
        PutBe32(b, (uint32_t)p.size());
        b.insert(b.end(), p.begin(), p.end());
    }
    return b;
}

bool Feed(OscEyes &e, const std::vector<uint8_t> &b, double now) { return OscEyesFeed(e, b.data(), b.size(), now); }

// The tangents a sample's direction holds (false: none)
bool Tan(const float *d, float *x, float *y)
{
    if (!(d[2] > 1e-6f)) return false;
    *x = d[0] / d[2];
    *y = d[1] / d[2];
    return true;
}

bool Near(float a, float b, float tol = 1e-4f) { return fabsf(a - b) <= tol; }

int FreeUdpPort()
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(a), port = 0;
    if (s != INVALID_SOCKET && bind(s, (const sockaddr *)&a, sizeof(a)) == 0 && getsockname(s, (sockaddr *)&a, &len) == 0)
        port = ntohs(a.sin_port);
    if (s != INVALID_SOCKET) closesocket(s);
    return port;
}

} // namespace

int RelaySelfTest(std::wstring &report)
{
    int failed = 0;
    auto Check = [&](bool ok, const std::wstring &what) {
        report += Fmt(L"  %ls: %ls\r\n", ok ? L"ok  " : L"FAIL", what.c_str());
        failed += ok ? 0 : 1;
    };
    const float d2r = 0.0174532925f;

    {   // VRChat's own eye tracking addresses, as VRCFaceTracking sends them for an avatar without eye parameters
        OscEyes e;
        const bool fed = Feed(e, Bundle({ Msg("/tracking/eye/LeftRightPitchYaw", { 10.0f, 20.0f, -5.0f, -15.0f }),
                                          Msg("/tracking/eye/EyesClosedAmount", { 0.25f }),
                                          Msg("/avatar/parameters/v2/MouthOpen", { 0.5f }) }), 1.0);
        VuGazeSample s;
        float lx = 0, ly = 0, rx = 0, ry = 0, cx = 0, cy = 0;
        const bool ok = fed && OscEyesSample(e, 1.0, s) && Tan(&s.lx, &lx, &ly) && Tan(&s.rx, &rx, &ry) && !Tan(&s.cx, &cx, &cy);
        Check(ok && Near(lx, tanf(20 * d2r)) && Near(ly, -tanf(10 * d2r)) && Near(rx, tanf(-15 * d2r)) && Near(ry, tanf(5 * d2r)) &&
                  s.valid == 1 && Near(s.leftClosed, 0.25f) && Near(s.rightClosed, 0.25f),
              Fmt(L"VRChat's eye tracking addresses: each eye's pitch and yaw (left %.3f %.3f, right %.3f %.3f), "
                  L"no combined gaze, EyesClosedAmount for both eyes", lx, ly, rx, ry));
    }
    {   // the avatar's parameters, the common way: each eye's x, one y (and a prefix in the address)
        OscEyes e;
        Feed(e, Bundle({ Msg("/avatar/parameters/FT/v2/EyeLeftX", { 0.3f }), Msg("/avatar/parameters/FT/v2/EyeRightX", { 0.25f }),
                         Msg("/avatar/parameters/FT/v2/EyeY", { -0.2f }) }), 2.0);
        VuGazeSample s;
        float lx = 0, ly = 0, rx = 0, ry = 0, cx = 0, cy = 0;
        const bool ok = OscEyesSample(e, 2.0, s) && Tan(&s.lx, &lx, &ly) && Tan(&s.rx, &rx, &ry) && !Tan(&s.cx, &cx, &cy);
        Check(ok && Near(lx, 0.3f) && Near(ly, -0.2f) && Near(rx, 0.25f) && Near(ry, -0.2f) && s.leftClosed == 0 && s.rightClosed == 0,
              L"avatar parameters v2/EyeLeftX, v2/EyeRightX and v2/EyeY: each eye with the shared y, no combined gaze");
    }
    {   // only the combined gaze, the legacy names, and eyelids each way
        OscEyes e;
        Feed(e, Bundle({ Msg("/avatar/parameters/EyesX", { -0.1f }), Msg("/avatar/parameters/EyesY", { 0.15f }),
                         Msg("/avatar/parameters/LeftEyeLidExpanded", { 0.08f }), Msg("/avatar/parameters/v2/EyeLidRight", { 0.75f }) }), 3.0);
        VuGazeSample s;
        float lx = 0, ly = 0, cx = 0, cy = 0;
        const bool ok = OscEyesSample(e, 3.0, s) && !Tan(&s.lx, &lx, &ly) && Tan(&s.cx, &cx, &cy);
        Check(ok && Near(cx, -0.1f) && Near(cy, 0.15f) && Near(s.leftClosed, 0.9f) && Near(s.rightClosed, 0.0f),
              Fmt(L"legacy EyesX and EyesY: the combined gaze alone; LeftEyeLidExpanded 0.08 as %.2f closed (not the combined "
                  L"EyeLidExpanded), v2/EyeLidRight 0.75 as open", s.leftClosed));
    }
    {   // what is not the eyes, or not in floats, or broken
        OscEyes e;
        std::vector<uint8_t> boolMsg;
        PutStr(boolMsg, "/avatar/parameters/v2/EyeLeftX");
        PutStr(boolMsg, ",T");
        std::vector<uint8_t> cut = Msg("/tracking/eye/LeftRightPitchYaw", { 1, 2, 3, 4 });
        cut.resize(cut.size() - 2);
        std::vector<uint8_t> noZero = { '/', 'a', 'b', 'c' }, liar = Bundle({ Msg("/avatar/parameters/v2/EyeX", { 0.5f }) });
        liar[19] = 0xFF;   // (the element's size, far past the end)
        std::vector<uint8_t> deep = Msg("/avatar/parameters/v2/EyeX", { 0.5f });
        for (int i = 0; i < 12; ++i) deep = Bundle({ deep });
        const bool none = !Feed(e, Msg("/avatar/parameters/v2/MouthOpen", { 0.5f }), 1.0) && !Feed(e, boolMsg, 1.0) && !Feed(e, cut, 1.0) &&
                          !Feed(e, noZero, 1.0) && !Feed(e, liar, 1.0) && !Feed(e, deep, 1.0) &&
                          !Feed(e, Msg("/avatar/parameters/v2/EyeX", { NAN }), 1.0) && !Feed(e, Msg("/tracking/eye/LeftRightPitchYaw", { 0, 85, 0, 0 }), 1.0);
        VuGazeSample s;
        Check(none && !OscEyesSample(e, 1.0, s), L"no eyes from other parameters, bools, cut or lying packets, nesting past 8, NaN or 85 degrees");
    }
    {   // the avatar changes: the kind that sent a direction last counts, and an eye's own direction gone stale gives way
        OscEyes e;
        Feed(e, Msg("/avatar/parameters/v2/EyeLeftX", { 0.4f }), 1.0);
        Feed(e, Msg("/avatar/parameters/v2/EyeLeftY", { 0.1f }), 1.0);
        Feed(e, Msg("/tracking/eye/LeftRightPitchYaw", { 0, -10, 0, -10 }), 1.5);
        VuGazeSample a, b;
        float ax = 0, ay = 0, bx = 0, by = 0;
        const bool native = OscEyesSample(e, 1.5, a) && Tan(&a.lx, &ax, &ay) && Near(ax, tanf(-10 * d2r));
        Feed(e, Msg("/avatar/parameters/v2/EyeX", { 0.2f }), 3.0);   // a new avatar: the combined gaze only
        Feed(e, Msg("/avatar/parameters/v2/EyeY", { 0.0f }), 3.0);
        const bool newer = OscEyesSample(e, 3.0, b) && !Tan(&b.lx, &bx, &by) && Tan(&b.cx, &bx, &by) && Near(bx, 0.2f);
        Check(native && newer, Fmt(L"the newer kind counts (VRChat's addresses: left x %.3f), and an avatar's eye directions not sent "
                                   L"for a second next to newer ones are left out (then the combined %.3f alone)", ax, bx));
    }
    {   // the eyelids may come in VRChat's EyesClosedAmount while the gaze comes in the avatar's parameters
        OscEyes e;
        Feed(e, Msg("/avatar/parameters/v2/EyeX", { 0.0f }), 1.0);
        Feed(e, Msg("/avatar/parameters/v2/EyeY", { 0.0f }), 1.0);
        Feed(e, Msg("/tracking/eye/EyesClosedAmount", { 0.95f }), 1.1);
        VuGazeSample s;
        Check(OscEyesSample(e, 1.1, s) && Near(s.leftClosed, 0.95f) && Near(s.rightClosed, 0.95f),
              L"a blink in VRChat's EyesClosedAmount with the gaze in the avatar's parameters");
    }

    {   // the relay itself: packets in on one port, out on another as they came, the eyes into the DLL's mapping
        WSADATA wd;
        WSAStartup(MAKEWORD(2, 2), &wd);
        const std::wstring savedChannel = g_channelName;
        g_channelName = Fmt(L"%ls.relaytest.%lu", VU_CONTROL_NAME, GetCurrentProcessId());
        const DWORD gsize = (DWORD)((sizeof(VuGazeShare) + 4095) & ~4095u);
        HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, gsize, (g_channelName + VU_GAZE_SUFFIX).c_str());
        VuGazeShare *gs = map ? (VuGazeShare *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, gsize) : nullptr;
        if (gs) {   // as the DLL makes it
            memset(gs, 0, sizeof(*gs));
            gs->size = sizeof(VuGazeShare);
            gs->magic = kVuGazeMagic;
        }
        const int port = FreeUdpPort(), to = FreeUdpPort();
        SOCKET vrchat = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP), vrcft = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons((u_short)to);
        const bool bound = vrchat != INVALID_SOCKET && bind(vrchat, (const sockaddr *)&a, sizeof(a)) == 0;
        DWORD ms = 300;
        setsockopt(vrchat, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms));
        RelayStart();
        RelayConfigure(true, port, to);
        RelayStatus st;
        for (int i = 0; i < 100 && !(st = RelayGetStatus()).listening; ++i) Sleep(20);
        Sleep(1100);   // (the thread opens the mapping once a second)
        a.sin_port = htons((u_short)port);
        std::vector<std::vector<uint8_t>> sent;
        for (int i = 0; i < 40; ++i) {   // eyes looking right and down, with other parameters between
            const float yaw = 12.0f + 0.1f * (float)i;
            sent.push_back(Bundle({ Msg("/avatar/parameters/v2/MouthOpen", { 0.01f * (float)i }),
                                    Msg("/tracking/eye/LeftRightPitchYaw", { 6.0f, yaw, 6.0f, yaw - 1.0f }) }));
            sent.push_back(Msg("/avatar/parameters/v2/JawOpen", { 0.02f * (float)i }));
        }
        for (const auto &p : sent) {
            sendto(vrcft, (const char *)p.data(), (int)p.size(), 0, (const sockaddr *)&a, sizeof(a));
            Sleep(2);
        }
        size_t got = 0, same = 0;
        std::vector<uint8_t> buf(65536);
        for (;;) {
            const int n = recv(vrchat, (char *)buf.data(), (int)buf.size(), 0);
            if (n <= 0) break;
            if (got < sent.size() && (size_t)n == sent[got].size() && memcmp(buf.data(), sent[got].data(), (size_t)n) == 0) ++same;
            ++got;
        }
        Check(bound && st.listening && got == sent.size() && same == sent.size(),
              Fmt(L"every packet passed on to VRChat's port as it came, in order (%u of %u sent, %u the same)", (unsigned)got,
                  (unsigned)sent.size(), (unsigned)same));
        VuGazeSample s = {};
        int32_t seq = 0;
        if (gs) {
            seq = gs->seq;
            memcpy(&s, (const void *)&gs->sample, sizeof(s));
        }
        float lx = 0, ly = 0;
        const bool tan = Tan(&s.lx, &lx, &ly);
        const int64_t age = (int64_t)GetTickCount64() - s.timestamp;
        Check(gs && seq == 80 && tan && Near(lx, tanf(15.9f * d2r), 1e-3f) && Near(ly, -tanf(6.0f * d2r), 1e-3f) && age >= 0 && age < 2000,
              Fmt(L"the eyes into the upscaler's mapping, one sample a packet that has them (count %d, left eye %.3f %.3f, %d ms old)",
                  (int)seq / 2, lx, ly, (int)age));
        // a second relay on a port that is taken: it says so
        SOCKET taken = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        a.sin_port = htons((u_short)FreeUdpPort());
        const int takenPort = ntohs(a.sin_port);
        bind(taken, (const sockaddr *)&a, sizeof(a));
        RelayConfigure(true, takenPort, to);
        for (int i = 0; i < 100; ++i) {
            st = RelayGetStatus();
            if (st.port == takenPort && !st.listening && !st.error.empty()) break;
            Sleep(20);
        }
        Check(!st.listening && st.error.find(L"in use") != std::wstring::npos, L"a port in use: \"" + st.error + L"\"");
        // relayTo the port it listens on: it would pass every packet back to itself, so it doesn't listen
        const int loopPort = FreeUdpPort();
        RelayConfigure(true, loopPort, loopPort);
        for (int i = 0; i < 100; ++i) {
            st = RelayGetStatus();
            if (st.port == loopPort && !st.listening && !st.error.empty()) break;
            Sleep(20);
        }
        SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        a.sin_port = htons((u_short)loopPort);
        const bool loopFree = probe != INVALID_SOCKET && bind(probe, (const sockaddr *)&a, sizeof(a)) == 0;
        closesocket(probe);
        Check(!st.listening && loopFree && st.error.find(L"relayTo") != std::wstring::npos,
              L"relayPort and relayTo the same: not listening (\"" + st.error + L"\")");
        // on again, then off: the port is free for another program at once
        RelayConfigure(true, port, to);
        for (int i = 0; i < 100 && !RelayGetStatus().listening; ++i) Sleep(20);
        const bool wasListening = RelayGetStatus().listening;
        RelayConfigure(false, port, to);
        for (int i = 0; i < 100 && RelayGetStatus().on; ++i) Sleep(20);
        probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        a.sin_port = htons((u_short)port);
        const bool portFree = probe != INVALID_SOCKET && bind(probe, (const sockaddr *)&a, sizeof(a)) == 0;
        closesocket(probe);
        Check(wasListening && !RelayGetStatus().on && !RelayGetStatus().listening && portFree,
              L"off: the port is let go (another program can take it at once)");
        RelayStop();
        closesocket(taken);
        closesocket(vrchat);
        closesocket(vrcft);
        if (gs) UnmapViewOfFile(gs);
        if (map) CloseHandle(map);
        g_channelName = savedChannel;
        WSACleanup();
    }
    report += Fmt(L"relay: %d failed\r\n", failed);
    return failed;
}

} // namespace app
