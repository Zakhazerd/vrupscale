// Speech captions: the plain parts (see spcore.h).
#include "spcore.h"
#include "core.h"
#include "json.h"

#include <objidl.h>
#include <gdiplus.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>
#include <algorithm>

namespace gp = Gdiplus;

namespace app {

namespace {

std::wstring FromUtf8(const std::string &s)
{
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)std::max(0, n), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring Trim(const std::wstring &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (iswspace(s[a]) || s[a] == 0x3000)) ++a;
    while (b > a && (iswspace(s[b - 1]) || s[b - 1] == 0x3000)) --b;
    return s.substr(a, b - a);
}

// A character that is said: a letter or a digit of any writing, not a space or a punctuation mark.
bool IsLetter(wchar_t c)
{
    if (c < 0x80) return iswalnum(c) != 0;
    if (c >= 0x2000 && c <= 0x206F) return false;   // dashes, quotes, the ellipsis
    if (c >= 0x3000 && c <= 0x3004) return false;   // the ideographic space, comma and full stop
    if (c >= 0x3008 && c <= 0x3020) return false;   // corner brackets and the like
    if (c == 0x3030 || c == 0x30FB) return false;   // wavy dash, middle dot
    if (c >= 0xFF00 && c <= 0xFF0F) return false;   // full-width ! " # ... /
    if (c >= 0xFF1A && c <= 0xFF20) return false;   // full-width : ; < = > ? @
    if (c >= 0xFF3B && c <= 0xFF40) return false;
    if (c >= 0xFF5B && c <= 0xFF65) return false;
    if (c == 0x00A0 || c == 0x00A1 || c == 0x00AB || c == 0x00BB || c == 0x00BF || c == 0x00B7) return false;
    return !iswspace(c);
}
int Weight(wchar_t c) { return !IsLetter(c) ? 0 : (c >= 0x2E80 ? 2 : 1); }
int Letters(const std::wstring &s, size_t from = 0, size_t to = std::wstring::npos)
{
    int n = 0;
    for (size_t i = from; i < s.size() && i < to; ++i) n += IsLetter(s[i]) ? 1 : 0;
    return n;
}
bool IsEnder(wchar_t c) { return c == L'!' || c == L'?' || c == 0x3002 || c == 0xFF01 || c == 0xFF1F || c == 0x2026 || c == 0xFF0E; }
bool IsCloser(wchar_t c) { return c == L')' || c == L'"' || c == L'\'' || c == 0x300D || c == 0x300F || c == 0xFF09 || c == 0x201D || c == 0x2019 || c == 0x3011; }
bool IsClause(wchar_t c) { return c == L',' || c == L';' || c == L':' || c == 0x3001 || c == 0xFF0C || c == 0xFF1A || c == 0xFF1B; }

constexpr int kMinCut = 4;       // a sentence handed out while its utterance goes on weighs at least this
constexpr int kMinLetters = 2;   // less than this is a noise, not a sentence
constexpr int kClauseFrom = 40;  // a long utterance without a full stop is cut at a comma after this much ...
constexpr int kLong = 110;       // ... once it weighs this,
constexpr int kVeryLong = 180;   // and anywhere once it weighs this
constexpr int kMinRun = 4;       // fewer letters than this "by another speaker" are a slip of the speaker labels

// Where the sentence that starts at `from` ends (just past it); `from` if it is not complete yet. final: the
// utterance is over, so what is left is a sentence.
size_t NextCut(const std::wstring &t, size_t from, bool final)
{
    int w = 0;
    size_t clause = 0, space = 0;
    for (size_t i = from; i < t.size(); ++i) {
        const wchar_t c = t[i];
        w += Weight(c);
        bool ender = IsEnder(c);
        // a full stop ends a sentence when a space follows it: not in "3.5", and not as the last thing heard so far
        if (c == L'.') ender = i + 1 < t.size() ? iswspace(t[i + 1]) != 0 : final;
        if (ender && w >= kMinCut) {
            size_t e = i + 1;
            while (e < t.size() && (IsEnder(t[e]) || t[e] == L'.' || IsCloser(t[e]))) ++e;
            return e;
        }
        if (IsClause(c) && w >= kClauseFrom) clause = i + 1;
        if (iswspace(c) && w > 0) space = i + 1;
        if (w > kLong && clause) return clause;
        if (w > kVeryLong) return c < 0x2E80 && space > from ? space : i + 1;
    }
    return final ? t.size() : from;
}

int Majority(const std::vector<int> &who, int from, int to)
{
    int count[16] = {};
    for (int i = std::max(0, from); i < to && i < (int)who.size(); ++i)
        if (who[(size_t)i] > 0 && who[(size_t)i] < 16) ++count[who[(size_t)i]];
    int best = 0;
    for (int s = 1; s < 16; ++s)
        if (count[s] > count[best] || (best == 0 && count[s] > 0)) best = s;
    return count[best] > 0 ? best : 0;
}

// Letters not told a speaker take their neighbour's, and a few letters "by someone else" inside one speaker's go to
// that speaker.
void SmoothSpeakers(std::vector<int> &who)
{
    const size_t n = who.size();
    int last = 0;
    for (size_t i = 0; i < n; ++i) {
        if (who[i] > 0) last = who[i];
        else who[i] = last;
    }
    last = 0;
    for (size_t i = n; i-- > 0;) {
        if (who[i] > 0) last = who[i];
        else who[i] = last;
    }
    for (size_t a = 0; a < n;) {
        size_t b = a;
        while (b < n && who[b] == who[a]) ++b;
        if ((int)(b - a) < kMinRun && (a > 0 || b < n)) {
            const int to = a > 0 ? who[a - 1] : who[b];
            for (size_t i = a; i < b; ++i) who[i] = to;
        }
        a = b;
    }
}

std::string JsonWord(const std::wstring &s)   // letters, digits and '-' only (language codes)
{
    std::string o;
    for (wchar_t c : s)
        if (c < 0x80 && (iswalnum(c) || c == L'-')) o += (char)c;
    return o;
}

} // namespace

// ---- the runtime's events ---------------------------------------------------------------------------

bool ParseSpeechEvent(const std::string &json, SpeechEvent &e)
{
    e = SpeechEvent();
    JVal root;
    if (!Parse(json, root) || root.kind != JVal::Obj) return false;
    JVal *type = root.Find("type");
    if (!type || type->kind != JVal::Str) return false;
    const std::string &t = type->raw;
    auto ends = [&](const char *tail) {
        const size_t n = strlen(tail);
        return t.size() >= n && t.compare(t.size() - n, n, tail) == 0;
    };
    if (JVal *a = root.Find("audio_processed"))
        if (a->kind == JVal::Num) e.audio = strtod(a->raw.c_str(), nullptr);
    if (t == "session.created" || t == "session.updated") {
        e.kind = SpeechEvent::Session;
    } else if (ends("transcription.delta")) {
        e.kind = SpeechEvent::Delta;
        if (JVal *d = root.Find("delta"))
            if (d->kind == JVal::Str) e.text = FromUtf8(Unescape(d->raw));
    } else if (ends("transcription.completed")) {
        e.kind = SpeechEvent::Final;
        if (JVal *d = root.Find("transcript"))
            if (d->kind == JVal::Str) e.text = FromUtf8(Unescape(d->raw));
        if (JVal *ws = root.Find("words")) {
            if (ws->kind == JVal::Arr)
                for (JVal &w : ws->items) {
                    if (w.kind != JVal::Obj) continue;
                    SpeechWord word;
                    if (JVal *x = w.Find("word"))
                        if (x->kind == JVal::Str) word.text = FromUtf8(Unescape(x->raw));
                    if (JVal *x = w.Find("speaker"))
                        if (x->kind == JVal::Num) word.speaker = atoi(x->raw.c_str());
                    e.words.push_back(std::move(word));
                }
        }
    } else if (t == "error") {
        e.kind = SpeechEvent::Error;
        JVal *m = root.Find("message");
        if (!m)
            if (JVal *inner = root.Find("error"))
                if (inner->kind == JVal::Obj) m = inner->Find("message");
        if (m && m->kind == JVal::Str) e.text = FromUtf8(Unescape(m->raw));
    }
    return true;
}

std::string SpeechSessionUpdate(int sampleRate, const std::wstring &language, bool speakers, int endpointMs)
{
    char head[160];
    snprintf(head, sizeof(head), "{\"type\":\"session.update\",\"session\":{\"sample_rate\":%d,\"automatic_punctuation\":true,\"word_timestamps\":true",
             sampleRate);
    std::string s = head;
    const std::string lang = JsonWord(language);
    if (!lang.empty()) s += ",\"language\":\"" + lang + "\"";
    if (speakers) s += ",\"speaker_diarization\":true";
    if (endpointMs > 0) s += ",\"endpointing_ms\":" + std::to_string(endpointMs);
    return s + "}}";
}

std::wstring SpeechLanguageCode(const std::wstring &source)
{
    std::wstring lang, region;
    for (size_t i = 0; i < source.size(); ++i) {
        const wchar_t c = source[i];
        if (c == L'-' || c == L'_') {
            for (size_t k = i + 1; k < source.size() && iswalpha(source[k]); ++k) region += (wchar_t)towupper(source[k]);
            break;
        }
        if (iswalpha(c)) lang += (wchar_t)towlower(c);
    }
    // the codes the model was trained with (its language prompts)
    static const wchar_t *const kKnown[] = {
        L"ja-JP", L"en-US", L"en-GB", L"ko-KR", L"zh-CN", L"zh-TW", L"de-DE", L"fr-FR", L"fr-CA", L"es-ES", L"es-US", L"it-IT", L"pt-BR", L"pt-PT",
        L"ru-RU", L"nl-NL", L"pl-PL", L"tr-TR", L"sv-SE", L"da-DK", L"fi-FI", L"nb-NO", L"cs-CZ", L"uk-UA", L"hi-IN", L"th-TH", L"vi-VN", L"id-ID",
        L"ar-AR", L"el-GR", L"he-IL", L"hu-HU", L"ro-RO", L"bg-BG", L"sk-SK", L"sl-SI", L"hr-HR", L"lt-LT", L"lv-LV", L"et-EE", L"ms-MY",
    };
    if (lang == L"no") lang = L"nb";
    const std::wstring full = lang + L"-" + region;
    const wchar_t *first = nullptr;
    for (const wchar_t *k : kKnown) {
        if (!region.empty() && full == k) return k;
        if (!first && lang.size() == 2 && wcsncmp(k, lang.c_str(), 2) == 0 && k[2] == L'-') first = k;
    }
    return first ? first : std::wstring();
}

// ---- utterances into sentences -----------------------------------------------------------------------

int TextWeight(const std::wstring &s)
{
    int w = 0;
    for (wchar_t c : s) w += Weight(c);
    return w;
}

void SpeechText::Reset()
{
    utt_.clear();
    cut_ = 0;
    out_.clear();
}

std::wstring SpeechText::Pending() const { return Trim(utt_.substr(std::min(cut_, utt_.size()))); }

void SpeechText::Delta(const std::wstring &piece, std::vector<Sentence> &done)
{
    utt_ += piece;
    for (;;) {
        const size_t e = NextCut(utt_, cut_, false);
        if (e <= cut_) break;
        Sentence s;
        s.text = Trim(utt_.substr(cut_, e - cut_));
        const int from = Letters(utt_, 0, cut_), n = Letters(s.text);
        cut_ = e;
        if (n < kMinLetters) continue;
        s.id = next_++;
        out_.push_back({ s.id, from, from + n });
        done.push_back(std::move(s));
    }
}

void SpeechText::Final(const std::wstring &text, const std::vector<SpeechWord> &words, std::vector<Sentence> &done, std::vector<SpeakerTag> &tags)
{
    // who said each letter of the utterance
    const int total = Letters(text);
    std::vector<int> who;
    who.reserve((size_t)total);
    for (const SpeechWord &w : words)
        for (int n = Letters(w.text); n > 0; --n) who.push_back(w.speaker);
    who.resize((size_t)total, 0);
    SmoothSpeakers(who);

    for (const Out &o : out_) tags.push_back({ o.id, Majority(who, o.from, o.to) });

    // what was not handed out yet: from the first letter after the sentences that were
    const int had = Letters(utt_, 0, cut_);
    size_t at = 0;
    for (int seen = 0; at < text.size() && seen < had; ++at) seen += IsLetter(text[at]) ? 1 : 0;
    while (at < text.size() && !IsLetter(text[at])) ++at;
    int letter = std::min(had, total);
    while (at < text.size()) {
        // as far as the same speaker goes
        const int speaker = letter < total ? who[(size_t)letter] : 0;
        size_t end = at;
        int l = letter;
        for (; end < text.size(); ++end) {
            if (!IsLetter(text[end])) continue;
            if (l < total && who[(size_t)l] != speaker) break;
            ++l;
        }
        const std::wstring part = text.substr(at, end - at);
        for (size_t a = 0; a < part.size();) {
            const size_t e = NextCut(part, a, true);
            Sentence s;
            s.text = Trim(part.substr(a, e - a));
            a = e;
            if (Letters(s.text) < kMinLetters) continue;
            s.id = next_++;
            s.speaker = speaker;
            done.push_back(std::move(s));
        }
        at = end;
        letter = l;
    }
    Reset();
}

// ---- the caption bar ---------------------------------------------------------------------------------

uint32_t SpeakerColour(int speaker)
{
    static const uint32_t kColours[8] = { 0x6cc4ffu, 0xffc857u, 0x7be0a0u, 0xff8fb8u, 0xc9a2ffu, 0xff9a62u, 0x5ee6e0u, 0xe8e36au };
    return speaker <= 0 ? 0xb8bec8u : kColours[(speaker - 1) & 7];
}

uint32_t CaptionHoldMs(const std::wstring &text)
{
    const int ms = 3000 + 60 * TextWeight(text);
    return (uint32_t)std::max(5000, std::min(12000, ms));
}

void CaptionPlace(float downDeg, float widthDeg, float distance, float rise, float *widthMetres, float m[3][4])
{
    const float a = downDeg * 3.14159265f / 180.0f, c = cosf(a), s = sinf(a);
    // right, up, back (towards the eyes), place: the bar's middle is `distance` away, `downDeg` under straight
    // ahead (the head looks along -z, y is up), and tilted to face the eyes
    const float t[3][4] = { { 1, 0, 0, 0 }, { 0, c, s, -distance * s + rise * c }, { 0, -s, c, -distance * c - rise * s } };
    memcpy(m, t, sizeof(t));
    if (widthMetres) *widthMetres = 2.0f * distance * tanf(0.5f * widthDeg * 3.14159265f / 180.0f);
}

CaptionPicture DrawCaptions(const std::vector<CaptionLine> &lines, int width, float fontPx, int maxRows)
{
    CaptionPicture out;
    if (lines.empty() || width < 64 || maxRows < 1) return out;
    width = std::min(width, 990);
    fontPx = std::max(10.0f, std::min(fontPx, 90.0f));

    gp::FontFamily semi(L"Segoe UI Semibold"), segoe(L"Segoe UI");
    const gp::FontFamily *family = semi.IsAvailable() ? &semi : (segoe.IsAvailable() ? &segoe : gp::FontFamily::GenericSansSerif());
    gp::Font font(family, fontPx, gp::FontStyleRegular, gp::UnitPixel);
    gp::StringFormat fmt;
    fmt.SetTrimming(gp::StringTrimmingEllipsisWord);
    gp::Bitmap probe(8, 8, PixelFormat32bppARGB);
    gp::Graphics pg(&probe);
    pg.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
    const float lineH = ceilf(font.GetHeight(&pg)), pad = roundf(0.45f * fontPx), dot = roundf(0.36f * fontPx), gap = roundf(0.38f * fontPx);
    const float textW = (float)width - 2 * pad - dot - gap;
    if (textW < 4 * fontPx) return out;

    // the newest lines that fit
    std::vector<int> rows(lines.size(), 1);
    int total = 0;
    size_t first = lines.size();
    while (first > 0) {
        const CaptionLine &l = lines[first - 1];
        gp::RectF bounds;
        INT chars = 0, filled = 0;
        pg.MeasureString(l.text.c_str(), -1, &font, gp::RectF(0, 0, textW, 100000.0f), &fmt, &bounds, &chars, &filled);
        int r = std::max(1, (int)filled);
        if (total == 0) r = std::min(r, maxRows);   // (a line longer than the bar shows its start)
        if (total + r > maxRows) break;
        rows[first - 1] = r;
        total += r;
        --first;
    }
    out.lines = (int)(lines.size() - first);
    out.w = width;
    out.h = (int)(total * lineH + 2 * pad);
    out.px.assign((size_t)out.w * out.h, 0);
    {
        gp::Bitmap bmp(out.w, out.h, out.w * 4, PixelFormat32bppARGB, (BYTE *)out.px.data());
        gp::Graphics g(&bmp);
        g.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
        g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
        const float r = std::min(0.55f * fontPx, 0.5f * out.h - 1), w = (float)out.w - 1, h = (float)out.h - 1;
        gp::GraphicsPath panel;
        panel.AddArc(0.0f, 0.0f, 2 * r, 2 * r, 180, 90);
        panel.AddArc(w - 2 * r, 0.0f, 2 * r, 2 * r, 270, 90);
        panel.AddArc(w - 2 * r, h - 2 * r, 2 * r, 2 * r, 0, 90);
        panel.AddArc(0.0f, h - 2 * r, 2 * r, 2 * r, 90, 90);
        panel.CloseFigure();
        gp::SolidBrush back(gp::Color(200, 10, 11, 14));
        g.FillPath(&back, &panel);
        float y = pad;
        for (size_t i = first; i < lines.size(); ++i) {
            const CaptionLine &l = lines[i];
            const uint32_t sc = SpeakerColour(l.speaker);
            gp::SolidBrush mark(gp::Color(l.faint ? 150 : 255, (BYTE)(sc >> 16), (BYTE)(sc >> 8), (BYTE)sc));
            g.FillEllipse(&mark, pad, y + 0.5f * (lineH - dot) + 0.04f * fontPx, dot, dot);
            gp::SolidBrush ink(l.faint ? gp::Color(170, 225, 228, 235) : gp::Color(255, 255, 255, 255));
            g.DrawString(l.text.c_str(), -1, &font, gp::RectF(pad + dot + gap, y, textW, rows[i] * lineH + 1), &fmt, &ink);
            y += rows[i] * lineH;
        }
        g.Flush();
    }
    return out;
}

// ---- sound -------------------------------------------------------------------------------------------

void Downsample3::Run(const int16_t *in, size_t n, std::vector<int16_t> &out)
{
    // a 33-tap low-pass at 7.2 kHz (of 48): a sinc under a Hamming window
    static float h[33];
    static bool made = false;
    if (!made) {
        const double fc = 7200.0 / 48000.0;
        double sum = 0;
        for (int k = 0; k < 33; ++k) {
            const double x = k - 16, s = x == 0 ? 2 * fc : sin(2 * 3.14159265358979 * fc * x) / (3.14159265358979 * x);
            const double v = s * (0.54 - 0.46 * cos(2 * 3.14159265358979 * k / 32.0));
            h[k] = (float)v;
            sum += v;
        }
        for (float &v : h) v = (float)(v / sum);
        made = true;
    }
    std::vector<int16_t> buf(tail, tail + 32);
    buf.insert(buf.end(), in, in + n);
    for (size_t i = 0; i < n; ++i) {
        if (phase == 0) {
            float acc = 0;
            for (int k = 0; k < 33; ++k) acc += h[k] * (float)buf[i + 32 - (size_t)k];
            out.push_back((int16_t)std::max(-32768.0f, std::min(32767.0f, roundf(acc))));
        }
        phase = (phase + 1) % 3;
    }
    memcpy(tail, buf.data() + n, sizeof(tail));
}

int SoundPeak(const int16_t *s, size_t n)
{
    int peak = 0;
    for (size_t i = 0; i < n; ++i) peak = std::max(peak, abs((int)s[i]));
    return peak;
}

// ---- self-test ---------------------------------------------------------------------------------------

namespace {

struct Check {
    std::wstring &report;
    int failed = 0, count = 0;
    void operator()(bool ok, const wchar_t *what, const std::wstring &detail = std::wstring())
    {
        ++count;
        if (!ok) ++failed;
        report += Fmt(L"  %ls: %ls%ls%ls\r\n", ok ? L"ok  " : L"FAIL", what, detail.empty() ? L"" : L" - ", detail.c_str());
    }
};

std::wstring Join(const std::vector<Sentence> &v)
{
    std::wstring s;
    for (const Sentence &x : v) s += Fmt(L"[%d:%ls]", x.speaker, x.text.c_str());
    return s;
}

} // namespace

int SpeechCoreSelfTest(std::wstring &report)
{
    Check check{ report };

    {   // the runtime's events, as it sends them
        SpeechEvent e;
        bool ok = ParseSpeechEvent("{\"audio_processed\":1.53,\"delta\":\" is any\",\"event_id\":\"event_12\",\"type\":\"conversation.item.input_audio_transcription.delta\"}", e);
        check(ok && e.kind == SpeechEvent::Delta && e.text == L" is any" && fabs(e.audio - 1.53) < 1e-6, L"event: a piece of an utterance");
        ok = ParseSpeechEvent("{\"audio_processed\":8.73,\"event_id\":\"e\",\"transcript\":\"\\u3053\\u3093\\u306b\\u3061\\u306f\\u3002\",\"type\":"
                              "\"conversation.item.input_audio_transcription.completed\",\"words\":[{\"confidence\":1,\"end\":8.08,\"speaker\":2,"
                              "\"start\":7.84,\"word\":\"\\u3053\"},{\"word\":\"\\u3093\",\"speaker\":2}]}", e);
        check(ok && e.kind == SpeechEvent::Final && e.text == L"\x3053\x3093\x306b\x3061\x306f\x3002" && e.words.size() == 2 && e.words[0].speaker == 2 &&
              e.words[1].text == L"\x3093", L"event: an utterance with its words");
        ok = ParseSpeechEvent("{\"type\":\"error\",\"message\":\"no diarizer loaded\",\"code\":\"invalid_argument\"}", e);
        check(ok && e.kind == SpeechEvent::Error && e.text == L"no diarizer loaded", L"event: an error");
        ok = ParseSpeechEvent("{\"type\":\"session.created\",\"session\":{\"sample_rate\":16000}}", e);
        check(ok && e.kind == SpeechEvent::Session, L"event: the session");
        check(!ParseSpeechEvent("not json", e) && ParseSpeechEvent("{\"type\":\"input_audio_buffer.committed\"}", e) && e.kind == SpeechEvent::Other,
              L"event: anything else is passed over");
        const std::string up = SpeechSessionUpdate(16000, L"ja-JP", true, 600);
        JVal root;
        check(Parse(up, root) && up.find("\"language\":\"ja-JP\"") != std::string::npos && up.find("\"speaker_diarization\":true") != std::string::npos &&
              up.find("\"endpointing_ms\":600") != std::string::npos && SpeechSessionUpdate(16000, L"", false, 0).find("language") == std::string::npos,
              L"the session's settings");
        check(SpeechLanguageCode(L"ja") == L"ja-JP" && SpeechLanguageCode(L"en-US") == L"en-US" && SpeechLanguageCode(L"EN") == L"en-US" &&
              SpeechLanguageCode(L"en-GB") == L"en-GB" && SpeechLanguageCode(L"zh") == L"zh-CN" && SpeechLanguageCode(L"pt-PT") == L"pt-PT" &&
              SpeechLanguageCode(L"xx").empty() && SpeechLanguageCode(L"").empty(), L"language codes for the runtime");
    }

    {   // sentences come out as they are complete
        SpeechText t;
        std::vector<Sentence> done;
        std::vector<SpeakerTag> tags;
        const wchar_t *pieces[] = { L"about", L" fif", L"teen", L"?", L" I", L" think", L".", L" Most of them", L" are watching" };
        std::wstring seen;
        for (const wchar_t *p : pieces) {
            t.Delta(p, done);
            seen += Fmt(L"%d", (int)done.size());
        }
        check(done.size() == 2 && done[0].text == L"about fifteen?" && done[1].text == L"I think." && seen == L"000111122" &&
              t.Pending() == L"Most of them are watching", L"sentences are handed out as they end", Join(done) + L" " + seen);
        std::vector<SpeechWord> words;
        for (const wchar_t *w : { L"about", L"fifteen?", L"I", L"think." }) words.push_back({ w, 2 });
        for (const wchar_t *w : { L"Most", L"of", L"them", L"are", L"watching", L"the", L"concert" }) words.push_back({ w, 1 });
        const size_t before = done.size();
        t.Final(L"about fifteen? I think. Most of them are watching the concert", words, done, tags);
        check(done.size() == before + 1 && done.back().text == L"Most of them are watching the concert" && done.back().speaker == 1 && tags.size() == 2 &&
              tags[0].id == done[0].id && tags[0].speaker == 2 && tags[1].speaker == 2 && t.Pending().empty(),
              L"the rest comes when the utterance ends, with who spoke", Join(done));
    }
    {   // Japanese: full stops and question marks of its own, a short interjection kept with what follows
        SpeechText t;
        std::vector<Sentence> done;
        std::vector<SpeakerTag> tags;
        t.Delta(L"\x3048\xff1f", done);                                      // え？
        const size_t early = done.size();
        t.Delta(L"\x672c\x5f53\x3067\x3059\x304b\xff1f\x3059\x3054\x3044", done);   // 本当ですか？すごい
        check(early == 0 && done.size() == 1 && done[0].text == L"\x3048\xff1f\x672c\x5f53\x3067\x3059\x304b\xff1f" && t.Pending() == L"\x3059\x3054\x3044",
              L"Japanese sentences", Join(done));
        t.Final(L"\x3048\xff1f\x672c\x5f53\x3067\x3059\x304b\xff1f\x3059\x3054\x3044\x3067\x3059\x306d\x3002", {}, done, tags);
        check(done.size() == 2 && done[1].text == L"\x3059\x3054\x3044\x3067\x3059\x306d\x3002" && done[1].speaker == 0 && tags.size() == 1 && tags[0].speaker == 0,
              L"Japanese: the rest, no speakers told", Join(done));
    }
    {   // two people in one utterance: split where the other takes over; a slip of the labels doesn't split
        SpeechText t;
        std::vector<Sentence> done;
        std::vector<SpeakerTag> tags;
        std::vector<SpeechWord> words = { { L"where", 1 }, { L"is", 2 }, { L"the", 1 }, { L"exit", 1 }, { L"behind", 2 }, { L"the", 2 }, { L"red", 2 }, { L"door", 2 } };
        t.Final(L"where is the exit behind the red door", words, done, tags);
        check(done.size() == 2 && done[0].text == L"where is the exit" && done[0].speaker == 1 && done[1].text == L"behind the red door" && done[1].speaker == 2,
              L"an utterance by two speakers is split between them", Join(done));
        done.clear();
        t.Final(L"3.5 metres. Uh", { { L"3.5", 1 }, { L"metres.", 1 }, { L"Uh", 1 } }, done, tags);
        check(done.size() == 2 && done[0].text == L"3.5 metres." && done[1].text == L"Uh", L"a decimal point is no full stop", Join(done));
        done.clear();
        t.Final(L"a", {}, done, tags);
        t.Final(L"", {}, done, tags);
        check(done.empty(), L"a single letter and an empty utterance are no sentences");
    }
    {   // a long utterance without a full stop is not held back for ever
        SpeechText t;
        std::vector<Sentence> done;
        std::wstring said;
        for (int i = 0; i < 14; ++i) {
            const std::wstring piece = Fmt(L" and then we went to room number %d,", i);
            said += piece;
            t.Delta(piece, done);
        }
        bool commas = !done.empty();
        int most = 0;
        for (const Sentence &s : done) {
            commas = commas && s.text.back() == L',';
            most = std::max(most, TextWeight(s.text));
        }
        check(commas && most <= kLong + 40 && TextWeight(t.Pending()) <= kLong + 40, L"a long utterance is cut at commas", Fmt(L"%d pieces, longest %d", (int)done.size(), most));
        SpeechText u;
        done.clear();
        std::wstring kana;
        for (int i = 0; i < 120; ++i) kana += (wchar_t)(0x3042 + i % 40);
        u.Delta(kana, done);
        check(!done.empty() && TextWeight(done[0].text) <= kVeryLong + 2, L"... and anywhere if it has none");
    }
    check(TextWeight(L"Hello, world") == 10 && TextWeight(L"\x3053\x3093\x306b\x3061\x306f\x3002") == 10 && TextWeight(L" ...?!") == 0, L"the weight of a text");

    {   // the bar's place and picture
        float w = 0, m[3][4];
        float up[3][4];
        CaptionPlace(16, 40, 1.2f, 0.1f, nullptr, up);
        CaptionPlace(16, 40, 1.2f, 0, &w, m);
        const float moved[3] = { up[0][3] - m[0][3], up[1][3] - m[1][3], up[2][3] - m[2][3] };
        const float len = sqrtf(m[1][3] * m[1][3] + m[2][3] * m[2][3]);
        // its back (third column) points from the bar to the eyes
        const float toEyes[3] = { -m[0][3] / len, -m[1][3] / len, -m[2][3] / len };
        check(fabsf(len - 1.2f) < 1e-4f && m[1][3] < 0 && m[2][3] < 0 && fabsf(w - 2 * 1.2f * tanf(20 * 3.14159265f / 180)) < 1e-4f &&
              fabsf(m[0][2] - toEyes[0]) + fabsf(m[1][2] - toEyes[1]) + fabsf(m[2][2] - toEyes[2]) < 1e-4f && m[0][0] == 1 && m[1][1] > 0.9f &&
              fabsf(moved[0] - 0.1f * m[0][1]) + fabsf(moved[1] - 0.1f * m[1][1]) + fabsf(moved[2] - 0.1f * m[2][1]) < 1e-5f,
              L"the bar's place: under straight ahead, facing the eyes", Fmt(L"%.3f m wide at %.3f %.3f %.3f", w, m[0][3], m[1][3], m[2][3]));
        check(CaptionHoldMs(L"Yes.") == 5000 && CaptionHoldMs(std::wstring(400, L'a')) == 12000 && CaptionHoldMs(std::wstring(60, L'a')) == 3000 + 60 * 60,
              L"how long a caption stays");

        std::vector<CaptionLine> lines = { { L"Where is the exit?", 1, false }, { L"Behind the red door on the second floor.", 2, false }, { L"\x2026", 0, true } };
        const CaptionPicture p = DrawCaptions(lines, 960, 34, 3);
        int inked = 0, clear = 0, marked[3] = {};
        const uint32_t c1 = SpeakerColour(1), c2 = SpeakerColour(2);
        for (uint32_t px : p.px) {
            const uint32_t a = px >> 24, rgb = px & 0xffffff;
            if (a == 255 && rgb == 0xffffff) ++inked;
            if (a == 0) ++clear;
            if (a == 255 && rgb == c1) ++marked[1];
            if (a == 255 && rgb == c2) ++marked[2];
        }
        check(p.w == 960 && p.h > 3 * 34 && p.h < 200 && p.lines == 3 && inked > 300 && clear > 0 && clear < 1200 && marked[1] > 40 && marked[2] > 40 &&
              (p.px[(size_t)(p.h / 2) * p.w + p.w - 4] >> 24) > 150,
              L"the bar's picture: a dark panel, white text, a mark in each speaker's colour",
              Fmt(L"%dx%d, %d white, %d clear, marks %d %d", p.w, p.h, inked, clear, marked[1], marked[2]));
        lines.insert(lines.begin(), { L"An older line that no longer fits once the long one below needs two rows of the bar.", 1, false });
        lines[2].text = L"Behind the red door on the second floor, past the stage and up the stairs.";
        const CaptionPicture q = DrawCaptions(lines, 960, 34, 3);
        check(q.lines == 2 && q.h == p.h, L"more text than fits: the newest lines stay", Fmt(L"%d lines, %d high", q.lines, q.h));
        check(DrawCaptions({}, 960, 34, 3).px.empty() && DrawCaptions(lines, 2000, 34, 3).w == 990, L"no lines: no picture; never 1000 pixels wide");
    }

    {   // 48 kHz to 16 kHz: a 1 kHz tone comes through, a 12 kHz tone (which would fold down to 4 kHz) does not
        auto level = [](double hz) {
            Downsample3 d;
            std::vector<int16_t> in(4800), out;
            for (size_t i = 0; i < in.size(); ++i) in[i] = (int16_t)lround(12000 * sin(2 * 3.14159265358979 * hz * (double)i / 48000.0));
            d.Run(in.data(), 1000, out);   // in pieces, as it arrives
            d.Run(in.data() + 1000, 1, out);
            d.Run(in.data() + 1001, 3799, out);
            double sum = 0;
            for (size_t i = 100; i < out.size(); ++i) sum += (double)out[i] * out[i];
            return std::make_pair(out.size(), sqrt(sum / (double)(out.size() - 100)));
        };
        const auto low = level(1000), high = level(12000);
        check(low.first == 1600 && fabs(low.second - 12000 / sqrt(2.0)) < 400 && high.second < 150, L"48 kHz sound to 16 kHz",
              Fmt(L"%d samples, 1 kHz at %.0f, 12 kHz at %.0f", (int)low.first, low.second, high.second));
        const int16_t quiet[4] = { 3, -40, 12, 0 };
        check(SoundPeak(quiet, 4) == 40 && SoundPeak(quiet, 0) == 0, L"the loudest sample");
    }

    report += Fmt(L"speech core: %d checks, %d failed\r\n", check.count, check.failed);
    return check.failed;
}

} // namespace app
