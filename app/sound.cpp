// The sound one program plays (see sound.h).
#include "sound.h"
#include "core.h"
#include "spcore.h"

#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <deque>
#include <vector>

#ifndef AUDCLNT_STREAMFLAGS_LOOPBACK
#define AUDCLNT_STREAMFLAGS_LOOPBACK 0x00020000
#endif
#ifndef AUDCLNT_STREAMFLAGS_EVENTCALLBACK
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif

namespace app {

// IActivateAudioInterfaceAsyncOperation (mmdeviceapi.h; declared here so that an older MinGW-w64 without it
// builds this too). Not in the unnamed namespace below: there the compiler takes an interface nothing in this
// file implements for one that nothing implements at all, and drops the calls through it (GCC at -O2).
struct VuActivateOp : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetActivateResult(HRESULT *result, IUnknown **iface) = 0;
};

namespace {

// ---- Windows' process loopback (audioclientactivationparams.h and mmdeviceapi.h) ---------------------------

struct VuLoopbackParams {            // AUDIOCLIENT_ACTIVATION_PARAMS
    int32_t activationType;          // 1: AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK
    uint32_t targetProcessId;
    int32_t mode;                    // 0: PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE
};
static_assert(sizeof(VuLoopbackParams) == 12, "AUDIOCLIENT_ACTIVATION_PARAMS");

const GUID kIidHandler = { 0x41d949ab, 0x9862, 0x444a, { 0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb } };   // IActivateAudioInterfaceCompletionHandler
const GUID kIidAgile = { 0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 } };     // IAgileObject
const GUID kIidAudioClient = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
const GUID kIidCaptureClient = { 0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 } };

// Told when the activation is done (on a thread of Windows'). It has to be "agile": usable from any thread.
// (No virtual destructor: it would sit in the method table before ActivateCompleted.)
struct ActivateHandler final : public IUnknown {
    LONG refs = 1;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~ActivateHandler() { CloseHandle(done); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, kIidHandler) || IsEqualGUID(iid, kIidAgile)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }
    virtual HRESULT STDMETHODCALLTYPE ActivateCompleted(VuActivateOp *)
    {
        SetEvent(done);
        return S_OK;
    }
};
typedef HRESULT(WINAPI *PFN_ActivateAsync)(const wchar_t *path, REFIID iid, PROPVARIANT *params, IUnknown *handler, VuActivateOp **op);

// ---- shared with the readers ---------------------------------------------------------------------------------

CRITICAL_SECTION g_cs;
bool g_csMade = false;
std::deque<int16_t> g_samples;
SoundState g_state;
std::wstring g_name;
HANDLE g_thread = nullptr, g_quit = nullptr;

struct Lock {
    Lock() { EnterCriticalSection(&g_cs); }
    ~Lock() { LeaveCriticalSection(&g_cs); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};

void SetState(SoundState::Kind kind, const std::wstring &error = std::wstring(), unsigned long pid = 0)
{
    Lock l;
    g_state.kind = kind;
    g_state.error = error;
    g_state.pid = pid;
}

void Push(const int16_t *s, size_t n)
{
    Lock l;
    g_samples.insert(g_samples.end(), s, s + n);
    const size_t most = (size_t)kSoundRate * 5;
    if (g_samples.size() > most) g_samples.erase(g_samples.begin(), g_samples.begin() + (ptrdiff_t)(g_samples.size() - most));
}

unsigned long FindProgram(const std::wstring &exe)
{
    unsigned long pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e = {};
    e.dwSize = sizeof(e);
    if (Process32FirstW(snap, &e)) {
        do {
            if (_wcsicmp(e.szExeFile, exe.c_str()) == 0) {
                pid = e.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &e));
    }
    CloseHandle(snap);
    return pid;
}

template <class T> void SafeRelease(T *&p)
{
    if (p) p->Release();
    p = nullptr;
}

// Captures the program's sound until it closes (true), the capture fails (false, with why) or g_quit is set.
bool Capture(unsigned long pid, std::wstring &error)
{
    HMODULE mm = LoadLibraryExW(L"mmdevapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_ActivateAsync activate = mm ? (PFN_ActivateAsync)GetProcAddress(mm, "ActivateAudioInterfaceAsync") : nullptr;
    if (!activate) {
        error = L"this Windows can't hand over one program's sound";
        return false;
    }
    VuLoopbackParams params = { 1, (uint32_t)pid, 0 };
    PROPVARIANT pv;
    memset(&pv, 0, sizeof(pv));
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = (BYTE *)&params;
    ActivateHandler *handler = new ActivateHandler();
    VuActivateOp *op = nullptr;
    IUnknown *unk = nullptr;
    IAudioClient *client = nullptr;
    IAudioCaptureClient *cap = nullptr;
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool ok = false, started = false;
    do {
        HRESULT hr = activate(L"VAD\\Process_Loopback", kIidAudioClient, &pv, handler, &op);
        if (FAILED(hr) || !op) {
            error = Fmt(L"Windows didn't hand over the program's sound (0x%08lx)", (unsigned long)hr);
            break;
        }
        if (WaitForSingleObject(handler->done, 5000) != WAIT_OBJECT_0) {
            error = L"Windows didn't answer the request for the program's sound";
            break;
        }
        HRESULT result = E_FAIL;
        hr = op->GetActivateResult(&result, &unk);
        if (FAILED(hr) || FAILED(result) || !unk || FAILED(unk->QueryInterface(kIidAudioClient, (void **)&client)) || !client) {
            error = Fmt(L"Windows didn't hand over the program's sound (0x%08lx)", (unsigned long)(FAILED(hr) ? hr : result));
            break;
        }
        // 16 kHz mono straight from Windows; failing that, 48 kHz stereo brought down here
        WAVEFORMATEX fmt = {};
        fmt.wFormatTag = WAVE_FORMAT_PCM;
        fmt.wBitsPerSample = 16;
        const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                            AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        const int tries[2][2] = { { kSoundRate, 1 }, { 48000, 2 } };
        hr = E_FAIL;
        for (int t = 0; t < 2 && FAILED(hr); ++t) {
            fmt.nSamplesPerSec = (DWORD)tries[t][0];
            fmt.nChannels = (WORD)tries[t][1];
            fmt.nBlockAlign = (WORD)(fmt.nChannels * 2);
            fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000 /* 200 ms */, 0, &fmt, nullptr);
        }
        if (FAILED(hr) || FAILED(hr = client->SetEventHandle(ready)) || FAILED(hr = client->GetService(kIidCaptureClient, (void **)&cap)) || !cap ||
            FAILED(hr = client->Start())) {
            error = Fmt(L"the program's sound couldn't be captured (0x%08lx)", (unsigned long)hr);
            break;
        }
        started = true;
        SetState(SoundState::Listening, std::wstring(), pid);
        Downsample3 down;
        std::vector<int16_t> mono, out;
        ok = true;
        DWORD looked = GetTickCount();
        for (;;) {
            HANDLE hs[2] = { g_quit, ready };
            if (WaitForMultipleObjects(2, hs, FALSE, 500) == WAIT_OBJECT_0) break;
            bool lost = false;
            for (;;) {
                UINT32 next = 0;
                hr = cap->GetNextPacketSize(&next);
                if (FAILED(hr)) {
                    lost = true;
                    break;
                }
                if (next == 0) break;
                BYTE *data = nullptr;
                UINT32 frames = 0;
                DWORD bufFlags = 0;
                hr = cap->GetBuffer(&data, &frames, &bufFlags, nullptr, nullptr);
                if (FAILED(hr)) {
                    lost = true;
                    break;
                }
                if (hr == S_OK && frames) {
                    const int16_t *s = (const int16_t *)data;
                    mono.assign(frames, 0);
                    if (!(bufFlags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                        if (fmt.nChannels == 1) memcpy(mono.data(), s, frames * sizeof(int16_t));
                        else
                            for (UINT32 i = 0; i < frames; ++i) mono[i] = (int16_t)(((int)s[2 * i] + (int)s[2 * i + 1]) / 2);
                    }
                    if (fmt.nSamplesPerSec == (DWORD)kSoundRate) Push(mono.data(), mono.size());
                    else {
                        out.clear();
                        down.Run(mono.data(), mono.size(), out);
                        Push(out.data(), out.size());
                    }
                }
                cap->ReleaseBuffer(frames);
            }
            // Is the program still there? From the list of running programs: no handle to it is ever opened.
            const bool look = lost || GetTickCount() - looked > 1000;
            if (look) {
                looked = GetTickCount();
                const bool there = FindProgram(g_name) == pid;
                if (lost && there) {
                    ok = false;
                    error = Fmt(L"the program's sound stopped coming (0x%08lx)", (unsigned long)hr);
                }
                if (lost || !there) break;
            }
        }
    } while (false);
    if (started) client->Stop();
    SafeRelease(cap);
    SafeRelease(client);
    SafeRelease(unk);
    SafeRelease(op);
    handler->Release();
    CloseHandle(ready);
    return ok;
}

// (tests) The WAV file as if the program played it, once, at its own speed.
bool PlayFile(const std::wstring &path, std::wstring &error)
{
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        error = L"the test's sound file can't be opened";
        return false;
    }
    std::vector<uint8_t> all;
    uint8_t buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) all.insert(all.end(), buf, buf + n);
    fclose(f);
    // "RIFF" size "WAVE", then chunks: "fmt " (format 1, 1 channel, 16000 Hz, 16 bits) and "data"
    size_t at = 12, data = 0, dataLen = 0;
    bool right = false;
    while (at + 8 <= all.size()) {
        uint32_t len;
        memcpy(&len, &all[at + 4], 4);
        if (memcmp(&all[at], "fmt ", 4) == 0 && at + 24 <= all.size()) {
            uint16_t tag, ch, bits;
            uint32_t rate;
            memcpy(&tag, &all[at + 8], 2);
            memcpy(&ch, &all[at + 10], 2);
            memcpy(&rate, &all[at + 12], 4);
            memcpy(&bits, &all[at + 22], 2);
            right = tag == 1 && ch == 1 && rate == (uint32_t)kSoundRate && bits == 16;
        } else if (memcmp(&all[at], "data", 4) == 0) {
            data = at + 8;
            dataLen = std::min<size_t>(len, all.size() - data);
            break;
        }
        at += 8 + (size_t)len + (len & 1);
    }
    if (!right || !data) {
        error = L"the test's sound file isn't 16 kHz mono 16-bit";
        return false;
    }
    SetState(SoundState::Listening, std::wstring(), 0);
    const size_t total = dataLen / 2;
    LARGE_INTEGER freq, t0, t;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    size_t sent = 0;
    while (WaitForSingleObject(g_quit, 20) != WAIT_OBJECT_0) {
        QueryPerformanceCounter(&t);
        const size_t due = std::min(total, (size_t)((t.QuadPart - t0.QuadPart) * kSoundRate / freq.QuadPart));
        if (due > sent) {
            Push((const int16_t *)&all[data + sent * 2], due - sent);
            sent = due;
        }
    }
    return true;
}

DWORD WINAPI CaptureThread(LPVOID)
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring name;
    {
        Lock l;
        name = g_name;
    }
    wchar_t wav[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(L"VRUPSCALE_SPEECH_WAV", wav, MAX_PATH * 2);
    while (WaitForSingleObject(g_quit, 0) != WAIT_OBJECT_0) {
        std::wstring error;
        if (n > 0 && n < MAX_PATH * 2) {
            if (!PlayFile(std::wstring(wav, n), error)) {
                SetState(SoundState::Failed, error);
                WaitForSingleObject(g_quit, 3000);
            }
            continue;
        }
        const unsigned long pid = FindProgram(name);
        if (!pid) {
            SetState(SoundState::NoProgram);
            WaitForSingleObject(g_quit, 1500);
            continue;
        }
        if (Capture(pid, error)) {
            SetState(SoundState::NoProgram);
        } else {
            SetState(SoundState::Failed, error);
            WaitForSingleObject(g_quit, 3000);
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
    SetState(SoundState::Stopped);
    return 0;
}

} // namespace

bool SoundProgramRunning(const std::wstring &exeName)
{
    wchar_t wav[4];
    if (GetEnvironmentVariableW(L"VRUPSCALE_SPEECH_WAV", wav, 4)) return true;
    return FindProgram(exeName) != 0;
}

void SoundStop()
{
    if (!g_thread) return;
    SetEvent(g_quit);
    WaitForSingleObject(g_thread, 8000);
    CloseHandle(g_thread);
    CloseHandle(g_quit);
    g_thread = g_quit = nullptr;
    Lock l;
    g_samples.clear();
    g_state = SoundState();
}

void SoundStart(const std::wstring &exeName)
{
    if (!g_csMade) {
        InitializeCriticalSection(&g_cs);
        g_csMade = true;
    }
    if (g_thread) {
        bool same;
        {
            Lock l;
            same = _wcsicmp(g_name.c_str(), exeName.c_str()) == 0;
        }
        if (same) return;
        SoundStop();
    }
    {
        Lock l;
        g_name = exeName;
        g_samples.clear();
        g_state = SoundState();
        g_state.kind = SoundState::NoProgram;
    }
    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, CaptureThread, nullptr, 0, nullptr);
}

SoundState SoundGetState()
{
    if (!g_csMade) return SoundState();
    Lock l;
    return g_state;
}

size_t SoundRead(int16_t *out, size_t max)
{
    if (!g_csMade) return 0;
    Lock l;
    const size_t n = std::min(max, g_samples.size());
    std::copy(g_samples.begin(), g_samples.begin() + (ptrdiff_t)n, out);
    g_samples.erase(g_samples.begin(), g_samples.begin() + (ptrdiff_t)n);
    return n;
}

} // namespace app
