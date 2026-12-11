// The DLL's mapping for the gaze the app hands it (gazeshare.h).
#include "gazeshare.h"
#include "core.h"
#include "../src/control_shared.h"

#include <windows.h>
#include <string.h>

namespace app {

namespace {

SRWLOCK g_lock = SRWLOCK_INIT;
HANDLE g_map = nullptr;
VuGazeShare *g_share = nullptr;
DWORD g_lastOpen = 0;
bool g_tried = false;
volatile ULONGLONG g_last[2] = {};   // each origin's last sample (GetTickCount64)

void CloseLocked()
{
    if (g_share) UnmapViewOfFile(g_share);
    if (g_map) CloseHandle(g_map);
    g_share = nullptr;
    g_map = nullptr;
}

// (g_lock held) the DLL's mapping, looked for once a second at most: the DLL makes it when SteamVR starts the compositor
bool OpenLocked()
{
    if (g_share) return true;
    const DWORD t = GetTickCount();
    if (g_tried && t - g_lastOpen < 1000) return false;
    g_tried = true;
    g_lastOpen = t;
    g_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (g_channelName + VU_GAZE_SUFFIX).c_str());
    g_share = g_map ? (VuGazeShare *)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VuGazeShare)) : nullptr;
    if (!g_share || g_share->magic != kVuGazeMagic || g_share->size < sizeof(VuGazeShare)) {
        CloseLocked();
        return false;
    }
    return true;
}

} // namespace

bool GazeShareWrite(const VuGazeSample &sample, uint32_t origin)
{
    VuGazeSample s = sample;
    s.timestamp = (int64_t)GetTickCount64();
    s.origin = origin;
    if (origin < 2) g_last[origin] = (ULONGLONG)s.timestamp;
    AcquireSRWLockExclusive(&g_lock);
    const bool ok = OpenLocked();
    if (ok) {
        InterlockedIncrement((volatile LONG *)&g_share->seq);   // (a seqlock, as the DLL reads it)
        MemoryBarrier();
        memcpy((void *)&g_share->sample, &s, sizeof(s));
        MemoryBarrier();
        InterlockedIncrement((volatile LONG *)&g_share->seq);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

bool GazeShareWanted()
{
    AcquireSRWLockExclusive(&g_lock);
    const uint32_t w = OpenLocked() ? g_share->wanted : 0;
    ReleaseSRWLockExclusive(&g_lock);
    const int32_t age = (int32_t)(GetTickCount() - w);   // (the DLL renews it every 100 ms while it looks)
    return w != 0 && age > -100 && age < 1000;
}

bool GazeShareOpen()
{
    AcquireSRWLockExclusive(&g_lock);
    const bool ok = OpenLocked();
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

unsigned long long GazeShareLastWrite(uint32_t origin) { return origin < 2 ? g_last[origin] : 0; }

void GazeShareClose()
{
    AcquireSRWLockExclusive(&g_lock);
    CloseLocked();
    g_tried = false;
    g_last[0] = g_last[1] = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

} // namespace app
