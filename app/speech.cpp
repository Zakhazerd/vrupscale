// Captions for what people say in a VR game (see speech.h).
#include "speech.h"
#include "core.h"
#include "deepl.h"
#include "sound.h"
#include "spcore.h"
#include "trcore.h"
#include "vrlink.h"

#include <winsock2.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <d3d11.h>
#include <dxgi.h>
#include <math.h>
#include <stdio.h>
#include <algorithm>
#include <deque>
#include <map>
#include <vector>

namespace app {

namespace {

// ---- what the threads share -------------------------------------------------------------------------

struct Config {
    bool on = false;
    std::wstring key, source = L"ja", target = L"en-US";   // Translation's
    std::wstring folder;                  // where the runtime and its models are ("": beside the app, else with the settings)
    std::wstring program = L"VRChat.exe"; // whose sound
    std::wstring language;                // the runtime's code for the language spoken ("": from source; "auto": it tells)
    bool speakers = true;                 // tell the speakers apart (a mark in each one's colour)
    bool original = false;                // show what was heard while its translation is on the way
    bool log = false;                     // what was heard and shown, in speech.log next to the settings
    int threads = 2;                      // the runtime's CPU threads
    int pauseMs = 600;                    // a pause this long ends an utterance
    int rows = 3;                         // rows of text in the bar
    int charsPerMinute = 2500;            // at most this much goes to DeepL in a minute
    float down = 16, width = 40;          // the bar: degrees under straight ahead, degrees wide
    float distance = 1.2f;                // ... metres from the eyes
    float textSize = 100;                 // ... its text, percent
    unsigned gen = 0;                     // counts changes of anything but `on`
};

CRITICAL_SECTION g_cs;
bool g_started = false;
Config g_cfg;
SpeechStatus g_status;

struct Job {
    uint32_t id;
    std::wstring text, context;
    DWORD born;
    unsigned gen;
};
struct Result {
    uint32_t id;
    std::wstring text;
};
std::deque<Job> g_jobs;                          // sentences DeepL has yet to be asked for
std::vector<Result> g_results;                   // ... and its answers, for the worker
std::map<std::wstring, std::wstring> g_cache;    // a sentence -> its translation (this run's)
std::wstring g_trouble;                          // the last request's failure ("" after one that worked)
bool g_fatal = false;                            // ... which asking again won't mend (until the key changes)
bool g_limited = false;                          // charsPerMinute is holding sentences back
uint64_t g_sent = 0;

HANDLE g_worker = nullptr, g_http = nullptr, g_wake = nullptr, g_httpWake = nullptr;
volatile LONG g_stop = 0;

struct Lock {
    Lock() { EnterCriticalSection(&g_cs); }
    ~Lock() { LeaveCriticalSection(&g_cs); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};

std::wstring Trimmed(const std::wstring &s)
{
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

void ReadConfig(Config &c)
{
    const Config d;
    auto text = [](const wchar_t *section, const wchar_t *key) { return Trimmed(ReadIniString(section, key)); };
    auto number = [&](const wchar_t *key, float def, float lo, float hi) {
        const std::wstring v = text(L"speech", key);
        const float f = v.empty() ? def : (float)wcstod(v.c_str(), nullptr);
        return f >= lo && f <= hi ? f : def;
    };
    auto flag = [&](const wchar_t *key, bool def) {
        const std::wstring v = text(L"speech", key);
        return v.empty() ? def : v[0] == L'1';
    };
    c.key = text(L"translate", L"deeplKey");
    c.source = text(L"translate", L"source");
    c.target = text(L"translate", L"target");
    if (c.source.empty()) c.source = d.source;
    if (c.target.empty()) c.target = d.target;
    c.folder = text(L"speech", L"folder");
    c.program = text(L"speech", L"program");
    if (c.program.empty()) c.program = d.program;
    c.language = text(L"speech", L"language");
    c.speakers = flag(L"speakers", d.speakers);
    c.original = flag(L"original", d.original);
    c.log = flag(L"log", d.log);
    c.threads = (int)number(L"threads", (float)d.threads, 1, 16);
    c.pauseMs = (int)number(L"pauseMs", (float)d.pauseMs, 200, 3000);
    c.rows = (int)number(L"rows", (float)d.rows, 1, 6);
    c.charsPerMinute = (int)number(L"charsPerMinute", (float)d.charsPerMinute, 100, 100000);
    c.down = number(L"down", d.down, -40, 60);
    c.width = number(L"width", d.width, 10, 90);
    c.distance = number(L"distance", d.distance, 0.3f, 10);
    c.textSize = number(L"textSize", d.textSize, 50, 200);
    wchar_t env[8];
    if (GetEnvironmentVariableW(L"VRUPSCALE_SPEECH_LOG", env, 8)) c.log = true;   // (tests)
}

// Whether the helper process or its session has to start again for the new settings.
bool SameRun(const Config &a, const Config &b)
{
    return a.folder == b.folder && a.program == b.program && a.language == b.language && a.source == b.source && a.speakers == b.speakers &&
           a.threads == b.threads && a.pauseMs == b.pauseMs;
}

// ---- the log ([speech] log=1): what was heard and what was shown ---------------------------------------

FILE *g_log = nullptr;

void LogLine(const wchar_t *fmt, ...)
{
    if (!g_log) return;
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, 2047, fmt, ap);
    va_end(ap);
    buf[2047] = 0;
    char u8[6200];
    const int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, u8, sizeof(u8) - 1, nullptr, nullptr);
    if (n <= 0) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, u8);
    fflush(g_log);
}

void OpenLog(bool on)
{
    if (on == (g_log != nullptr)) return;
    if (!on) {
        fclose(g_log);
        g_log = nullptr;
        return;
    }
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(L"VRUPSCALE_SPEECH_LOG", path, MAX_PATH * 2);
    const std::wstring p = n > 1 && n < MAX_PATH * 2 ? std::wstring(path, n) : DataDir() + L"\\speech.log";
    g_log = _wfopen(p.c_str(), L"wb");
}

// ---- DeepL, on a thread of its own ----------------------------------------------------------------------

DWORD WINAPI HttpThread(LPVOID)
{
    std::deque<std::pair<DWORD, int>> window;   // what went out in the last minute: when, characters
    DWORD backoff = 0, retryAt = 0;
    while (!g_stop) {
        WaitForSingleObject(g_httpWake, 250);
        if (g_stop) break;
        std::vector<Job> batch;
        Config cfg;
        int chars = 0;
        const DWORD now = GetTickCount();
        {
            Lock l;
            cfg = g_cfg;
            if (!cfg.on || !DeepLKeyPlausible(cfg.key) || g_fatal) continue;
            if (retryAt && (int)(now - retryAt) < 0) continue;
            // a sentence nobody waits for any more (said under another setting, or too long ago to caption)
            while (!g_jobs.empty() && (g_jobs.front().gen != cfg.gen || now - g_jobs.front().born > 15000)) g_jobs.pop_front();
            while (!window.empty() && now - window.front().first > 60000) window.pop_front();
            int used = 0;
            for (auto &w : window) used += w.second;
            g_limited = false;
            // sentences said one after another go together; what was said before the first is their context
            while (!g_jobs.empty() && batch.size() < 8) {
                const int n = (int)g_jobs.front().text.size();
                if (used + chars + n > cfg.charsPerMinute && used + chars > 0) {
                    g_limited = true;
                    break;
                }
                chars += n;
                batch.push_back(g_jobs.front());
                g_jobs.pop_front();
            }
        }
        if (batch.empty()) continue;
        std::vector<std::wstring> texts;
        for (const Job &j : batch) texts.push_back(j.text);
        const DeepLResult r = DeepLTranslate(cfg.key, texts, cfg.source, cfg.target, batch[0].context);
        LogLine(L"deepl: %d sentences, %d characters: %ls after %lu ms", (int)batch.size(), chars, r.ok ? L"translated" : r.error.c_str(),
                (unsigned long)(GetTickCount() - now));
        {
            Lock l;
            const bool current = cfg.gen == g_cfg.gen;
            if (r.ok) {
                for (size_t i = 0; i < batch.size(); ++i) {
                    if (!current) continue;
                    if (g_cache.size() > 4000) g_cache.clear();
                    g_cache[batch[i].text] = r.texts[i];
                    g_results.push_back({ batch[i].id, r.texts[i] });
                }
                g_sent += (uint64_t)chars;
                window.push_back({ now, chars });
                g_trouble.clear();
                backoff = 0;
                retryAt = 0;
            } else {
                if (current)
                    for (size_t i = batch.size(); i-- > 0;) g_jobs.push_front(batch[i]);   // asked again, while it is worth it
                g_trouble = r.error;
                g_fatal = r.fatal && current;
                backoff = backoff ? std::min<DWORD>(backoff * 2, 30000) : 3000;
                retryAt = (GetTickCount() + backoff) | 1;
            }
        }
        SetEvent(g_wake);
    }
    return 0;
}

// ---- the runtime's socket: what it sends, read on a thread of its own ---------------------------------

CRITICAL_SECTION g_rxCs;
std::deque<std::string> g_inbox;
volatile LONG g_rxClosed = 0;
volatile LONG g_rxWhy = 0;   // how the receiving ended: WinHTTP's error, or -1 for the runtime's goodbye

DWORD WINAPI ReceiveThread(LPVOID param)
{
    const HINTERNET ws = (HINTERNET)param;
    std::string msg;
    std::vector<char> buf(16384);
    for (;;) {
        DWORD n = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
        const DWORD e = WinHttpWebSocketReceive(ws, buf.data(), (DWORD)buf.size(), &n, &type);
        if (e != NO_ERROR) {
            InterlockedExchange(&g_rxWhy, (LONG)e);
            break;
        }
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            InterlockedExchange(&g_rxWhy, -1);
            break;
        }
        msg.append(buf.data(), n);
        if (msg.size() > (4u << 20)) break;   // (an event is a few kilobytes)
        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
            EnterCriticalSection(&g_rxCs);
            g_inbox.push_back(std::move(msg));
            LeaveCriticalSection(&g_rxCs);
            msg.clear();
            SetEvent(g_wake);
        }
    }
    InterlockedExchange(&g_rxClosed, 1);
    SetEvent(g_wake);
    return 0;
}

// ---- OpenVR's C interface, by slot (as vroverlay.cpp) ---------------------------------------------------

typedef uint64_t Handle;
struct RawM34 { float m[3][4]; };
struct RawTexture { void *handle; int type; int colorSpace; };
enum { kOvCreate = 1, kOvDestroy = 3, kOvErrName = 8, kOvSetWidth = 22, kOvSetTransformDevice = 35, kOvShow = 43, kOvHide = 44, kOvSetTexture = 60 };
enum { kSysDxgiOutput = 8 };
enum { kTexDirectX = 0, kColorGamma = 1, kHmd = 0 };
typedef int(__stdcall *PFN_OvCreate)(const char *key, const char *name, Handle *h);
typedef int(__stdcall *PFN_OvHandle)(Handle);
typedef const char *(__stdcall *PFN_OvErrName)(int);
typedef int(__stdcall *PFN_OvSetWidth)(Handle, float);
typedef int(__stdcall *PFN_OvSetTransformDevice)(Handle, uint32_t device, RawM34 *m);
typedef int(__stdcall *PFN_OvSetTexture)(Handle, RawTexture *t);
typedef void(__stdcall *PFN_SysDxgiOutput)(int32_t *adapterIndex);

constexpr const char *kBarKey = "zakhazerd.vrupscale.captions";
constexpr int kBarPixels = 960;       // the bar's picture: under the 1000 the DLL takes for an eye's
constexpr float kFontPixels = 34;     // its text at textSize 100
constexpr int kAudible = 60;          // a sample this large is sound (16 bits: about -55 dB)
// The sound goes to the runtime in messages of exactly this many samples (40 ms). Its v0.3.0 drops the connection
// at some sequences of messages of unequal length while it tells speakers apart (the same sequence every time;
// seen at a change of speaker); with messages of one length, whichever, it never did.
constexpr size_t kPiece = 640;

template <class T> void SafeRelease(T *&p)
{
    if (p) p->Release();
    p = nullptr;
}

std::wstring ProgramName(const std::wstring &exe)   // "VRChat.exe" -> "VRChat"
{
    const size_t dot = exe.rfind(L'.');
    return dot == std::wstring::npos || dot == 0 ? exe : exe.substr(0, dot);
}

std::wstring Lower(std::wstring s)
{
    for (wchar_t &c : s) c = (wchar_t)towlower(c);
    return s;
}

// The runtime's files under a folder (the archive unpacked as it is, and the models, anywhere up to four folders
// down): its program, the speech model, and the model that tells speakers apart.
void FindFiles(const std::wstring &dir, int depth, std::wstring &exe, std::wstring &model, std::wstring &diar)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = fd.cFileName, path = dir + L"\\" + name, low = Lower(name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (name != L"." && name != L".." && depth < 4) FindFiles(path, depth + 1, exe, model, diar);
            continue;
        }
        if (low == L"nemo-speech.exe") {
            // the CPU build if there are several (the others bring a GPU backend this doesn't use)
            if (exe.empty() || (Lower(path).find(L"cpu") != std::wstring::npos && Lower(exe).find(L"cpu") == std::wstring::npos)) exe = path;
        } else if (low.size() > 5 && low.compare(low.size() - 5, 5, L".gguf") == 0) {
            if (low.find(L"diar") != std::wstring::npos || low.find(L"sortformer") != std::wstring::npos) {
                if (diar.empty()) diar = path;
            } else if (low.find(L"asr") != std::wstring::npos) {
                if (model.empty() || low.find(L"nemotron") != std::wstring::npos) model = path;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// One GET on this computer: the HTTP status, 0 if nothing answered.
int LocalStatus(int port, const wchar_t *path)
{
    int status = 0;
    HINTERNET ses = WinHttpOpen(L"vrupscale", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, 500, 500, 500, 1000);
    HINTERNET con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : nullptr;
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        DWORD code = 0, sz = sizeof(code);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX))
            status = (int)code;
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return status;
}

// A port on this computer nobody listens on right now.
int FreePort()
{
    static bool started = false;
    if (!started) {
        WSADATA d;
        if (WSAStartup(MAKEWORD(2, 2), &d) != 0) return 0;
        started = true;
    }
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int port = 0, len = sizeof(a);
    if (bind(s, (sockaddr *)&a, sizeof(a)) == 0 && getsockname(s, (sockaddr *)&a, &len) == 0) port = ntohs(a.sin_port);
    closesocket(s);
    return port;
}

std::string RandomToken()
{
    unsigned char b[16] = {};
    if (BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        memcpy(b, &t, sizeof(t));
        const DWORD p = GetCurrentProcessId() * 2654435761u;
        memcpy(b + 8, &p, sizeof(p));
    }
    std::string s = "vu";
    char hex[4];
    for (unsigned char c : b) {
        snprintf(hex, sizeof(hex), "%02x", c);
        s += hex;
    }
    return s;
}

// This process's environment with some variables set, as CreateProcess takes it.
std::vector<wchar_t> EnvironmentWith(const std::vector<std::pair<std::wstring, std::wstring>> &set)
{
    std::vector<wchar_t> block;
    if (wchar_t *env = GetEnvironmentStringsW()) {
        for (const wchar_t *p = env; *p; p += wcslen(p) + 1) {
            const std::wstring one = p;
            const size_t eq = one.find(L'=', 1);
            bool replaced = false;
            for (auto &kv : set) replaced = replaced || (eq != std::wstring::npos && _wcsicmp(one.substr(0, eq).c_str(), kv.first.c_str()) == 0);
            if (!replaced) block.insert(block.end(), one.c_str(), one.c_str() + one.size() + 1);
        }
        FreeEnvironmentStringsW(env);
    }
    for (auto &kv : set) {
        const std::wstring one = kv.first + L"=" + kv.second;
        block.insert(block.end(), one.c_str(), one.c_str() + one.size() + 1);
    }
    block.push_back(0);
    return block;
}

// ---- the worker -------------------------------------------------------------------------------------

struct Entry {   // a sentence heard, on its way to the bar or in it
    uint32_t id = 0;
    std::wstring heard, text;
    int speaker = 0;
    bool translated = false;
    DWORD heardAt = 0, shownAt = 0;
};

bool SameLines(const std::vector<CaptionLine> &a, const std::vector<CaptionLine> &b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].text != b[i].text || a[i].speaker != b[i].speaker || a[i].faint != b[i].faint) return false;
    return true;
}

struct Worker {
    unsigned cfgGen = 0;
    Config last;

    // the runtime's files and its process
    bool external = false;   // (tests) VRUPSCALE_SPEECH_URL: something else answers in its place
    std::wstring folder, exe, model, diar;
    DWORD looked = 0;
    HANDLE proc = nullptr, job = nullptr;
    int port = 0;
    std::string token;
    bool ready = false;
    DWORD launchedAt = 0, retryAt = 0, programGone = 0, programLooked = 0;
    bool programThere = false;
    unsigned long soundPid = ~0ul;
    std::wstring runtimeError;

    // its socket
    HINTERNET ses = nullptr, con = nullptr, ws = nullptr;
    HANDLE rx = nullptr;
    DWORD connectTry = 0;
    int connectFails = 0;
    std::wstring sessionError;

    // the sound fed to it
    LARGE_INTEGER freq = {};
    LONGLONG t0 = 0;
    uint64_t fed = 0;
    bool paused = false;
    DWORD lastLoud = 0, lastHeard = 0;
    std::vector<int16_t> recent;   // the last moments of sound not sent (it is quiet), for when there is sound again
    std::vector<int16_t> outbox;   // sound on its way out, until it fills a message (kPiece)

    // what was heard
    SpeechText text;
    std::deque<Entry> entries;
    std::deque<std::wstring> said;   // the last sentences, as DeepL's context for the next

    // the bar
    unsigned vrGen = 0;
    void **ov = nullptr;
    Handle bar = 0;
    DWORD barRefused = 0;
    bool showing = false, placed = false, drawn = false;
    float placedFor[4] = {};
    std::vector<CaptionLine> shown;
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    bool devTried = false;
    ID3D11Texture2D *tex = nullptr;
    int texW = 0, texH = 0;

    Worker()
    {
        QueryPerformanceFrequency(&freq);
        wchar_t url[128];
        const DWORD n = GetEnvironmentVariableW(L"VRUPSCALE_SPEECH_URL", url, 128);
        if (n > 0 && n < 128) {   // only ever on this computer
            const std::wstring u(url, n);
            for (const wchar_t *head : { L"ws://127.0.0.1:", L"ws://localhost:" })
                if (u.rfind(head, 0) == 0) {
                    port = _wtoi(u.c_str() + wcslen(head));
                    external = port > 0;
                    token = "test";
                }
        }
    }

    // ---- the helper process
    void StopHelper()
    {
        CloseSocket();
        if (proc) {
            TerminateProcess(proc, 0);
            WaitForSingleObject(proc, 2000);
            CloseHandle(proc);
            LogLine(L"runtime: stopped");
        }
        if (job) CloseHandle(job);   // (ends the process too, should it still be there)
        proc = job = nullptr;
        ready = false;
    }

    void LookForFiles(const Config &cfg)
    {
        looked = GetTickCount() | 1;
        exe.clear();
        model.clear();
        diar.clear();
        std::vector<std::wstring> places;
        if (!cfg.folder.empty()) places.push_back(cfg.folder);
        else places = { ExeDir() + L"\\speech", DataDir() + L"\\speech" };
        for (const std::wstring &p : places) {
            folder = p;
            FindFiles(p, 0, exe, model, diar);
            if (!exe.empty() && !model.empty()) break;
            exe.clear();
            model.clear();
            diar.clear();
        }
        if (exe.empty()) folder = places[0];
    }

    bool Launch(const Config &cfg)
    {
        port = FreePort();
        token = RandomToken();
        if (!port) {
            runtimeError = L"no free port on this computer for the speech runtime";
            return false;
        }
        const std::wstring bin = exe.substr(0, exe.rfind(L'\\'));
        // its own messages: next to the settings (tests: next to the log they name)
        std::wstring logPath = DataDir() + L"\\speech-runtime.log";
        wchar_t named[MAX_PATH * 2];
        const DWORD nn = GetEnvironmentVariableW(L"VRUPSCALE_SPEECH_LOG", named, MAX_PATH * 2);
        if (nn > 1 && nn < MAX_PATH * 2) {
            const std::wstring test(named, nn);
            const size_t slash = test.find_last_of(L"\\/");
            if (slash != std::wstring::npos) logPath = test.substr(0, slash) + L"\\speech-runtime.log";
        }
        std::wstring cmd = L"\"" + exe + L"\" serve --host 127.0.0.1 --port " + std::to_wstring(port) + L" --no-ui --asr.model.path \"" + model +
                           L"\" --asr.backend.gpu -1 --asr.backend.threads " + std::to_wstring(cfg.threads) +
                           L" --asr.endpointing.enable=true --asr.batching.enabled=false";
        const bool speakers = cfg.speakers && !diar.empty();
        if (speakers) cmd += L" --asr.diar.model_path \"" + diar + L"\"";
        // Its models are the files named here: it must never fetch one itself (its own folder for downloads is
        // pointed at the folder they are in). Idle threads sleep instead of spinning.
        std::vector<wchar_t> env = EnvironmentWith({ { L"NEMO_SPEECH_HTTP_API_KEY", Widen(token.c_str()) },
                                                     { L"NEMO_SPEECH_MODEL_DIR", model.substr(0, model.rfind(L'\\')) },
                                                     { L"OMP_WAIT_POLICY", L"PASSIVE" } });
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        HANDLE out = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) LogLine(L"runtime: its messages can't be kept in %ls (%lu)", logPath.c_str(), GetLastError());
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        if (out != INVALID_HANDLE_VALUE) {
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = si.hStdError = out;
        }
        PROCESS_INFORMATION pi = {};
        std::vector<wchar_t> line(cmd.begin(), cmd.end());
        line.push_back(0);
        // low priority: recognising speech must not take CPU time from the game
        const BOOL ok = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, out != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW | CREATE_SUSPENDED |
                                       CREATE_UNICODE_ENVIRONMENT | BELOW_NORMAL_PRIORITY_CLASS, env.data(), bin.c_str(), &si, &pi);
        const DWORD err = GetLastError();
        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        if (!ok) {
            runtimeError = Fmt(L"the speech runtime didn't start (%lu)", err);
            return false;
        }
        // it ends with this app, whatever happens to the app
        job = CreateJobObjectW(nullptr, nullptr);
        bool tied = false;
        DWORD tieError = 0;
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            tied = SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) && AssignProcessToJobObject(job, pi.hProcess);
            tieError = tied ? 0 : GetLastError();
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        proc = pi.hProcess;
        ready = false;
        launchedAt = GetTickCount();
        runtimeError.clear();
        LogLine(L"runtime: started %ls with %d threads%ls, model %ls", exe.c_str(), cfg.threads, speakers ? L", telling speakers apart" : L"", model.c_str());
        if (!tied) LogLine(L"runtime: not tied to this app's life (%lu); it is ended when the app closes in order", (unsigned long)tieError);
        return true;
    }

    // True once the runtime answers.
    bool EnsureHelper(const Config &cfg)
    {
        if (external) return true;
        const DWORD now = GetTickCount();
        if (proc) {
            if (WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) {
                DWORD code = 0;
                GetExitCodeProcess(proc, &code);
                LogLine(L"runtime: it ended by itself (%lu)", (unsigned long)code);
                CloseSocket();
                CloseHandle(proc);
                if (job) CloseHandle(job);
                proc = job = nullptr;
                ready = false;
                runtimeError = Fmt(L"The speech runtime stopped (%lu); its messages are in speech-runtime.log in the settings folder", (unsigned long)code);
                retryAt = (now + 15000) | 1;
                return false;
            }
            if (ready) return true;
            if (LocalStatus(port, L"/ready") == 200) {
                ready = true;
                LogLine(L"runtime: ready after %lu ms", (unsigned long)(GetTickCount() - launchedAt));
                return true;
            }
            if (now - launchedAt > 180000) {
                StopHelper();
                runtimeError = L"The speech model didn't load in three minutes";
                retryAt = (now + 15000) | 1;
            }
            return false;
        }
        if (retryAt && (int)(now - retryAt) < 0) return false;
        retryAt = 0;
        if (!Launch(cfg)) retryAt = (now + 15000) | 1;
        return false;
    }

    // ---- the socket
    void CloseSocket()
    {
        if (ws) {
            WinHttpWebSocketShutdown(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);   // (says goodbye without waiting for the answer)
            WinHttpCloseHandle(ws);   // (the receiving thread's call fails, and it ends)
        }
        if (rx) {
            WaitForSingleObject(rx, 3000);
            CloseHandle(rx);
        }
        if (con) WinHttpCloseHandle(con);
        if (ses) WinHttpCloseHandle(ses);
        ws = con = ses = nullptr;
        rx = nullptr;
        EnterCriticalSection(&g_rxCs);
        g_inbox.clear();
        LeaveCriticalSection(&g_rxCs);
        text.Reset();
        t0 = 0;
        fed = 0;
        paused = false;
        recent.clear();
        outbox.clear();
    }

    bool Send(const void *data, size_t bytes, bool isText)
    {
        if (!ws) return false;
        return WinHttpWebSocketSend(ws, isText ? WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE : WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                    (void *)data, (DWORD)bytes) == NO_ERROR;
    }

    bool EnsureSocket(const Config &cfg)
    {
        if (ws && !g_rxClosed) return true;
        if (ws) {
            LogLine(L"runtime: the connection closed (%ld)", (long)g_rxWhy);
            CloseSocket();
        }
        const DWORD now = GetTickCount();
        if (connectTry && now - connectTry < 1000) return false;
        connectTry = now | 1;
        ses = WinHttpOpen(L"vrupscale", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (ses) {
            DWORD ms = 2000;
            WinHttpSetOption(ses, WINHTTP_OPTION_CONNECT_TIMEOUT, &ms, sizeof(ms));
            ms = 5000;
            WinHttpSetOption(ses, WINHTTP_OPTION_SEND_TIMEOUT, &ms, sizeof(ms));
            con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
        }
        HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", L"/v1/audio/transcriptions/realtime", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0)
                            : nullptr;
        DWORD status = 0;
        if (req) {
            WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);
            const std::wstring header = L"Authorization: Bearer " + Widen(token.c_str());
            if (WinHttpSendRequest(req, header.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
                DWORD sz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                if (status == 101) ws = WinHttpWebSocketCompleteUpgrade(req, 0);
            }
            WinHttpCloseHandle(req);
        }
        if (!ws) {
            ++connectFails;
            sessionError = Fmt(L"The speech runtime doesn't take the connection (%lu)", (unsigned long)status);
            LogLine(L"runtime: no connection (status %lu, error %lu)", (unsigned long)status, GetLastError());
            CloseSocket();
            return false;
        }
        InterlockedExchange(&g_rxClosed, 0);
        rx = CreateThread(nullptr, 0, ReceiveThread, ws, 0, nullptr);
        // the language spoken: as the settings name it, else Translation's "from" language
        std::wstring language = cfg.language;
        if (language.empty()) language = SpeechLanguageCode(cfg.source);
        else if (Lower(language) == L"auto") language.clear();
        const bool speakers = cfg.speakers && (external || !diar.empty());
        const std::string update = SpeechSessionUpdate(kSoundRate, language, speakers, cfg.pauseMs);
        if (!Send(update.data(), update.size(), true)) {
            CloseSocket();
            return false;
        }
        connectFails = 0;
        sessionError.clear();
        lastLoud = lastHeard = now;
        LogLine(L"runtime: connected; language %ls%ls", language.empty() ? L"told by the runtime" : language.c_str(), speakers ? L", speakers told apart" : L"");
        return true;
    }

    // ---- the sound
    bool SendSound(const int16_t *s, size_t n)
    {
        outbox.insert(outbox.end(), s, s + n);
        size_t at = 0;
        bool ok = true;
        for (; ok && outbox.size() - at >= kPiece; at += kPiece) ok = Send(outbox.data() + at, kPiece * sizeof(int16_t), false);
        outbox.erase(outbox.begin(), outbox.begin() + (ptrdiff_t)std::min(at, outbox.size()));
        return ok;
    }

    // What the program played since the last turn goes to the runtime.
    void Feed()
    {
        static int16_t buf[kSoundRate];
        const size_t n = SoundRead(buf, kSoundRate);
        const DWORD now = GetTickCount();
        const bool loud = SoundPeak(buf, n) >= kAudible;
        if (loud) lastLoud = now;
        // Quiet for a while and nothing being said: the runtime gets no sound, and takes no CPU time, until there
        // is some again. Then it gets the moments before it too, so that a word's start isn't cut off.
        if (!paused && now - lastLoud > 4000 && now - lastHeard > 2500 && text.Pending().empty()) {
            paused = true;
            recent.clear();
            outbox.clear();   // (a rest of silence)
            LogLine(L"sound: quiet; not listening until there is some");
        }
        if (paused) {
            recent.insert(recent.end(), buf, buf + n);
            const size_t keep = (size_t)kSoundRate * 3 / 10;
            if (!loud) {
                if (recent.size() > keep) recent.erase(recent.begin(), recent.end() - (ptrdiff_t)keep);
                return;
            }
            paused = false;
            t0 = 0;
            fed = 0;
            LogLine(L"sound: listening again");
            const std::vector<int16_t> all = std::move(recent);
            recent.clear();
            if (!SendSound(all.data(), all.size())) CloseSocket();
            return;
        }
        if (n && !SendSound(buf, n)) {
            CloseSocket();
            return;
        }
        // A program that plays nothing sends nothing. To the runtime that time is silence all the same: an
        // utterance ends by the pause after it.
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        if (!t0) t0 = t.QuadPart - (LONGLONG)n * freq.QuadPart / kSoundRate;
        fed += n;
        const uint64_t due = (uint64_t)((t.QuadPart - t0) * kSoundRate / freq.QuadPart);
        if (due > fed + (uint64_t)kSoundRate / 4) {
            static const int16_t zeros[kSoundRate] = {};
            const size_t fill = (size_t)std::min<uint64_t>(due - fed - (uint64_t)kSoundRate / 8, (uint64_t)kSoundRate);
            if (!SendSound(zeros, fill)) {
                CloseSocket();
                return;
            }
            fed += fill;
        }
    }

    // ---- what was heard
    void AddSentence(const Sentence &s, const Config &cfg)
    {
        const DWORD now = GetTickCount();
        Entry e;
        e.id = s.id;
        e.heard = s.text;
        e.speaker = s.speaker;
        e.heardAt = now;
        std::wstring context;
        for (const std::wstring &p : said) context += (context.empty() ? L"" : L" ") + p;
        said.push_back(s.text);
        if (said.size() > 2) said.pop_front();
        {
            Lock l;
            auto hit = g_cache.find(s.text);
            if (hit != g_cache.end()) {
                e.text = hit->second;
                e.translated = true;
                e.shownAt = now;
            } else {
                g_jobs.push_back({ s.id, s.text, context, now, cfg.gen });
            }
        }
        LogLine(L"heard %u: \"%ls\"%ls", s.id, s.text.c_str(), e.translated ? L" (translated before)" : L"");
        if (!e.translated) SetEvent(g_httpWake);
        entries.push_back(std::move(e));
        while (entries.size() > 40) entries.pop_front();
    }

    void Events(const Config &cfg)
    {
        std::deque<std::string> in;
        EnterCriticalSection(&g_rxCs);
        in.swap(g_inbox);
        LeaveCriticalSection(&g_rxCs);
        const DWORD now = GetTickCount();
        std::vector<Sentence> done;
        std::vector<SpeakerTag> tags;
        for (const std::string &json : in) {
            SpeechEvent e;
            if (!ParseSpeechEvent(json, e)) continue;
            if (e.kind == SpeechEvent::Delta) {
                if (!e.text.empty()) lastHeard = now;
                text.Delta(e.text, done);
            } else if (e.kind == SpeechEvent::Final) {
                if (!e.text.empty()) lastHeard = now;
                text.Final(e.text, e.words, done, tags);
            } else if (e.kind == SpeechEvent::Error) {
                LogLine(L"runtime: error: %ls", e.text.c_str());
                sessionError = L"The speech runtime: " + e.text;
            }
        }
        for (const SpeakerTag &t : tags)
            for (Entry &e : entries)
                if (e.id == t.id) e.speaker = t.speaker;
        for (const Sentence &s : done) AddSentence(s, cfg);

        std::vector<Result> results;
        {
            Lock l;
            results.swap(g_results);
        }
        for (const Result &r : results)
            for (Entry &e : entries)
                if (e.id == r.id && !e.translated) {
                    e.text = r.text;
                    e.translated = true;
                    e.shownAt = now;
                    LogLine(L"shown %u: \"%ls\" %lu ms after it was heard", e.id, r.text.c_str(), (unsigned long)(now - e.heardAt));
                }
    }

    // The bar's lines right now: a speaker's translated sentences in a row as one line, and a faint line for what
    // is still being said or translated.
    void Lines(const Config &cfg, std::vector<CaptionLine> &lines)
    {
        const DWORD now = GetTickCount();
        for (size_t i = entries.size(); i-- > 0;) {
            const Entry &e = entries[i];
            const bool gone = e.translated ? now - e.shownAt > CaptionHoldMs(e.text) : now - e.heardAt > 20000;
            if (gone) entries.erase(entries.begin() + (ptrdiff_t)i);
        }
        auto faint = [&](const std::wstring &heard, int speaker) {
            const std::wstring t = cfg.original ? heard : L"\x2026";
            if (!lines.empty() && lines.back().faint) {
                if (cfg.original) lines.back().text += L" " + t;
                return;
            }
            lines.push_back({ t, speaker, true });
        };
        for (const Entry &e : entries) {
            if (!e.translated) faint(e.heard, e.speaker);
            else if (!lines.empty() && !lines.back().faint && lines.back().speaker == e.speaker) lines.back().text += L" " + e.text;
            else lines.push_back({ e.text, e.speaker, false });
        }
        const std::wstring pending = text.Pending();
        if (TextWeight(pending) >= 2) faint(pending, 0);
    }

    // ---- the bar
    bool EnsureDevice(VrLinkUse &link)
    {
        if (dev || devTried) return dev != nullptr;
        devTried = true;
        // from System32, never a dxgi.dll that sits next to the exe
        HMODULE d3d = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        PFN_D3D11_CREATE_DEVICE create = d3d ? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d, "D3D11CreateDevice") : nullptr;
        if (!create) return false;
        IDXGIAdapter1 *adapter = nullptr;   // the one the headset is on (SteamVR reads the picture there)
        int32_t index = -1;
        if (void **sys = (void **)link.Interface("FnTable:IVRSystem_026")) ((PFN_SysDxgiOutput)sys[kSysDxgiOutput])(&index);
        if (index >= 0) {
            typedef HRESULT(WINAPI * PFN_CreateFactory1)(REFIID, void **);
            HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            PFN_CreateFactory1 cf = dxgi ? (PFN_CreateFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
            IDXGIFactory1 *f = nullptr;
            if (cf && SUCCEEDED(cf(__uuidof(IDXGIFactory1), (void **)&f))) {
                if (FAILED(f->EnumAdapters1((UINT)index, &adapter))) adapter = nullptr;
                f->Release();
            }
        }
        const HRESULT hr = create(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr,
                                  0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (adapter) adapter->Release();
        if (FAILED(hr)) dev = nullptr, ctx = nullptr;
        return dev != nullptr;
    }

    // Shows these lines (none: hides the bar). False if SteamVR's connection was busy: again in a moment.
    bool SyncBar(const std::vector<CaptionLine> &lines, const Config &cfg)
    {
        if (lines.empty() && !showing) return true;
        {   // showing just this already: SteamVR's connection is left alone
            const float now[4] = { cfg.down, cfg.width, cfg.distance, (float)texH };
            if (showing && drawn && placed && SameLines(lines, shown) && memcmp(now, placedFor, sizeof(now)) == 0) return true;
        }
        VrLinkUse link;
        if (link.busy()) return false;
        if (!link.ok()) {   // SteamVR is gone, and the bar with it
            bar = 0;
            showing = placed = drawn = false;
            return true;
        }
        if (link.generation() != vrGen) {   // a new connection: the bar of the last one is not ours any more
            vrGen = link.generation();
            ov = (void **)link.Interface("FnTable:IVROverlay_028");
            bar = 0;
            showing = placed = drawn = false;
            barRefused = 0;
        }
        if (!ov) return true;
        if (lines.empty()) {
            if (bar) ((PFN_OvHandle)ov[kOvHide])(bar);
            showing = false;
            return true;
        }
        if (!bar) {
            if (barRefused && GetTickCount() - barRefused < 5000) return true;
            Handle h = 0;
            const int e = ((PFN_OvCreate)ov[kOvCreate])(kBarKey, "vrupscale captions", &h);
            if (e != 0 || !h) {
                const char *n = ((PFN_OvErrName)ov[kOvErrName])(e);
                LogLine(L"bar: SteamVR refused it (%ls)", n ? Widen(n).c_str() : L"?");
                barRefused = GetTickCount() | 1;
                return true;
            }
            bar = h;
            barRefused = 0;
            placed = drawn = false;
        }
        if (!EnsureDevice(link)) return true;
        if (!drawn || !SameLines(lines, shown)) {
            const CaptionPicture pic = DrawCaptions(lines, kBarPixels, kFontPixels * cfg.textSize / 100.0f, cfg.rows);
            if (pic.px.empty()) return true;
            if (tex && (texW != pic.w || texH != pic.h)) SafeRelease(tex);
            if (!tex) {
                D3D11_TEXTURE2D_DESC d = {};
                d.Width = (UINT)pic.w;
                d.Height = (UINT)pic.h;
                d.MipLevels = 1;
                d.ArraySize = 1;
                d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex)) || !tex) return true;
                texW = pic.w;
                texH = pic.h;
                placed = false;   // another height: its bottom edge stays where it was
            }
            ctx->UpdateSubresource(tex, 0, nullptr, pic.px.data(), (UINT)pic.w * 4, 0);
            ctx->Flush();
            RawTexture t = { tex, kTexDirectX, kColorGamma };
            ((PFN_OvSetTexture)ov[kOvSetTexture])(bar, &t);
            shown = lines;
            drawn = true;
        }
        const float want[4] = { cfg.down, cfg.width, cfg.distance, (float)texH };
        if (!placed || memcmp(want, placedFor, sizeof(want)) != 0) {
            float metres = 0;
            RawM34 m;
            CaptionPlace(cfg.down, cfg.width, cfg.distance, 0, &metres, m.m);
            CaptionPlace(cfg.down, cfg.width, cfg.distance, 0.5f * metres * (float)texH / (float)texW, &metres, m.m);
            ((PFN_OvSetWidth)ov[kOvSetWidth])(bar, metres);
            ((PFN_OvSetTransformDevice)ov[kOvSetTransformDevice])(bar, kHmd, &m);
            memcpy(placedFor, want, sizeof(want));
            placed = true;
        }
        if (!showing) {
            ((PFN_OvHandle)ov[kOvShow])(bar);
            showing = true;
        }
        return true;
    }

    void DestroyBar()
    {
        if (bar) {
            for (int tries = 0; tries < 40; ++tries) {   // (another thread may be using the connection for a moment)
                VrLinkUse link;
                if (link.busy()) {
                    Sleep(5);
                    continue;
                }
                if (link.ok() && link.generation() == vrGen && ov) ((PFN_OvHandle)ov[kOvDestroy])(bar);
                break;
            }
        }
        bar = 0;
        showing = placed = drawn = false;
        shown.clear();
        SafeRelease(tex);
    }

    // Nothing heard, nothing shown.
    void Quiet(const Config &cfg)
    {
        entries.clear();
        said.clear();
        text.Reset();
        if (showing) SyncBar(std::vector<CaptionLine>(), cfg);
    }

    void SetStatus(SpeechStatus::State state, const std::wstring &line)
    {
        Lock l;
        g_status.state = state;
        g_status.line = line;
    }

    // One turn. Returns how long to wait for the next (ms).
    DWORD Step()
    {
        Config cfg;
        {
            Lock l;
            cfg = g_cfg;
        }
        OpenLog(cfg.on && cfg.log);
        if (!cfg.on) {
            Quiet(cfg);
            DestroyBar();
            SoundStop();
            StopHelper();
            SetStatus(SpeechStatus::Off, std::wstring());
            return 1000;
        }
        const DWORD now = GetTickCount();
        if (cfg.gen != cfgGen) {   // other settings: what is shown was made with the old ones
            const bool same = SameRun(cfg, last);
            cfgGen = cfg.gen;
            last = cfg;
            Quiet(cfg);
            if (!same) {
                StopHelper();
                looked = 0;
                retryAt = 0;
                runtimeError.clear();
            }
        }
        const std::wstring pair = LanguageName(cfg.source) + L" to " + LanguageName(cfg.target), program = ProgramName(cfg.program);
        if (!external) {
            if (!looked || ((exe.empty() || model.empty()) && now - looked > 5000)) LookForFiles(cfg);
            if (exe.empty() || model.empty()) {
                Quiet(cfg);
                SoundStop();
                SetStatus(SpeechStatus::NoFiles, L"Needs NVIDIA's speech runtime and speech model in " + folder + L" (the README says where to get them).");
                return 1000;
            }
        }
        if (!DeepLKeyPlausible(cfg.key)) {
            Quiet(cfg);
            SoundStop();
            StopHelper();
            SetStatus(SpeechStatus::NoKey, L"Needs your DeepL API key (Paste key). What is said goes to DeepL as text from then on.");
            return 1000;
        }
        if (!VrLinkIsOpen()) {
            Quiet(cfg);
            SoundStop();
            StopHelper();
            SetStatus(SpeechStatus::NoSteamVR, pair + L". Starts when SteamVR runs.");
            return 500;
        }
        if (now - programLooked > 1000 || !programThere) {
            programLooked = now;
            programThere = SoundProgramRunning(cfg.program);
        }
        if (!programThere) {
            Quiet(cfg);
            CloseSocket();
            SoundStop();
            if (!programGone) programGone = now | 1;
            if (now - programGone > 30000) StopHelper();   // (kept for a while: the game may only be restarting)
            SetStatus(SpeechStatus::NoProgram, pair + L". Waiting for " + program + L".");
            return 500;
        }
        programGone = 0;
        // the sound is captured once there is someone to hear it: the runtime, with its model loaded
        if (!EnsureHelper(cfg)) {
            SoundStop();
            if (runtimeError.empty()) SetStatus(SpeechStatus::Starting, pair + L". Loading the speech model.");
            else SetStatus(SpeechStatus::Trouble, runtimeError + L". Trying again.");
            return 250;
        }
        if (!EnsureSocket(cfg)) {
            SoundStop();
            if (connectFails > 5) SetStatus(SpeechStatus::Trouble, sessionError + L". Trying again.");
            else SetStatus(SpeechStatus::Starting, pair + L". Loading the speech model.");
            return 250;
        }
        SoundStart(cfg.program);
        const SoundState sound = SoundGetState();
        if (sound.kind == SoundState::Listening && sound.pid != soundPid) {
            soundPid = sound.pid;
            LogLine(L"sound: listening to %ls (process %lu)", cfg.program.c_str(), sound.pid);
        }
        Feed();
        Events(cfg);
        std::vector<CaptionLine> lines;
        Lines(cfg, lines);
        const bool synced = SyncBar(lines, cfg);

        std::wstring trouble;
        bool fatal = false, limited = false;
        uint64_t sent = 0;
        {
            Lock l;
            trouble = g_trouble;
            fatal = g_fatal;
            limited = g_limited;
            sent = g_sent;
        }
        if (!trouble.empty()) SetStatus(SpeechStatus::Trouble, pair + L": " + trouble + (fatal ? L"." : L". Trying again."));
        else if (sound.kind == SoundState::Failed) SetStatus(SpeechStatus::Trouble, pair + L". " + program + L"'s sound: " + sound.error + L". Trying again.");
        else if (!sessionError.empty()) SetStatus(SpeechStatus::Trouble, sessionError + L".");
        else {
            std::wstring line = pair + L" with DeepL. Listening to " + program + Fmt(L", %llu characters sent", (unsigned long long)sent);
            line += limited ? Fmt(L". Holding sentences back: %d characters a minute is the limit.", cfg.charsPerMinute) : L".";
            SetStatus(SpeechStatus::Running, line);
        }
        return synced ? 20 : 5;
    }

    void Shutdown()
    {
        DestroyBar();
        SoundStop();
        StopHelper();
        SafeRelease(ctx);
        SafeRelease(dev);
        OpenLog(false);
    }
};

DWORD WINAPI WorkerThread(LPVOID)
{
    Worker *w = new Worker();
    while (!g_stop) {
        const DWORD wait = w->Step();
        if (g_stop) break;
        WaitForSingleObject(g_wake, wait);
    }
    w->Shutdown();
    delete w;
    return 0;
}

} // namespace

void SpeechStart()
{
    if (g_started) return;
    g_started = true;
    InitializeCriticalSection(&g_cs);
    InitializeCriticalSection(&g_rxCs);
    ReadConfig(g_cfg);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_httpWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_worker = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
    g_http = CreateThread(nullptr, 0, HttpThread, nullptr, 0, nullptr);
}

void SpeechStop()
{
    if (!g_started) return;
    g_stop = 1;
    SetEvent(g_wake);
    SetEvent(g_httpWake);
    for (HANDLE *t : { &g_worker, &g_http }) {
        if (!*t) continue;
        WaitForSingleObject(*t, 12000);   // (a request to DeepL may be under way)
        CloseHandle(*t);
        *t = nullptr;
    }
}

void SpeechSet(bool on)
{
    if (!g_started) return;
    {
        Lock l;
        if (g_cfg.on == on) return;
        g_cfg.on = on;
        if (on) {   // what failed before is tried again
            g_fatal = false;
            g_trouble.clear();
        }
    }
    SetEvent(g_wake);
    SetEvent(g_httpWake);
}

void SpeechReload()
{
    if (!g_started) return;
    Config c;
    ReadConfig(c);
    {
        Lock l;
        const bool text = c.key != g_cfg.key || c.source != g_cfg.source || c.target != g_cfg.target;
        const bool changed = text || !SameRun(c, g_cfg) || c.original != g_cfg.original || c.rows != g_cfg.rows || c.textSize != g_cfg.textSize;
        c.on = g_cfg.on;
        c.gen = g_cfg.gen + (changed ? 1 : 0);
        g_cfg = c;
        if (text) {
            g_cache.clear();
            g_jobs.clear();
            g_results.clear();
            g_fatal = false;
            g_trouble.clear();
        }
    }
    SetEvent(g_wake);
    SetEvent(g_httpWake);
}

SpeechStatus SpeechGetStatus()
{
    if (!g_started) return SpeechStatus();
    Lock l;
    return g_status;
}

bool SpeechWantsLink()
{
    if (!g_started) return false;
    Lock l;
    return g_cfg.on;
}

int SpeechSelfTest(std::wstring &report)
{
    int failed = SpeechCoreSelfTest(report);
    {   // the runtime's files are found in the folder as the archives unpack
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring root = std::wstring(tmp) + Fmt(L"vrupscale-speech-test-%lu", GetCurrentProcessId());
        const std::wstring bin = root + L"\\nemo-speech-0.3.0-windows-x86_64-cpu\\bin", gpu = root + L"\\a-vulkan\\bin", models = root + L"\\models";
        for (const std::wstring &d : { root, root + L"\\nemo-speech-0.3.0-windows-x86_64-cpu", bin, root + L"\\a-vulkan", gpu, models }) CreateDirectoryW(d.c_str(), nullptr);
        const std::wstring files[] = { gpu + L"\\nemo-speech.exe", bin + L"\\nemo-speech.exe", models + L"\\nemotron-3.5-asr-streaming-0.6b.q8_0.gguf",
                                       models + L"\\diar_streaming_sortformer_4spk-v2.q8_0.gguf", models + L"\\readme.txt" };
        for (const std::wstring &f : files) {
            HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        std::wstring exe, model, diar;
        FindFiles(root, 0, exe, model, diar);
        const bool ok = exe == files[1] && model == files[2] && diar == files[3];
        for (const std::wstring &f : files) DeleteFileW(f.c_str());
        for (const std::wstring &d : { models, gpu, root + L"\\a-vulkan", bin, root + L"\\nemo-speech-0.3.0-windows-x86_64-cpu", root }) RemoveDirectoryW(d.c_str());
        report += Fmt(L"  %ls: the runtime's files are found in its folder (the CPU build, the speech model, the speaker model)\r\n", ok ? L"ok  " : L"FAIL");
        failed += ok ? 0 : 1;
    }
    {
        const std::vector<wchar_t> env = EnvironmentWith({ { L"VU_TEST_A", L"1" }, { L"PATH", L"x" } });
        int paths = 0, a = 0;
        for (const wchar_t *p = env.data(); *p; p += wcslen(p) + 1) {
            paths += _wcsnicmp(p, L"PATH=", 5) == 0 ? 1 : 0;
            a += wcscmp(p, L"VU_TEST_A=1") == 0 ? 1 : 0;
        }
        const std::string t1 = RandomToken(), t2 = RandomToken();
        const bool ok = paths == 1 && a == 1 && t1.size() == 34 && t1 != t2 && FreePort() > 1024;
        report += Fmt(L"  %ls: the helper's environment, its key and its port\r\n", ok ? L"ok  " : L"FAIL");
        failed += ok ? 0 : 1;
    }
    return failed;
}

} // namespace app
