// The translation feature's plain computation (see trcore.h).
#include "trcore.h"
#include "core.h"

#include <objidl.h>
#include <gdiplus.h>
#include <math.h>
#include <algorithm>

namespace gp = Gdiplus;

namespace app {

// ---- text ---------------------------------------------------------------------------------------

namespace {

bool IsKana(wchar_t c) { return c >= 0x3041 && c <= 0x30FA; }   // hiragana and katakana (not the long-vowel mark or the dot)
bool IsHan(wchar_t c) { return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xF900 && c <= 0xFAFF); }
bool IsHangul(wchar_t c) { return c >= 0xAC00 && c <= 0xD7AF; }
// written without spaces between words: Chinese characters, kana, their punctuation, full-width forms
bool NoSpaces(wchar_t c) { return IsHan(c) || (c >= 0x3000 && c <= 0x30FF) || (c >= 0xFF00 && c <= 0xFFEF); }
bool EndsSentence(wchar_t c) { return c == L'.' || c == L'!' || c == L'?' || c == 0x3002 || c == 0xFF01 || c == 0xFF1F; }

// What the recogniser makes of lines, frames and tiles: characters that are a few strokes or a box
// (one, two, three, ten, mouth, day, field, eye, work, river, and the katakana and hiragana alike).
bool Noise(wchar_t c)
{
    static const wchar_t kNoise[] = L"\x4E00\x4E8C\x4E09\x5341\x53E3\x65E5\x7530\x76EE\x5DE5\x5DDD\x4E28"
                                    L"\x30CF\x30CB\x30ED\x30A8\x30C8\x30A4\x30CE\x30D8\x304F\x3078\x3044\x308A\x3057\x3064\x3007\x25CB\x30FC\x30FB";
    for (const wchar_t *p = kNoise; *p; ++p)
        if (*p == c) return true;
    return false;
}

struct Line {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::wstring text;
    float H() const { return y1 - y0; }
};

void AppendJoined(std::wstring &to, const std::wstring &more)
{
    if (!to.empty() && !more.empty() && !NoSpaces(to.back()) && !NoSpaces(more.front()) && to.back() != L' ') to += L' ';
    to += more;
}

} // namespace

std::vector<TextBlock> GroupText(const OcrPage &page, int picW, int picH, const std::wstring &)
{
    std::vector<Line> lines;
    for (const OcrLine &ol : page.lines) {
        Line l;
        bool first = true;
        for (const OcrWord &w : ol.words) {
            if (w.w <= 0 || w.h <= 0) continue;
            if (first) {
                l.x0 = w.x; l.y0 = w.y; l.x1 = w.x + w.w; l.y1 = w.y + w.h;
                first = false;
            } else {
                l.x0 = std::min(l.x0, w.x); l.y0 = std::min(l.y0, w.y);
                l.x1 = std::max(l.x1, w.x + w.w); l.y1 = std::max(l.y1, w.y + w.h);
            }
            AppendJoined(l.text, w.text);
        }
        if (!first && l.H() >= 4) lines.push_back(l);
    }
    std::sort(lines.begin(), lines.end(), [](const Line &a, const Line &b) { return a.y0 != b.y0 ? a.y0 < b.y0 : a.x0 < b.x0; });

    struct Blk {
        std::vector<int> ix;
        float x0, y0, x1, y1;
        std::wstring text;
    };
    std::vector<Blk> blocks;
    for (int i = 0; i < (int)lines.size(); ++i) {
        const Line &l = lines[i];
        int best = -1;
        float bestGap = 1e9f;
        for (int k = 0; k < (int)blocks.size(); ++k) {
            const Line &p = lines[blocks[k].ix.back()];
            const float h = 0.5f * (p.H() + l.H()), gap = l.y0 - p.y1, ratio = l.H() / p.H();
            if (gap < -0.4f * h || gap > 0.75f * h || ratio < 0.65f || ratio > 1.55f) continue;
            const float overlap = std::min(l.x1, p.x1) - std::max(l.x0, p.x0);
            if (!(overlap >= 0.5f * std::min(l.x1 - l.x0, p.x1 - p.x0) || fabsf(l.x0 - p.x0) < h)) continue;
            if (gap < bestGap) {
                bestGap = gap;
                best = k;
            }
        }
        if (best < 0) {
            blocks.push_back({ { i }, l.x0, l.y0, l.x1, l.y1, l.text });
            continue;
        }
        Blk &b = blocks[best];
        const Line &p = lines[b.ix.back()];
        // the line before runs to the block's right edge and doesn't end a sentence: the sentence goes on
        const bool goesOn = p.x1 >= b.x1 - 1.5f * p.H() && !(p.text.empty() || EndsSentence(p.text.back()));
        if (goesOn) AppendJoined(b.text, l.text);
        else b.text += L"\n" + l.text;
        b.ix.push_back(i);
        b.x0 = std::min(b.x0, l.x0); b.y0 = std::min(b.y0, l.y0);
        b.x1 = std::max(b.x1, l.x1); b.y1 = std::max(b.y1, l.y1);
    }

    std::vector<TextBlock> out;
    const float a = page.angle * 0.01745329252f, ca = cosf(a), sa = sinf(a);
    for (const Blk &b : blocks) {
        TextBlock t;
        t.text = b.text;
        // the recogniser's boxes are in the picture turned upright about its centre: turn the centre back
        const float dx = 0.5f * (b.x0 + b.x1) - 0.5f * picW, dy = 0.5f * (b.y0 + b.y1) - 0.5f * picH;
        t.cx = 0.5f * picW + dx * ca - dy * sa;
        t.cy = 0.5f * picH + dx * sa + dy * ca;
        t.w = b.x1 - b.x0;
        t.h = b.y1 - b.y0;
        t.angle = page.angle;
        std::vector<float> hs;
        for (int i : b.ix) hs.push_back(lines[i].H());
        std::sort(hs.begin(), hs.end());
        t.lineH = hs[hs.size() / 2];
        t.lines = (int)b.ix.size();
        out.push_back(t);
    }
    return out;
}

bool WorthTranslating(const std::wstring &text, const std::wstring &lang)
{
    int kana = 0, han = 0, hangul = 0, letters = 0, solid = 0, run = 0, longest = 0;
    for (wchar_t c : text) {
        const bool cjk = IsKana(c) || IsHan(c);
        if (IsKana(c)) ++kana;
        if (IsHan(c)) ++han;
        if (IsHangul(c)) ++hangul;
        if (cjk && !Noise(c)) ++solid;
        if (iswalpha(c) && !cjk && !IsHangul(c)) {
            ++letters;
            longest = std::max(longest, ++run);
        } else {
            run = 0;
        }
    }
    const wchar_t l0 = lang.empty() ? L'e' : towlower(lang[0]), l1 = lang.size() > 1 ? towlower(lang[1]) : 0;
    // (at least one character that is more than strokes: "entrance" is written with "mouth")
    if (l0 == L'j' && l1 == L'a') return kana + han >= 2 && solid >= 1;
    if (l0 == L'z' && l1 == L'h') return han >= 2 && solid >= 1;
    if (l0 == L'k' && l1 == L'o') return hangul >= 2;
    return letters >= 3 && longest >= 2;
}

float TextSimilarity(const std::wstring &a0, const std::wstring &b0)
{
    const std::wstring a = a0.substr(0, 200), b = b0.substr(0, 200);
    if (a == b) return 1.0f;
    const size_t n = a.size(), m = b.size();
    if (!n || !m) return 0.0f;
    std::vector<int> prev(m + 1), cur(m + 1);
    for (size_t j = 0; j <= m; ++j) prev[j] = (int)j;
    for (size_t i = 1; i <= n; ++i) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= m; ++j)
            cur[j] = std::min({ prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1) });
        prev.swap(cur);
    }
    return 1.0f - (float)prev[m] / (float)std::max(n, m);
}

namespace {
bool IsDigit(wchar_t c) { return (c >= L'0' && c <= L'9') || (c >= 0xFF10 && c <= 0xFF19); }
// The text with each number replaced by one 0, and the numbers themselves (in plain digits) if asked for.
std::wstring SplitNumbers(const std::wstring &s, std::vector<std::wstring> *numbers)
{
    std::wstring out;
    for (size_t i = 0; i < s.size();) {
        if (!IsDigit(s[i])) {
            out += s[i++];
            continue;
        }
        std::wstring n;
        for (; i < s.size() && IsDigit(s[i]); ++i) n += (wchar_t)(s[i] >= 0xFF10 ? s[i] - 0xFF10 + L'0' : s[i]);
        out += L'0';
        if (numbers) numbers->push_back(n);
    }
    return out;
}

// One character for each set the recogniser takes for one another from one reading of a sign to
// the next; 0 for what comes and goes between readings (spaces, light punctuation). Measured with
// Windows' Japanese recognition on signs shifted by parts of a pixel: the long-vowel mark and the
// hyphen, voiced and plain kana (da / ta, zu / su), kana and the kanji of the same strokes (ni /
// two, ro / mouth) and the colon made up most of what differed.
wchar_t FoldForComparison(wchar_t c)
{
    if (c == L' ' || c == 0x3000 || c == 0x3001 || c == 0x3002 || c == 0x30FB || c == L',' || c == L'.' || c == L':' || c == 0xFF1A || c == L'\'' ||
        c == 0x2032 || c == L'^')
        return 0;
    if (c == 0x30FC || c == L'-' || c == L'_' || c == 0x4E00 || (c >= 0x2010 && c <= 0x2015) || c == 0x2212 || c == 0xFF0D || c == 0xFF70 || c == 0x2500)
        return L'-';   // the long-vowel mark, dashes, the kanji "one"
    // kanji with the strokes of a kana: two, mouth, power, evening, eight, work, divination, talent, thousand, three
    static const wchar_t kLike[][2] = { { 0x4E8C, 0x306B }, { 0x53E3, 0x308D }, { 0x529B, 0x304B }, { 0x5915, 0x305F }, { 0x516B, 0x306F },
                                        { 0x5DE5, 0x3048 }, { 0x535C, 0x3068 }, { 0x624D, 0x304A }, { 0x5343, 0x3061 }, { 0x4E09, 0x307F } };
    for (const auto &k : kLike)
        if (c == k[0]) return k[1];
    if (c >= 0x30A1 && c <= 0x30F6) c = (wchar_t)(c - 0x60);   // katakana as hiragana (he and ri are the same shapes)
    if (c >= 0x304C && c <= 0x3062 && !(c & 1)) return (wchar_t)(c - 1);                   // ga .. di as ka .. chi
    if (c == 0x3065 || c == 0x3067 || c == 0x3069) return (wchar_t)(c - 1);                // du, de, do
    if (c >= 0x306F && c <= 0x307D) return (wchar_t)(c - (c - 0x306F) % 3);                // ba, pa .. bo, po as ha .. ho
    if (c == 0x3094) return 0x3046;                                                        // vu
    if (c == 0x3095) return 0x304B;                                                        // small ka, ke
    if (c == 0x3096) return 0x3051;
    for (const wchar_t s : { 0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085, 0x3087, 0x308E })   // small kana as full size
        if (c == (wchar_t)s) return (wchar_t)(c + 1);
    return c;
}

std::wstring Folded(const std::wstring &s)
{
    std::wstring out;
    for (const wchar_t c : s)
        if (const wchar_t f = FoldForComparison(c)) out += f;
    return out;
}
} // namespace

std::wstring WithoutNumbers(const std::wstring &text) { return SplitNumbers(text, nullptr); }

float ReadingSimilarity(const std::wstring &a, const std::wstring &b)
{
    return TextSimilarity(Folded(WithoutNumbers(a)), Folded(WithoutNumbers(b)));
}

bool CarryNumbers(const std::wstring &known, const std::wstring &translation, const std::wstring &now, std::wstring *out)
{
    std::vector<std::wstring> was, is, shown;
    SplitNumbers(known, &was);
    SplitNumbers(now, &is);
    if (was == is) {
        *out = translation;
        return true;
    }
    SplitNumbers(translation, &shown);
    if (was.size() != is.size() || shown != was) return false;
    std::wstring t;
    size_t k = 0;
    for (size_t i = 0; i < translation.size();) {
        if (!IsDigit(translation[i])) {
            t += translation[i++];
            continue;
        }
        while (i < translation.size() && IsDigit(translation[i])) ++i;
        t += is[k++];
    }
    *out = t;
    return true;
}

bool CutAtEdge(const TextBlock &b, int picW, int picH)
{
    const float a = b.angle * 0.01745329252f, ca = fabsf(cosf(a)), sa = fabsf(sinf(a));
    const float hx = 0.5f * (b.w * ca + b.h * sa), hy = 0.5f * (b.w * sa + b.h * ca);
    // (a character cut by the edge is read wrong or not at all, which leaves up to a character's width;
    // large writing gets no more than small: a title that fills the picture is not cut off)
    const float margin = std::min(1.2f * b.lineH, 0.04f * (float)std::min(picW, picH));
    return b.cx - hx < margin || b.cx + hx > (float)picW - margin || b.cy - hy < margin || b.cy + hy > (float)picH - margin;
}

std::wstring LanguageName(const std::wstring &tag)
{
    static const wchar_t *const names[][2] = {
        { L"ja", L"Japanese" }, { L"en", L"English" }, { L"ko", L"Korean" }, { L"zh", L"Chinese" }, { L"de", L"German" },
        { L"fr", L"French" },   { L"es", L"Spanish" }, { L"it", L"Italian" }, { L"pt", L"Portuguese" }, { L"ru", L"Russian" },
        { L"nl", L"Dutch" },    { L"pl", L"Polish" },  { L"sv", L"Swedish" }, { L"tr", L"Turkish" }, { L"uk", L"Ukrainian" },
    };
    for (auto &n : names)
        if (tag.size() >= 2 && towlower(tag[0]) == n[0][0] && towlower(tag[1]) == n[0][1] && (tag.size() == 2 || tag[2] == L'-')) return n[1];
    return tag;
}

// ---- geometry -----------------------------------------------------------------------------------

V3 Apply(const M34 &m, const V3 &p)
{
    return { m.m[0][0] * p.x + m.m[0][1] * p.y + m.m[0][2] * p.z + m.m[0][3], m.m[1][0] * p.x + m.m[1][1] * p.y + m.m[1][2] * p.z + m.m[1][3],
             m.m[2][0] * p.x + m.m[2][1] * p.y + m.m[2][2] * p.z + m.m[2][3] };
}
V3 Rotate(const M34 &m, const V3 &d)
{
    return { m.m[0][0] * d.x + m.m[0][1] * d.y + m.m[0][2] * d.z, m.m[1][0] * d.x + m.m[1][1] * d.y + m.m[1][2] * d.z,
             m.m[2][0] * d.x + m.m[2][1] * d.y + m.m[2][2] * d.z };
}
M34 Mul(const M34 &a, const M34 &b)
{
    M34 o;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) o.m[r][c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c];
        o.m[r][3] += a.m[r][3];
    }
    return o;
}
V3 Sub(const V3 &a, const V3 &b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
V3 Add(const V3 &a, const V3 &b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
V3 Scale(const V3 &a, float s) { return { a.x * s, a.y * s, a.z * s }; }
float Dot(const V3 &a, const V3 &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float Length(const V3 &a) { return sqrtf(Dot(a, a)); }
V3 Normalized(const V3 &a)
{
    const float n = Length(a);
    return n > 1e-12f ? Scale(a, 1.0f / n) : V3{ 0, 0, -1 };
}

namespace {

// The tangents at the picture's edges, counted rightwards and upwards. SteamVR's raw "top" is the
// negative one: the tangent at the bottom edge (its projection matrix puts raw bottom at clip y = +1).
struct Edges { float l, r, top, bottom; };
Edges EdgesOf(const EyeView &e)
{
    return { std::min(e.l, e.r), std::max(e.l, e.r), std::max(e.t, e.b), std::min(e.t, e.b) };
}

// A point of the head's space in the eye's own (the inverse of a rotation and a position).
V3 ToEye(const EyeView &e, const V3 &p)
{
    const V3 d = { p.x - e.toHead.m[0][3], p.y - e.toHead.m[1][3], p.z - e.toHead.m[2][3] };
    return { e.toHead.m[0][0] * d.x + e.toHead.m[1][0] * d.y + e.toHead.m[2][0] * d.z,
             e.toHead.m[0][1] * d.x + e.toHead.m[1][1] * d.y + e.toHead.m[2][1] * d.z,
             e.toHead.m[0][2] * d.x + e.toHead.m[1][2] * d.y + e.toHead.m[2][2] * d.z };
}

} // namespace

V3 PixelRay(const EyeView &e, float px, float py)
{
    const Edges g = EdgesOf(e);
    const float tx = g.l + (px / e.picW) * (g.r - g.l), ty = g.top - (py / e.picH) * (g.top - g.bottom);
    return Rotate(e.toHead, { tx, ty, -1.0f });
}

bool ProjectToPixel(const EyeView &e, const V3 &headPoint, float *px, float *py)
{
    const Edges g = EdgesOf(e);
    const V3 p = ToEye(e, headPoint);
    if (!(p.z < -1e-4f) || !(g.r - g.l > 1e-4f) || !(g.top - g.bottom > 1e-4f)) return false;
    *px = (p.x / -p.z - g.l) / (g.r - g.l) * e.picW;
    *py = (g.top - p.y / -p.z) / (g.top - g.bottom) * e.picH;
    return true;
}

V3 EyePosition(const EyeView &e) { return { e.toHead.m[0][3], e.toHead.m[1][3], e.toHead.m[2][3] }; }

bool StereoDepth(const Gray &left, const EyeView &le, const Gray &right, const EyeView &re, float cx, float cy, float w, float h,
                 float *depth, float *score)
{
    if (score) *score = 0;
    if (left.w <= 0 || right.w <= 0 || w < 8 || h < 6) return false;
    // the patch's samples in the left picture: a grid of at most about 160 x 48
    const int step = std::max(1, (int)lroundf(std::max(w / 160.0f, h / 48.0f)));
    const int x0 = std::max((int)floorf(cx - 0.5f * w), left.x0), x1 = std::min((int)ceilf(cx + 0.5f * w), left.x0 + left.w);
    const int y0 = std::max((int)floorf(cy - 0.5f * h), left.y0), y1 = std::min((int)ceilf(cy + 0.5f * h), left.y0 + left.h);
    struct Sample { int x, y; float v; };
    std::vector<Sample> s;
    for (int y = y0; y < y1; y += step)
        for (int x = x0; x < x1; x += step) s.push_back({ x, y, (float)left.at(x - left.x0, y - left.y0) });
    if (s.size() < 48) return false;
    {
        double m = 0, v = 0;
        for (auto &q : s) m += q.v;
        m /= s.size();
        for (auto &q : s) v += (q.v - m) * (q.v - m);
        if (v / s.size() < 9.0) return false;   // nothing to match on
    }
    // Where the patch is in the right picture if it is at 1/q metres along the left eye's forward axis:
    // the same for q = 0 (far away) and moving by a fixed step per step of q.
    const float kNearest = 0.4f, qMax = 1.0f / kNearest;
    const V3 ray = PixelRay(le, cx, cy), eye = EyePosition(le);
    float ax, ay, bx, by;
    if (!ProjectToPixel(re, Add(eye, Scale(ray, 1e4f)), &ax, &ay) || !ProjectToPixel(re, Add(eye, Scale(ray, kNearest)), &bx, &by)) return false;
    const float dx0 = ax - cx, dy0 = ay - cy, dx1 = bx - cx, dy1 = by - cy;
    // The patch is tried at whole pixels along that line (a: the shift along the axis it mostly runs
    // along, b: across it), and the best place is then told between pixels from its neighbours' scores.
    const bool alongX = fabsf(dx1 - dx0) >= fabsf(dy1 - dy0);
    const float a0 = alongX ? dx0 : dy0, a1 = alongX ? dx1 : dy1, b0 = alongX ? dy0 : dx0, b1 = alongX ? dy1 : dx1;
    if (fabsf(a1 - a0) < 1.0f) return false;
    const int lo = (int)floorf(std::min(a0, a1)), hi = (int)ceilf(std::max(a0, a1));
    auto match = [&](int a) -> float {   // zero-mean normalised correlation with the patch shifted by a; -2: not in the right picture
        const int b = (int)lroundf(b0 + (b1 - b0) * ((float)a - a0) / (a1 - a0));
        const int dx = alongX ? a : b, dy = alongX ? b : a;
        double sl = 0, sr = 0, sll = 0, srr = 0, slr = 0;
        int n = 0;
        for (const Sample &p : s) {
            const int rx = p.x + dx - right.x0, ry = p.y + dy - right.y0;
            if (rx < 0 || ry < 0 || rx >= right.w || ry >= right.h) continue;
            const double r = right.at(rx, ry);
            sl += p.v; sr += r; sll += p.v * p.v; srr += r * r; slr += p.v * r;
            ++n;
        }
        if (n < (int)s.size() * 3 / 4) return -2.0f;
        const double vl = sll - sl * sl / n, vr = srr - sr * sr / n;
        if (vl < 1e-6 || vr < 1e-6) return -1.0f;
        return (float)((slr - sl * sr / n) / sqrt(vl * vr));
    };
    // coarse: every `step` pixels; then every pixel around the best
    int bestA = lo;
    float best = -3;
    for (int a = lo; a <= hi; a += step) {
        const float m = match(a);
        if (m > best) {
            best = m;
            bestA = a;
        }
    }
    if (best < 0.3f) return false;
    const int centre = bestA;
    for (int a = std::max(lo, centre - step); a <= std::min(hi, centre + step); ++a) {
        const float m = match(a);
        if (m > best) {
            best = m;
            bestA = a;
        }
    }
    if (score) *score = best;
    if (best < 0.6f) return false;
    float a = (float)bestA;
    const float mPrev = match(bestA - 1), mNext = match(bestA + 1);
    if (mPrev > -1.5f && mNext > -1.5f) {   // between pixels: the top of the parabola through the three
        const float den = mPrev - 2 * best + mNext;
        if (den < -1e-6f) a += std::max(-0.5f, std::min(0.5f, 0.5f * (mPrev - mNext) / den));
    }
    const float q = qMax * std::max(0.0f, std::min(1.0f, (a - a0) / (a1 - a0)));
    *depth = q > 1.0f / 200.0f ? 1.0f / q : 200.0f;
    return true;
}

Patch TakePatch(const Gray &g, float picW, float cx, float cy, float w, float h)
{
    Patch p;
    if (g.w <= 0 || w < 6 || h < 4) return p;
    const float x0 = cx - 0.5f * w - (float)g.x0, y0 = cy - 0.5f * h - (float)g.y0;
    if (x0 < 0 || y0 < 0 || x0 + w > (float)g.w || y0 + h > (float)g.h) return p;
    p.cell = std::max(1.0f, sqrtf(w * h / 3000.0f));   // at most about 3000 cells
    p.w = std::max(4, (int)lroundf(w / p.cell));
    p.h = std::max(2, (int)lroundf(h / p.cell));
    p.picW = picW;
    p.boxW = w;
    p.boxH = h;
    p.v.resize((size_t)p.w * p.h);
    for (int j = 0; j < p.h; ++j)
        for (int i = 0; i < p.w; ++i) {
            const int ax = std::min(g.w - 1, (int)lroundf(x0 + (float)i * p.cell)), ay = std::min(g.h - 1, (int)lroundf(y0 + (float)j * p.cell));
            const int bx = std::min(g.w, std::max(ax + 1, (int)lroundf(x0 + (float)(i + 1) * p.cell)));
            const int by = std::min(g.h, std::max(ay + 1, (int)lroundf(y0 + (float)(j + 1) * p.cell)));
            uint32_t sum = 0;
            for (int y = ay; y < by; ++y)
                for (int x = ax; x < bx; ++x) sum += g.at(x, y);
            p.v[(size_t)j * p.w + i] = (float)sum / (float)((bx - ax) * (by - ay));
        }
    return p;
}

float FindPatch(const Gray &g, float picW, const Patch &p, float cx, float cy, float reach, float enough)
{
    if (!p.Any() || g.w <= 0 || p.picW <= 0 || picW <= 0) return 0;
    const float scale = picW / p.picW, cell = p.cell * scale;
    const float x0 = cx - 0.5f * p.boxW * scale - (float)g.x0, y0 = cy - 0.5f * p.boxH * scale - (float)g.y0;   // the box in g, not shifted
    const int R = std::max(1, (int)ceilf(reach));
    // the part of g the search can touch, as a table of sums (any cell's mean in four lookups)
    const int rx0 = std::max(0, (int)floorf(x0) - R - 1), ry0 = std::max(0, (int)floorf(y0) - R - 1);
    const int rx1 = std::min(g.w, (int)ceilf(x0 + (float)p.w * cell) + R + 2), ry1 = std::min(g.h, (int)ceilf(y0 + (float)p.h * cell) + R + 2);
    if (rx1 - rx0 < 4 || ry1 - ry0 < 2) return 0;
    const int rw = rx1 - rx0, rh = ry1 - ry0;
    std::vector<uint32_t> sum((size_t)(rw + 1) * (rh + 1), 0);
    for (int y = 0; y < rh; ++y) {
        uint32_t row = 0;
        for (int x = 0; x < rw; ++x) {
            row += g.at(rx0 + x, ry0 + y);
            sum[(size_t)(y + 1) * (rw + 1) + x + 1] = sum[(size_t)y * (rw + 1) + x + 1] + row;
        }
    }
    const int cells = p.w * p.h;
    // each cell's edges in g, not shifted (a shift is whole pixels and adds to them)
    std::vector<int> x1s(p.w), x2s(p.w), y1s(p.h), y2s(p.h);
    for (int i = 0; i < p.w; ++i) {
        x1s[i] = (int)lroundf(x0 + (float)i * cell) - rx0;
        x2s[i] = std::max(x1s[i] + 1, (int)lroundf(x0 + (float)(i + 1) * cell) - rx0);
    }
    for (int j = 0; j < p.h; ++j) {
        y1s[j] = (int)lroundf(y0 + (float)j * cell) - ry0;
        y2s[j] = std::max(y1s[j] + 1, (int)lroundf(y0 + (float)(j + 1) * cell) - ry0);
    }
    auto score = [&](int dx, int dy) -> float {
        double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
        int n = 0;
        for (int j = 0; j < p.h; ++j) {
            const int y1 = y1s[j] + dy, y2 = y2s[j] + dy;
            if (y1 < 0 || y2 > rh) continue;   // (this row of cells is not in the picture)
            const uint32_t *top = &sum[(size_t)y1 * (rw + 1)], *bottom = &sum[(size_t)y2 * (rw + 1)];
            const float *v = &p.v[(size_t)j * p.w];
            for (int i = 0; i < p.w; ++i) {
                const int x1 = x1s[i] + dx, x2 = x2s[i] + dx;
                if (x1 < 0 || x2 > rw) continue;
                const double b = (double)(bottom[x2] - bottom[x1] - top[x2] + top[x1]) / (double)((x2 - x1) * (y2 - y1)), a = v[i];
                sa += a; sb += b; saa += a * a; sbb += b * b; sab += a * b;
                ++n;
            }
        }
        if (n * 10 < cells * 6) return -2;   // too little of the place is in the picture
        const double va = saa - sa * sa / n, vb = sbb - sb * sb / n;
        if (va < 1e-3 || vb < 1.0 * n) return 0;   // plain: the picture there varies by under one grey level
        return (float)((sab - sa * sb / n) / sqrt(va * vb));
    };
    float best = -2;
    // The shifts from `from` to `to` pixels: every second pixel, then the pixels around the best.
    auto look = [&](int from, int to) {
        int atX = 0, atY = 0;
        float found = -2;
        for (int dy = -to; dy <= to; dy += 2)
            for (int dx = -to; dx <= to; dx += 2) {
                if (std::max(abs(dx), abs(dy)) < from) continue;
                const float s = score(dx, dy);
                if (s > found) {
                    found = s;
                    atX = dx;
                    atY = dy;
                }
            }
        for (int dy = atY - 1; dy <= atY + 1; ++dy)
            for (int dx = atX - 1; dx <= atX + 1; ++dx)
                if (dx != atX || dy != atY) found = std::max(found, score(dx, dy));
        best = std::max(best, found);
    };
    // near its place first: a text that is still there is rarely more than a few pixels off
    const int nearBy = std::min(R, 6);
    look(0, nearBy);
    if (best < enough && R > nearBy) look(nearBy + 1, R);
    return std::max(0.0f, best);
}

Placement PlaceBlock(const EyeView &le, float cx, float cy, float w, float h, float angleDeg, float depth)
{
    Placement p;
    const Edges g = EdgesOf(le);
    p.depth = depth;
    p.centre = Add(EyePosition(le), Scale(PixelRay(le, cx, cy), depth));
    p.width = depth * w * (g.r - g.l) / le.picW;
    p.height = depth * h * (g.top - g.bottom) / le.picH;
    const float a = angleDeg * 0.01745329252f, ca = cosf(a), sa = sinf(a);
    p.right = Normalized(Rotate(le.toHead, { ca, -sa, 0 }));   // (the picture's y runs down, the eye's up)
    p.up = Normalized(Rotate(le.toHead, { sa, ca, 0 }));
    return p;
}

bool AlphaDepth(const uint8_t *alpha, int w, int h, float cx, float cy, float bw, float bh, float scale, float *depth, float *nearest,
                float *farthest)
{
    // the inner part of the box: its edges are the sign's edges as often as not
    const int x0 = std::max(0, (int)floorf(cx - 0.35f * bw)), x1 = std::min(w - 1, (int)ceilf(cx + 0.35f * bw));
    const int y0 = std::max(0, (int)floorf(cy - 0.35f * bh)), y1 = std::min(h - 1, (int)ceilf(cy + 0.35f * bh));
    if (!alpha || x1 < x0 || y1 < y0 || !(scale > 0)) return false;
    const int step = std::max(1, std::min(x1 - x0, y1 - y0) / 24);
    int hist[256] = {}, n = 0;
    for (int y = y0; y <= y1; y += step)
        for (int x = x0; x <= x1; x += step, ++n) ++hist[alpha[(size_t)y * w + x]];
    int a = 0;
    for (int seen = 0; a < 255 && (seen += hist[a]) * 2 <= n;) ++a;   // the middle value
    if (a == 0 || a == 255) return false;
    const float d = scale * 255.0f / (float)a;
    if (!(d >= 0.3f && d <= 100.0f)) return false;
    *depth = d;
    if (nearest) *nearest = scale * 255.0f / ((float)a + 0.5f);
    if (farthest) *farthest = scale * 255.0f / ((float)a - 0.5f);
    return true;
}

// ---- the head's pose for a capture ---------------------------------------------------------------

M34 Inverse(const M34 &m)
{
    M34 o;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) o.m[r][c] = m.m[c][r];
        o.m[r][3] = -(m.m[0][r] * m.m[0][3] + m.m[1][r] * m.m[1][3] + m.m[2][r] * m.m[2][3]);
    }
    return o;
}

float TurnBetween(const M34 &a, const M34 &b)
{
    // the trace of a^T b is 1 + 2 cos(angle)
    float tr = 0;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) tr += a.m[r][c] * b.m[r][c];
    const float cs = std::max(-1.0f, std::min(1.0f, 0.5f * (tr - 1.0f)));
    // near 0 the cosine is flat: the sine of the angle from the difference of the two instead
    float d2 = 0;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) d2 += (a.m[r][c] - b.m[r][c]) * (a.m[r][c] - b.m[r][c]);
    const float small = 2.0f * asinf(std::min(1.0f, sqrtf(d2 / 8.0f)));   // |a - b|^2 = 8 sin^2(angle / 2)
    return (cs > 0.99f ? small : acosf(cs)) * 57.29577951f;
}

V3 PositionOf(const M34 &m) { return { m.m[0][3], m.m[1][3], m.m[2][3] }; }

const wchar_t *FramePoses::KindName(int kind)
{
    switch (kind) {
    case kGuess: return L"the guess";
    case kNewer: return L"the frame after";
    case kBase: return L"the frame counted";
    case kOlder: return L"the frame before";
    case kComp: return L"the compositor's record";
    }
    return L"?";
}

void FramePoses::Reset() { *this = FramePoses(); }

int FramePoses::Entries(const FrameEntry *e, int n)
{
    if (n <= 0) return 0;
    // SteamVR started anew (its frame index is far behind what is known): everything known is of the old one
    if (!seq_.empty() && (int32_t)(e[n - 1].frame - seq_.back().e.frame) < -100000) Reset();
    // none of these is known and there are known ones: records in between may have been missed, and
    // with them the count
    if (!seq_.empty() && (int32_t)(e[0].frame - seq_.back().e.frame) > 0) offsets_.clear();
    int fresh = 0;
    for (int i = 0; i < n; ++i) {
        if (seq_.empty() || (int32_t)(e[i].frame - seq_.back().e.frame) > 0) {
            Rec r;
            r.e = e[i];
            r.number = next_++;
            seq_.push_back(r);
            ++fresh;
            continue;
        }
        for (size_t k = seq_.size(); k-- > 0 && (int32_t)(e[i].frame - seq_[k].e.frame) <= 0;)
            if (seq_[k].e.frame == e[i].frame) {
                if (seq_[k].e.presents != e[i].presents || TurnBetween(seq_[k].e.head, e[i].head) > 1e-3f) changing_ = true;
                seq_[k].e = e[i];
                break;
            }
    }
    if (seq_.size() > 256) seq_.erase(seq_.begin(), seq_.begin() + (ptrdiff_t)(seq_.size() - 256));
    return fresh;
}

void FramePoses::Capture(uint32_t shown)
{
    counted_ = false;
    base_ = seq_.empty() ? -1 : seq_.back().number;
    if (!shown || seq_.empty()) {
        offsets_.clear();
        lastShown_ = 0;
        return;
    }
    if (lastShown_ && (int32_t)(shown - lastShown_) <= 0) offsets_.clear();   // the DLL counts anew
    lastShown_ = shown;
    offsets_.push_back(seq_.back().number - (long long)shown);
    if (offsets_.size() > 15) offsets_.erase(offsets_.begin());
    if (offsets_.size() < 5) return;
    long long mode = 0;
    int votes = 0;
    for (long long a : offsets_) {
        int n = 0;
        for (long long b : offsets_) n += a == b ? 1 : 0;
        if (n > votes) {
            votes = n;
            mode = a;
        }
    }
    if (votes * 5 < (int)offsets_.size() * 3) return;   // no difference that six captures in ten agree on: the two are not in step
    base_ = (long long)shown + mode;
    counted_ = true;
}

bool FramePoses::Entry(int kind, FrameEntry *e) const
{
    if (base_ < 0 || kind < kNewer || kind > kOlder) return false;
    const long long want = base_ + (kind == kNewer ? 1 : (kind == kOlder ? -1 : 0));
    for (size_t k = seq_.size(); k-- > 0 && seq_[k].number >= want;)
        if (seq_[k].number == want) {
            *e = seq_[k].e;
            return true;
        }
    return false;
}

bool FramePoses::Recent(int back, FrameEntry *e) const
{
    if (back < 0 || back >= (int)seq_.size()) return false;
    *e = seq_[seq_.size() - 1 - (size_t)back].e;
    return true;
}

M34 FramePoses::ToStanding(const M34 &pose, const M34 now[3], int space)
{
    // the head at one moment in the standing space and in that one: what takes the one to the other
    return space >= 1 && space <= 2 ? Mul(Mul(now[0], Inverse(now[space])), pose) : pose;
}

int FramePoses::Space(const M34 &pose, const M34 now[3], const bool valid[3], int which)
{
    float *cost = spaceCost_[which ? 1 : 0];
    int best = 0;
    for (int s = 0; s < 3; ++s) {
        if (!valid[s] || !valid[0]) {
            cost[s] = 1e9f;
            continue;
        }
        const M34 q = ToStanding(pose, now, s);
        const float off = TurnBetween(q, now[0]) + 100.0f * Length(Sub(PositionOf(q), PositionOf(now[0])));   // degrees and centimetres
        cost[s] = (cost[s] > 1e8f ? 0.0f : 0.8f * cost[s]) + off;
        // (the standing space unless another is clearly nearer: where two spaces are one, it is that)
        if (s > 0 && cost[s] < cost[best] - 1.0f) best = s;
    }
    return best;
}

namespace {
constexpr float kTellApart = 0.004f;    // radians: kinds closer together than this say nothing
constexpr float kStill = 0.002f;        // radians: a text this near where it was has stayed (a reading's own jitter is about 0.001)
constexpr float kEvidenceCap = 0.05f;   // radians: beyond this a reading was of something else
constexpr double kForget = 0.985;       // each reading that counts, the earlier ones count this much less
constexpr double kEnough = 5.0;         // readings (weighted) before a kind is judged
constexpr double kMostly = 0.8;         // a kind is the one once it is sure to keep the text still in this share of them ...
constexpr double kNoLonger = 0.6;       // ... and stays the one until it does in no more than this
// The share that `good` of `n` readings make sure of: the lower end of what they leave likely (Wilson's interval
// at two standard deviations). 17 of 17 make sure of 0.8.
double SureOf(double good, double n)
{
    if (n <= 0) return 0;
    const double z2 = 4.0, p = good / n;
    return (p + z2 / (2 * n) - 2.0 * sqrt(p * (1 - p) / n + z2 / (4 * n * n))) / (1 + z2 / n);
}
// ... and the most they leave likely (the interval's upper end). 2 of 5 leave no more than 0.77, 5 of 10 no more than 0.77.
double AtMost(double good, double n)
{
    if (n <= 0) return 1;
    const double z2 = 4.0, p = good / n;
    return (p + z2 / (2 * n) + 2.0 * sqrt(p * (1 - p) / n + z2 / (4 * n * n))) / (1 + z2 / n);
}
}

void FramePoses::Evidence(const float e[kKinds], const bool has[kKinds])
{
    // (the guess, the frame counted and the one before are there at every capture; or the compositor's record is)
    if (!has[kGuess] || (!has[kComp] && (!has[kBase] || !has[kOlder]))) return;
    float lo = 1e9f, hi = 0;
    for (int k = 0; k < kKinds; ++k)
        if (has[k]) {
            lo = std::min(lo, e[k]);
            hi = std::max(hi, e[k]);
        }
    // Says something only if the kinds differ (the head's turn changed between the two captures) and
    // one of them kept the text still (else the reading itself moved: other words, or the world).
    const float still = kStill + 0.25f * std::min(hi, kEvidenceCap);
    if (hi - lo < kTellApart || lo > still) return;
    for (int k = 0; k < kKinds; ++k) {
        sum2_[k] *= kForget;
        weight_[k] *= kForget;
        good_[k] *= kForget;
        if (!has[k]) continue;
        const double v = std::min(e[k], kEvidenceCap);
        sum2_[k] += v * v;
        weight_[k] += 1.0;
        good_[k] += e[k] <= still ? 1.0 : 0.0;
    }
    // The kind of record that kept the text still nearly every time is the captured frame's. A kind
    // that does so only most of the time is not: the texts would jump whenever it is the wrong one.
    int best = -1;
    for (int k = kNewer; k <= kOlder; ++k)
        if (weight_[k] >= kEnough && (best < 0 || good_[k] / weight_[k] > good_[best] / weight_[best])) best = k;
    if (best >= 0 && SureOf(good_[best], weight_[best]) >= kMostly) decided_ = best;
    else if (decided_ >= 0 && good_[decided_] < kNoLonger * weight_[decided_]) decided_ = -1;
    // The compositor's own record is the frame's by how it is read, and needs no deciding. It is left aside only
    // while the readings make sure that it does not keep texts still (read a frame off, say).
    compOff_ = weight_[kComp] >= kEnough && AtMost(good_[kComp], weight_[kComp]) < kMostly;
}

int FramePoses::Use(const bool has[kKinds], int forced) const
{
    if (forced >= 0) return forced < kKinds && has[forced] ? forced : kGuess;
    if (has[kComp] && !compOff_) return kComp;
    return decided_ >= 0 && has[decided_] ? decided_ : kGuess;
}

float FramePoses::Rms(int kind, float *weight) const
{
    if (weight) *weight = (float)weight_[kind];
    return weight_[kind] > 0 ? (float)sqrt(sum2_[kind] / weight_[kind]) : 0.0f;
}

float FramePoses::Still(int kind) const { return weight_[kind] > 0 ? (float)(good_[kind] / weight_[kind]) : 0.0f; }

// ---- colours and the label's picture ------------------------------------------------------------

namespace {

int Lum(uint32_t c) { return (int)((((c >> 16) & 255) * 77 + ((c >> 8) & 255) * 150 + (c & 255) * 29) >> 8); }

} // namespace

void TextColours(const uint32_t *bgra, int picW, int picH, int stride, float cx, float cy, float w, float h, uint32_t *background,
                 uint32_t *ink)
{
    *background = 0xff202428u;
    *ink = 0xfff2f2f2u;
    const int x0 = std::max(0, (int)(cx - 0.5f * w)), x1 = std::min(picW, (int)(cx + 0.5f * w));
    const int y0 = std::max(0, (int)(cy - 0.5f * h)), y1 = std::min(picH, (int)(cy + 0.5f * h));
    if (x1 - x0 < 4 || y1 - y0 < 4) return;
    const int sx = std::max(1, (x1 - x0) / 48), sy = std::max(1, (y1 - y0) / 16);
    std::vector<uint32_t> px;
    for (int y = y0; y < y1; y += sy)
        for (int x = x0; x < x1; x += sx) px.push_back(bgra[(size_t)y * stride + x]);
    // the background is most of the box: each channel's median
    uint32_t bg = 0xff000000u;
    std::vector<uint8_t> ch(px.size());
    for (int c = 0; c < 3; ++c) {
        for (size_t i = 0; i < px.size(); ++i) ch[i] = (uint8_t)(px[i] >> (8 * c));
        std::nth_element(ch.begin(), ch.begin() + ch.size() / 2, ch.end());
        bg |= (uint32_t)ch[ch.size() / 2] << (8 * c);
    }
    // the ink: the pixels furthest from it
    auto dist = [&](uint32_t p) {
        int d = 0;
        for (int c = 0; c < 3; ++c) {
            const int e = (int)((p >> (8 * c)) & 255) - (int)((bg >> (8 * c)) & 255);
            d += e * e;
        }
        return d;
    };
    std::vector<int> ds(px.size());
    for (size_t i = 0; i < px.size(); ++i) ds[i] = dist(px[i]);
    std::vector<int> sorted = ds;
    const size_t cut = sorted.size() - std::max<size_t>(1, sorted.size() / 8);
    std::nth_element(sorted.begin(), sorted.begin() + cut, sorted.end());
    const int limit = std::max(sorted[cut], 30 * 30);
    uint64_t sum[3] = {}, n = 0;
    for (size_t i = 0; i < px.size(); ++i) {
        if (ds[i] < limit) continue;
        for (int c = 0; c < 3; ++c) sum[c] += (px[i] >> (8 * c)) & 255;
        ++n;
    }
    uint32_t fg = Lum(bg) > 128 ? 0xff181818u : 0xfff2f2f2u;
    if (n) {
        const uint32_t seen = 0xff000000u | (uint32_t)(sum[0] / n) | ((uint32_t)(sum[1] / n) << 8) | ((uint32_t)(sum[2] / n) << 16);
        if (abs(Lum(seen) - Lum(bg)) >= 70) fg = seen;   // (else it would be hard to read: black or white)
    }
    *background = bg;
    *ink = fg;
}

LabelPicture DrawLabel(const std::wstring &text, float boxW, float boxH, float lineH, uint32_t background, uint32_t ink)
{
    LabelPicture out;
    if (text.empty() || boxW < 4 || boxH < 4) return out;
    lineH = std::max(8.0f, std::min(lineH, boxH));
    const float kTexels = 1.5f;        // texels per pixel of the eye's picture: the compositor resamples it
    const int kMaxSide = 990;          // (under the 1000 pixels vrupscale's DLL takes for an eye texture)
    const float maxFont = 0.85f * lineH, minFont = std::max(9.0f, 0.42f * lineH), pad = std::max(2.0f, 0.08f * lineH);

    gp::FontFamily segoe(L"Segoe UI");
    const gp::FontFamily *family = segoe.IsAvailable() ? &segoe : gp::FontFamily::GenericSansSerif();
    gp::StringFormat fmt;
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    fmt.SetTrimming(gp::StringTrimmingEllipsisWord);
    gp::Bitmap probe(8, 8, PixelFormat32bppARGB);
    gp::Graphics pg(&probe);
    pg.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
    auto fits = [&](float fontPx, float w, float h) {
        gp::Font font(family, fontPx, gp::FontStyleRegular, gp::UnitPixel);
        gp::RectF bounds;
        INT chars = 0, linesFilled = 0;
        pg.MeasureString(text.c_str(), -1, &font, gp::RectF(0, 0, w, 100000.0f), &fmt, &bounds, &chars, &linesFilled);
        return bounds.Height <= h && bounds.Width <= w + 0.5f;
    };
    // as large as fits in the text's own box; a box grown step by step for a translation that needs more room
    float grow = 1, font = minFont;
    bool found = false;
    for (int g = 0; g < 7 && !found; ++g) {
        grow = powf(1.2f, (float)g);
        const float w = boxW * grow - 2 * pad, h = boxH * grow - 2 * pad;
        if (w < 8 || h < 8) continue;
        for (float f = maxFont; f >= minFont - 0.01f; f *= 0.92f)
            if (fits(f, w, h)) {
                font = f;
                found = true;
                break;
            }
    }
    float scale = kTexels;
    const float w = boxW * grow, h = boxH * grow;
    scale = std::min(scale, std::min(kMaxSide / w, kMaxSide / h));
    out.w = std::max(16, (int)lroundf(w * scale));
    out.h = std::max(8, (int)lroundf(h * scale));
    out.grow = grow;
    out.fontPx = font;
    out.px.assign((size_t)out.w * out.h, 0xff000000u | background);
    {
        gp::Bitmap bmp(out.w, out.h, out.w * 4, PixelFormat32bppARGB, (BYTE *)out.px.data());
        gp::Graphics g(&bmp);
        g.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
        g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
        gp::Font f(family, font * scale, gp::FontStyleRegular, gp::UnitPixel);
        gp::SolidBrush brush(gp::Color(255, (BYTE)(ink >> 16), (BYTE)(ink >> 8), (BYTE)ink));
        g.DrawString(text.c_str(), -1, &f, gp::RectF(pad * scale, pad * scale, out.w - 2 * pad * scale, out.h - 2 * pad * scale), &fmt, &brush);
        g.Flush();
    }
    for (uint32_t &p : out.px) p |= 0xff000000u;
    return out;
}

// ---- self-test ----------------------------------------------------------------------------------

namespace {

OcrLine MakeLine(std::initializer_list<OcrWord> words)
{
    OcrLine l;
    l.words = words;
    return l;
}

OcrWord Word(const wchar_t *t, float x, float y, float w, float h)
{
    OcrWord o;
    o.text = t;
    o.x = x; o.y = y; o.w = w; o.h = h;
    return o;
}

// A patch of noise-like "writing" drawn into a grey picture at (cx, cy) of the eye's picture.
void DrawPattern(Gray &g, float cx, float cy, int w, int h, uint32_t seed)
{
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int px = (int)lroundf(cx - w / 2.0f) + x - g.x0, py = (int)lroundf(cy - h / 2.0f) + y - g.y0;
            if (px < 0 || py < 0 || px >= g.w || py >= g.h) continue;
            uint32_t v = seed + (uint32_t)(x / 3) * 7919u + (uint32_t)(y / 3) * 104729u;   // 3 x 3 blocks, as strokes
            v ^= v >> 13; v *= 0x5bd1e995u; v ^= v >> 15;
            g.px[(size_t)py * g.w + px] = (v & 1) ? 230 : 40;
        }
}

// A head for FramePoses' test: where it is at a time (ms), turning to and fro and swaying.
float YawAt(double ms) { return (float)(25.0 * sin(ms * 6.283185307 / 2300.0) + 10.0 * sin(ms * 6.283185307 / 900.0)); }
M34 HeadAt(double ms, bool moving = true)
{
    const float yaw = (moving ? YawAt(ms) : 12.0f) * 0.01745329252f, c = cosf(yaw), s = sinf(yaw);
    M34 m;
    m.m[0][0] = c; m.m[0][2] = s;
    m.m[2][0] = -s; m.m[2][2] = c;
    m.m[0][3] = moving ? (float)(0.02 * sin(ms / 700.0)) : 0.0f;
    m.m[1][3] = 1.6f;
    return m;
}

// A run of FramePoses against a game whose frames take three or four refreshes of a 75 Hz display, each rendered with
// the head's pose 25 ms before it is first shown, with a capture three times a second and one text on a wall 3 m away.
// model: when SteamVR hands out a frame's record: 0 a millisecond before the frame is first shown, 1 when the next
// frame is, 2 when the frame before it is, 3 nine milliseconds after it is first shown. count: the DLL counts the
// frames shown. raw: the records' poses are in another tracking space than the standing one. comp: the capture
// carries the compositor's own record of its frame (1), or of the frame before it, as if read a frame off (2), in
// the raw space if `raw`.
struct PoseRun {
    int decided = -1, decidedAt = 0, space = 0, everDecided = 0;
    int compSpace = 0, compUsed = 0, compOffAt = 0, captures = 0;   // captures placed with the compositor's record; when it was left aside
    bool compHolds = true;
    float worstComp = 0;                  // degrees the text was put off its place with the compositor's record, where it was used
    float worstLater = 0;                 // ... with whatever was used, over the run's second half
    bool counted = false;
    float bestStill = 0;                  // the share of the readings in which the best kind of record kept the text still
    float worstUsed = 0, usedRms = 0;     // degrees the text was put off its place: with the pose used, once a kind was decided on
    float worstGuess = 0, guessRms = 0;   // ... and with the guess, over all the run
};
PoseRun RunPoses(int model, bool count, bool raw, bool moving, int comp = 0)
{
    const double vsync = 1000.0 / 75.0;
    std::vector<double> shownAt;   // when each frame is first shown
    uint32_t seed = 12345u + (uint32_t)model * 77u;
    auto Rand = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) & 0xffffu;
    };
    for (double t = 0; t < 31000.0; t += vsync * (3 + (int)(Rand() % 2))) shownAt.push_back(t);
    const int frames = (int)shownAt.size();
    M34 room;   // the raw space in the standing one
    {
        const float c = cosf(0.5f), s = sinf(0.5f);
        room.m[0][0] = c; room.m[0][2] = s; room.m[2][0] = -s; room.m[2][2] = c;
        room.m[0][3] = 1.0f; room.m[2][3] = 2.0f;
    }
    auto Rendered = [&](int j) { return HeadAt(shownAt[(size_t)j] - 25.0, moving); };
    auto OutAt = [&](int j) {   // when frame j's record is handed out
        if (model == 1) return j + 1 < frames ? shownAt[(size_t)j + 1] + 0.5 : 1e18;
        if (model == 2) return j > 0 ? shownAt[(size_t)j - 1] + 2.0 : -1.0;
        return shownAt[(size_t)j] + (model == 3 ? 9.0 : -1.0);
    };
    FramePoses poses;
    auto Feed = [&](double now) {   // the eight newest records handed out by then, oldest first
        std::vector<FrameEntry> e;
        for (int j = 0; j < frames && OutAt(j) <= now; ++j) {
            FrameEntry f;
            f.frame = (uint32_t)lround(shownAt[(size_t)j] / vsync) + 50000u;
            f.presents = 1;
            f.head = raw ? Mul(Inverse(room), Rendered(j)) : Rendered(j);
            e.push_back(f);
        }
        const size_t n = std::min<size_t>(8, e.size());
        poses.Entries(e.data() + (e.size() - n), (int)n);
    };
    const V3 text = { 0.3f, 1.7f, -3.0f };
    PoseRun r;
    V3 before[FramePoses::kKinds];
    bool hadBefore[FramePoses::kKinds] = {};
    double sumUsed = 0, sumGuess = 0;
    int nUsed = 0, nGuess = 0, captures = 0;
    for (double t = 500.0; t < 30000.0; t += 333.0) {
        const double at = t + (double)(Rand() % 1300) / 100.0;
        int j = 0;
        while (j + 1 < frames && shownAt[(size_t)j + 1] <= at) ++j;   // the frame on display
        Feed(at + 0.3);
        poses.Capture(count ? (uint32_t)j + 1000u : 0u);
        ++captures;
        // the head as the guess has it (half a frame back), in the three spaces
        const M34 guess = HeadAt(at - 22.0, moving);
        const M34 now[3] = { guess, Mul(Inverse(room), guess), M34() };
        const bool valid[3] = { true, true, false };
        Feed(at + 45.0);
        FrameEntry wanted;
        if (poses.Decided() >= FramePoses::kNewer && !poses.Entry(poses.Decided(), &wanted)) Feed(at + 100.0);   // (waited for)
        FrameEntry newest;
        if (poses.Entry(FramePoses::kBase, &newest) || poses.Entry(FramePoses::kOlder, &newest)) r.space = poses.Space(newest.head, now, valid);
        // what the capture shows: the text as the frame's own pose sees it, read a little off
        const float jitter = ((float)(Rand() % 2001) - 1000.0f) * 0.5e-6f * 3.0f;
        const V3 seen = Add(Apply(Inverse(Rendered(j)), text), V3{ jitter, -jitter, 0 });
        M34 pose[FramePoses::kKinds];
        bool has[FramePoses::kKinds] = { true, false, false, false, false };
        pose[FramePoses::kGuess] = guess;
        for (int k = FramePoses::kNewer; k <= FramePoses::kOlder; ++k) {
            FrameEntry e;
            has[k] = poses.Entry(k, &e);
            if (has[k]) pose[k] = FramePoses::ToStanding(e.head, now, r.space);
        }
        if (comp && j >= comp - 1) {   // what the DLL read at the capture's draw
            const M34 read = Rendered(j - (comp - 1)), there = raw ? Mul(Inverse(room), read) : read;
            r.compSpace = poses.Space(there, now, valid, 1);
            pose[FramePoses::kComp] = FramePoses::ToStanding(there, now, r.compSpace);
            has[FramePoses::kComp] = true;
        }
        const int use = poses.Use(has);
        const float offUsed = Length(Sub(Apply(pose[use], seen), text)) / 3.0f * 57.29577951f;
        if (use == FramePoses::kComp) {
            ++r.compUsed;
            r.worstComp = std::max(r.worstComp, offUsed);
        }
        if (t > 15000.0) r.worstLater = std::max(r.worstLater, offUsed);
        const float offGuess = Length(Sub(Apply(guess, seen), text)) / 3.0f * 57.29577951f;
        if (poses.Decided() >= 0) {
            r.worstUsed = std::max(r.worstUsed, offUsed);
            sumUsed += offUsed * offUsed;
            ++nUsed;
        }
        r.worstGuess = std::max(r.worstGuess, offGuess);
        sumGuess += offGuess * offGuess;
        ++nGuess;
        float e[FramePoses::kKinds] = {};
        bool both[FramePoses::kKinds] = {};
        for (int k = 0; k < FramePoses::kKinds; ++k) {
            const V3 here = has[k] ? Apply(pose[k], seen) : V3();
            both[k] = has[k] && hadBefore[k];
            if (both[k]) e[k] = Length(Sub(here, before[k])) / 3.0f;
            before[k] = here;
            hadBefore[k] = has[k];
        }
        const int was = poses.Decided();
        poses.Evidence(e, both);
        if (was < 0 && poses.Decided() >= 0 && !r.decidedAt) r.decidedAt = captures;
        r.everDecided += poses.Decided() >= 0 ? 1 : 0;
        r.counted = poses.Counted();
        if (!poses.CompositorHolds() && !r.compOffAt) r.compOffAt = captures;
    }
    r.decided = poses.Decided();
    r.captures = captures;
    r.compHolds = poses.CompositorHolds();
    for (int k = FramePoses::kNewer; k <= FramePoses::kOlder; ++k) r.bestStill = std::max(r.bestStill, poses.Still(k));
    r.usedRms = nUsed ? (float)sqrt(sumUsed / nUsed) : 0.0f;
    r.guessRms = nGuess ? (float)sqrt(sumGuess / nGuess) : 0.0f;
    return r;
}

} // namespace

int TranslateCoreSelfTest(std::wstring &report)
{
    int fails = 0;
    auto check = [&](bool ok, const std::wstring &what) {
        report += Fmt(L"%s %s\n", ok ? L"ok  " : L"FAIL", what.c_str());
        if (!ok) ++fails;
    };

    // ---- text
    {
        OcrPage p;
        // a two-line English sentence, a separate short line under it, and another column far right
        p.lines.push_back(MakeLine({ Word(L"Please", 100, 100, 80, 24), Word(L"do", 190, 100, 30, 24), Word(L"not", 230, 100, 40, 24),
                                     Word(L"feed", 280, 100, 60, 24), Word(L"the", 350, 100, 40, 24) }));
        p.lines.push_back(MakeLine({ Word(L"avatars", 100, 132, 100, 24), Word(L"today.", 210, 132, 80, 24) }));
        p.lines.push_back(MakeLine({ Word(L"Exit", 100, 164, 50, 24) }));
        p.lines.push_back(MakeLine({ Word(L"Shop", 900, 102, 70, 24) }));
        p.lines.push_back(MakeLine({ Word(L"Big", 100, 400, 120, 70), Word(L"title", 240, 400, 160, 70) }));
        const std::vector<TextBlock> b = GroupText(p, 1536, 1536, L"en");
        bool ok = b.size() == 3;
        const TextBlock *sentence = nullptr, *shop = nullptr, *title = nullptr;
        for (auto &t : b) {
            if (t.text.rfind(L"Please", 0) == 0) sentence = &t;
            if (t.text == L"Shop") shop = &t;
            if (t.text == L"Big title") title = &t;
        }
        ok = ok && sentence && shop && title && sentence->text == L"Please do not feed the avatars today.\nExit" && sentence->lines == 3 &&
             fabsf(sentence->cx - 245) < 1 && fabsf(sentence->cy - 144) < 1 && fabsf(sentence->w - 290) < 1 && fabsf(sentence->h - 88) < 1 &&
             fabsf(sentence->lineH - 24) < 1;
        check(ok, L"text: lines of one sentence are joined, a line after its end stays its own, columns and sizes stay apart");
    }
    {
        OcrPage p;   // Japanese: one character a "word"; a Latin word inside
        p.lines.push_back(MakeLine({ Word(L"VRChat", 50, 50, 120, 30), Word(L"\x3078", 175, 50, 30, 30), Word(L"\x3088", 207, 50, 30, 30),
                                     Word(L"\x3046", 239, 50, 30, 30), Word(L"\x3053", 271, 50, 30, 30), Word(L"\x305D", 303, 50, 30, 30) }));
        p.lines.push_back(MakeLine({ Word(L"\x5165", 50, 88, 30, 30), Word(L"\x53E3", 82, 88, 30, 30) }));
        const std::vector<TextBlock> b = GroupText(p, 800, 600, L"ja");
        check(b.size() == 1 && b[0].text == L"VRChat\x3078\x3088\x3046\x3053\x305D\x5165\x53E3" && b[0].lines == 2,
              L"text: Japanese is joined without spaces, across a wrapped line too");
    }
    {
        OcrPage p;   // turned 90 degrees clockwise: a box right of the centre in the upright picture is below it in the real one
        p.angle = 90;
        p.lines.push_back(MakeLine({ Word(L"Hello", 600, 290, 100, 20) }));
        const std::vector<TextBlock> b = GroupText(p, 1000, 600, L"en");
        check(b.size() == 1 && fabsf(b[0].cx - 500) < 1 && fabsf(b[0].cy - 450) < 1 && b[0].angle == 90,
              L"text: turned text is placed where it is in the picture");
    }
    check(WorthTranslating(L"\x3053\x3093\x306B\x3061\x306F", L"ja") && WorthTranslating(L"\x5165\x53E3", L"ja") &&
              WorthTranslating(L"\x30B2\x30FC\x30E0\x3092\x59CB\x3081\x308B", L"ja") && !WorthTranslating(L"Hello world", L"ja") &&
              WorthTranslating(L"\x30C8\x30A4\x30EC", L"ja") && !WorthTranslating(L"\x4E00\x4E8C", L"ja") &&
              !WorthTranslating(L"\x30FC\x30FC\x30FB", L"ja") && !WorthTranslating(L"\x53E3", L"ja") && !WorthTranslating(L"\x65E5\x76EE", L"ja") &&
              !WorthTranslating(L"12:30", L"ja"),
          L"text: Japanese is worth translating; Latin text, single characters and strokes read as characters are not");
    check(WorthTranslating(L"Exit here", L"en") && !WorthTranslating(L"I", L"en") && !WorthTranslating(L"1 2 3", L"en") &&
              WorthTranslating(L"\xC548\xB155\xD558\xC138\xC694", L"ko") && WorthTranslating(L"\x4F60\x597D\x4E16\x754C", L"zh"),
          L"text: other languages by their letters");
    check(TextSimilarity(L"abcdef", L"abcdef") == 1.0f && fabsf(TextSimilarity(L"abcdef", L"abcxef") - 5.0f / 6.0f) < 1e-4f &&
              TextSimilarity(L"abc", L"xyz") == 0.0f && TextSimilarity(L"", L"abc") == 0.0f,
          L"text: readings are compared by the characters that differ");
    check(ReadingSimilarity(L"Visitors today 2040", L"Visitors today 2042") == 1.0f && WithoutNumbers(L"12:34 \xFF11\xFF12 a7") == L"0:0 0 a0" &&
              ReadingSimilarity(L"Mind the gap between the worlds", L"Mind the gap between the words") >= kSameText &&
              ReadingSimilarity(L"Mind the gap between the worlds", L"Mind a gap between two worlds") < kSameText &&
              ReadingSimilarity(L"Mind the gap between the worlds", L"Mind a gap between two worlds") >= 0.7f &&
              ReadingSimilarity(L"Exit this way", L"Exit that way") < kSameText && ReadingSimilarity(L"\x5165\x53E3", L"\x51FA\x53E3") < kSameText,
          L"text: a reading a character in eight off, or with other numbers, is the same text read again; a short one has to match");
    check(ReadingSimilarity(L"\x51FA\x53E3\x306F\x3053\x3061\x3089", L"\x51FA\x30ED\x306F\x3053\x3061\x3089") == 1.0f &&     // "exit this way": mouth read as ro
              ReadingSimilarity(L"\x30EB\x30FC\x30EB\x3092\x5FC5\x305A", L"\x30EB-\x30EB\x3092\x5FC5\x3059") == 1.0f &&      // the long-vowel mark as a hyphen, zu as su
              ReadingSimilarity(L"\x7B2C\x4E8C \x4F1A\x8B70", L"\x7B2C\x30CB\x4F1A\x8B70") == 1.0f &&                        // two as ni, a space more
              ReadingSimilarity(L"\x5165\x53E3\x306F\x3053\x3061\x3089", L"\x51FA\x53E3\x306F\x3053\x3061\x3089") < 1.0f,     // entrance and exit
          L"text: characters the recogniser takes for one another count as the same in that; other characters don't");
    {
        std::wstring a, b, c, d, e;
        const bool counter = CarryNumbers(L"Visitors today 2040", L"<<VISITORS TODAY 2040>>", L"Visitors today 2042", &a) && a == L"<<VISITORS TODAY 2042>>";
        const bool clock = CarryNumbers(L"\x6B8B\x308A\x6642\x9593 12:34", L"Time left 12:34", L"\x6B8B\x308A\x6642\x9593 12:05", &b) && b == L"Time left 12:05";
        const bool wide = CarryNumbers(L"\x7B2C\xFF13\x7AE0", L"Chapter 3", L"\x7B2C\xFF14\x7AE0", &c) && c == L"Chapter 4";
        const bool same = CarryNumbers(L"5\x4EBA", L"five people", L"5\x4EBA", &d) && d == L"five people";
        const bool words = CarryNumbers(L"5\x4EBA", L"five people", L"6\x4EBA", &e);
        const bool turned = CarryNumbers(L"2026\x5E74" L"11\x6708" L"19\x65E5", L"November 19, 2026", L"2026\x5E74" L"11\x6708" L"20\x65E5", &e);
        const bool count = CarryNumbers(L"Room 12", L"Raum 12", L"Room 1 2", &e);
        check(counter && clock && wide && same && !words && !turned && !count,
              L"text: a translation takes a new reading's numbers where it shows the old ones in their order, and only there");
    }
    {
        TextBlock in, right, top, turned, clear, title;
        in.cx = 500; in.cy = 500; in.w = 400; in.h = 30; in.lineH = 30;
        right = in; right.cx = 1024 - 200 - 30;   // its end 30 pixels from the right edge
        clear = in; clear.cx = 1024 - 200 - 60;
        top = in; top.cy = 40;
        turned = in; turned.angle = 90; turned.cy = 1024 - 230;   // upright: it runs down to near the bottom edge
        title = in; title.w = 800; title.h = 200; title.lineH = 200; title.cx = 1024 - 400 - 100;   // large writing, 100 pixels from the edge
        check(!CutAtEdge(in, 1024, 1024) && CutAtEdge(right, 1024, 1024) && !CutAtEdge(clear, 1024, 1024) && CutAtEdge(top, 1024, 1024) &&
                  CutAtEdge(turned, 1024, 1024) && !CutAtEdge(title, 1024, 1024),
              L"text: a block that reaches the picture's edge is taken for cut off there; one near it, however large, is not");
    }

    // ---- geometry: a headset like the Bigscreen Beyond 2e (its eyes see further down than up, and outwards than inwards)
    EyeView le, re;
    le.l = -1.41254f; le.r = 0.89592f; le.t = -1.31704f; le.b = 0.95767f;
    re.l = -0.92093f; re.r = 1.38990f; re.t = -1.36232f; re.b = 0.93908f;
    le.picW = re.picW = 4572; le.picH = re.picH = 4572;
    le.toHead.m[0][3] = -0.0315f;
    re.toHead.m[0][3] = 0.0315f;
    {
        float px = 0, py = 0;
        const bool ahead = ProjectToPixel(le, { -0.0315f, 0, -5 }, &px, &py);   // straight ahead of the left eye
        const bool ok1 = ahead && fabsf(px - 4572 * 1.41254f / 2.30846f) < 0.5f && fabsf(py - 4572 * 0.95767f / 2.27471f) < 0.5f;
        const V3 ray = PixelRay(le, 1000, 3000);
        float bx = 0, by = 0;
        const bool back = ProjectToPixel(le, Add(EyePosition(le), Scale(ray, 3.7f)), &bx, &by);
        const V3 up = PixelRay(le, 2798, 0), down = PixelRay(le, 2798, 4572);
        check(ok1 && back && fabsf(bx - 1000) < 0.01f && fabsf(by - 3000) < 0.01f && fabsf(up.y - 0.95767f) < 1e-4f && fabsf(down.y + 1.31704f) < 1e-4f,
              L"geometry: pixels and directions agree both ways; straight ahead is above the picture's middle (SteamVR's \"bottom\" is the top edge)");
    }
    {
        // a patch of writing at 0.8, 2 and 6 metres: found again in the right eye, and its distance told
        bool all = true;
        std::wstring got;
        for (float z : { 0.8f, 2.0f, 6.0f }) {
            Gray L, R;
            L.w = L.h = R.w = R.h = 1536;
            L.x0 = 2030; L.y0 = 1157;   // (parts of the pictures around where the eyes look)
            R.x0 = 1054; R.y0 = 1100;
            L.px.assign((size_t)L.w * L.h, 128);
            R.px.assign((size_t)R.w * R.h, 128);
            const float cx = 2700, cy = 1900;
            DrawPattern(L, cx, cy, 300, 60, 11);
            float rx = 0, ry = 0;
            ProjectToPixel(re, Add(EyePosition(le), Scale(PixelRay(le, cx, cy), z)), &rx, &ry);
            DrawPattern(R, rx, ry, 300, 60, 11);
            DrawPattern(L, cx - 500, cy + 300, 200, 40, 5);   // something else in view
            DrawPattern(R, rx - 520, ry + 300, 200, 40, 5);
            float d = 0, sc = 0;
            const bool ok = StereoDepth(L, le, R, re, cx, cy, 300, 60, &d, &sc);
            got += Fmt(L" %.1f m -> %.2f m (%.2f)", z, ok ? d : 0.0f, sc);
            all = all && ok && fabsf(d - z) / z < 0.02f;
            if (z == 2.0f) {
                // the label for it covers the same pixels in both eyes
                const Placement p = PlaceBlock(le, cx, cy, 300, 60, 0, d);
                const V3 corner = Add(Add(p.centre, Scale(p.right, 0.5f * p.width)), Scale(p.up, 0.5f * p.height));
                float lx = 0, ly = 0, qx = 0, qy = 0;
                ProjectToPixel(le, corner, &lx, &ly);
                ProjectToPixel(re, corner, &qx, &qy);
                all = all && fabsf(lx - (cx + 150)) < 0.5f && fabsf(ly - (cy - 30)) < 0.5f && fabsf(qx - (rx + 150)) < 2.5f && fabsf(qy - (ry - 30)) < 1.0f;
            }
        }
        check(all, L"geometry: a text's distance from where it sits in each eye, and the label covers it in both:" + got);
        Gray L, R;
        L.w = L.h = R.w = R.h = 256;
        L.x0 = R.x0 = 2000; L.y0 = R.y0 = 2000;
        L.px.assign(65536, 128);
        R.px.assign(65536, 128);
        float d = 0;
        check(!StereoDepth(L, le, R, re, 2128, 2128, 120, 40, &d), L"geometry: a plain patch has no distance");
        DrawPattern(L, 2128, 2128, 120, 40, 3);   // in the left eye only
        check(!StereoDepth(L, le, R, re, 2128, 2128, 120, 40, &d), L"geometry: a patch one eye alone sees has no distance");
    }
    {
        // depth in the picture's alpha (scale 0.25): a sign 2 m away (0.25 / 2 * 255 = 32) on a wall 5 m away (13),
        // the sky (0), a picture without the shader (255 everywhere)
        const int w = 400, h = 200;
        std::vector<uint8_t> a((size_t)w * h, 13);
        for (int y = 60; y < 140; ++y)
            for (int x = 100; x < 300; ++x) a[(size_t)y * w + x] = 32;
        float d = 0, lo = 0, hi = 0, wall = 0;
        const bool sign = AlphaDepth(a.data(), w, h, 200, 100, 200, 80, 0.25f, &d, &lo, &hi);
        const bool behind = AlphaDepth(a.data(), w, h, 50, 30, 60, 30, 0.25f, &wall);
        std::vector<uint8_t> sky((size_t)w * h, 0), plain((size_t)w * h, 255);
        float none = 0;
        check(sign && fabsf(d - 1.992f) < 0.002f && lo < 1.97f && lo > 1.95f && hi > 2.02f && hi < 2.03f && behind && fabsf(wall - 4.904f) < 0.002f &&
              !AlphaDepth(sky.data(), w, h, 200, 100, 200, 80, 0.25f, &none) && !AlphaDepth(plain.data(), w, h, 200, 100, 200, 80, 0.25f, &none) &&
              !AlphaDepth(a.data(), w, h, 200, 100, 200, 80, 1000.0f, &none),
              Fmt(L"geometry: the distance from depth in the picture's alpha (%.3f m, standing for %.3f to %.3f; the wall %.2f m); none where the "
                  L"alpha holds no depth", d, lo, hi, wall));
    }
    {
        // what a text looks like, found again in a later picture: the same writing a little off and fainter,
        // twice the size in a picture twice as wide, with part of it out of the picture; not a plain wall,
        // other writing, or the place mostly out of the picture
        auto blank = [](int w, int h, int x0, int y0) {
            Gray g;
            g.w = w; g.h = h; g.x0 = x0; g.y0 = y0;
            g.px.assign((size_t)w * h, 128);
            return g;
        };
        Gray first = blank(400, 200, 1000, 2000), off = first, plain = first, other = first;
        DrawPattern(first, 1200, 2100, 150, 36, 21);
        DrawPattern(off, 1205, 2097, 150, 36, 21);   // 5 pixels right, 3 up, at a quarter of the contrast
        for (uint8_t &v : off.px) v = (uint8_t)(128 + ((int)v - 128) / 4);
        DrawPattern(other, 1200, 2100, 150, 36, 22);
        Gray twice = blank(800, 400, 2000, 4000);
        for (int y = 0; y < 400; ++y)
            for (int x = 0; x < 800; ++x) twice.px[(size_t)y * 800 + x] = first.at(x / 2, y / 2);
        Gray most = blank(200, 200, 1180, 2000), little = blank(200, 200, 1230, 2000);   // 63% and 30% of the text's place in them
        for (Gray *g : { &most, &little })
            for (int y = 0; y < 200; ++y)
                for (int x = 0; x < 200; ++x) g->px[(size_t)y * 200 + x] = first.at(x + g->x0 - 1000, y);
        const Patch p = TakePatch(first, 4572, 1200, 2100, 150, 36);
        const float fSame = FindPatch(first, 4572, p, 1200, 2100, 8), fOff = FindPatch(off, 4572, p, 1200, 2100, 8),
                    fTwice = FindPatch(twice, 9144, p, 2400, 4200, 16), fMost = FindPatch(most, 4572, p, 1200, 2100, 8),
                    fPlain = FindPatch(plain, 4572, p, 1200, 2100, 8), fOther = FindPatch(other, 4572, p, 1200, 2100, 8),
                    fLittle = FindPatch(little, 4572, p, 1200, 2100, 8);
        check(p.Any() && !TakePatch(most, 4572, 1200, 2100, 150, 36).Any() && fSame > 0.99f && fOff >= 0.9f && fTwice >= 0.9f && fMost >= 0.9f &&
                  fPlain < 0.2f && fOther < 0.3f && fLittle == 0.0f && kSamePicture > 0.3f && kSamePicture < 0.9f,
              L"picture: a text's place is found again (itself " + Fmt(L"%.2f, off and faint %.2f, twice the size %.2f, part of it %.2f) and "
              L"told from a plain wall (%.2f), other writing (%.2f) and a place mostly out of the picture (%.2f)", fSame, fOff, fTwice, fMost, fPlain,
                                                                    fOther, fLittle));
    }

    // ---- colours and labels
    {
        const int W = 200, H = 60;
        std::vector<uint32_t> px((size_t)W * H, 0xff284c9cu);   // blue
        for (int y = 20; y < 40; ++y)
            for (int x = 20; x < 180; x += 7)
                for (int k = 0; k < 2; ++k) px[(size_t)y * W + x + k] = 0xfff0e8e0u;   // light strokes
        uint32_t bg = 0, ink = 0;
        TextColours(px.data(), W, H, W, 100, 30, 180, 50, &bg, &ink);
        check((bg & 0xffffffu) == 0x284c9cu && Lum(ink) > 200, L"colours: the background and the ink are taken from the picture");
        std::vector<uint32_t> flat((size_t)W * H, 0xffe0e0e0u);
        TextColours(flat.data(), W, H, W, 100, 30, 180, 50, &bg, &ink);
        check((bg & 0xffffffu) == 0xe0e0e0u && Lum(ink) < 60, L"colours: ink that can't be told from the background becomes black or white");
    }
    {
        const LabelPicture a = DrawLabel(L"Entrance", 240, 48, 40, 0x284c9cu, 0xf0f0f0u);
        size_t inkPx = 0, bgPx = 0;
        for (uint32_t p : a.px) {
            if ((p & 0xffffffu) == 0x284c9cu) ++bgPx;
            else if (Lum(p) > 150) ++inkPx;
        }
        const bool ok1 = a.w == 360 && a.h == 72 && a.grow == 1.0f && bgPx > a.px.size() / 2 && inkPx > 200 && (a.px[0] & 0xffffffu) == 0x284c9cu &&
                         (a.px[0] >> 24) == 255;
        const LabelPicture b = DrawLabel(L"Please do not feed the avatars on the way to the exit, thank you very much", 120, 30, 26, 0x202020u, 0xf0f0f0u);
        const LabelPicture c = DrawLabel(L"Wide", 3000, 400, 300, 0, 0xffffffu);
        check(ok1 && b.grow > 1.0f && b.fontPx >= 10.9f && b.w > 180 && c.w <= 990 && c.h <= 990,
              Fmt(L"labels: a translation is drawn on the text's background; a long one gets a larger label (%.2fx at %.0f px), none a "
                  L"texture of 1000 pixels", b.grow, b.fontPx));
    }

    // ---- the head's pose for a capture
    {
        const M34 a = HeadAt(100.0), b = HeadAt(160.0);
        const M34 back = Mul(Inverse(a), a);
        check(TurnBetween(a, a) < 1e-3f && fabsf(TurnBetween(a, b) - fabsf(YawAt(160.0) - YawAt(100.0))) < 0.01f &&
              TurnBetween(back, M34()) < 1e-3f && Length(PositionOf(back)) < 1e-5f,
              Fmt(L"poses: the turn between two poses (%.3f degrees), and a pose's inverse", TurnBetween(a, b)));
    }
    {
        // SteamVR's records handed out as each frame is first shown, a millisecond before the compositor draws it
        const PoseRun r = RunPoses(0, true, false, true);
        check(r.decided == FramePoses::kBase && r.decidedAt <= 40 && r.counted && r.worstUsed < 0.06f && r.guessRms > 4.0f * r.usedRms,
              Fmt(L"poses: records that come with their frames: texts stay stillest with %s, known after %d captures; from then on they are placed "
                  L"within %.3f degrees (the guess: %.2f in the middle, %.2f at worst)", FramePoses::KindName(r.decided), r.decidedAt, r.worstUsed,
                  r.guessRms, r.worstGuess));
        // ... when the frame has been shown and the next one comes
        const PoseRun late = RunPoses(1, true, false, true);
        check(late.decided == FramePoses::kNewer && late.worstUsed < 0.06f,
              Fmt(L"poses: records that come a frame late: %s is the one (within %.3f degrees)", FramePoses::KindName(late.decided), late.worstUsed));
        // ... when the game starts on the frame, a frame before it is shown
        const PoseRun early = RunPoses(2, true, false, true);
        check(early.decided == FramePoses::kOlder && early.worstUsed < 0.06f,
              Fmt(L"poses: records that come a frame early: %s is the one (within %.3f degrees)", FramePoses::KindName(early.decided), early.worstUsed));
        // ... 9 ms after the frame is first shown: one capture in five is noticed before its record is there
        const PoseRun mid = RunPoses(3, true, false, true);
        const PoseRun midBlind = RunPoses(3, false, false, true);
        check(mid.decided == FramePoses::kBase && mid.counted && mid.worstUsed < 0.06f && midBlind.decided == -1 && midBlind.everDecided == 0,
              Fmt(L"poses: records that come while their frame is shown: by the DLL's count of frames each capture gets its own (within %.3f degrees); "
                  L"without the count no kind is right every time (the best in %.0f%% of the readings), and the guess stays", mid.worstUsed,
                  100.0f * midBlind.bestStill));
        // the records' poses in the raw tracking space, a room turned and shifted against the standing one
        const PoseRun raw = RunPoses(0, true, true, true);
        check(raw.space == 1 && raw.decided == FramePoses::kBase && raw.worstUsed < 0.06f,
              Fmt(L"poses: records in the raw tracking space are found to be (space %d) and brought to the standing one (within %.3f degrees)", raw.space,
                  raw.worstUsed));
        // a head that holds still says nothing about which record it is
        const PoseRun still = RunPoses(0, true, false, false);
        check(still.decided == -1 && still.worstUsed < 0.06f, L"poses: while the head is still nothing is decided, and nothing needs to be");
    }
    {
        // the compositor's own record of the frame comes with each capture: used from the first one on, whatever SteamVR's
        // frame records are like (here: no kind of them is right every time)
        const PoseRun own = RunPoses(3, false, false, true, 1);
        check(own.compUsed == own.captures && own.compHolds && own.worstComp < 0.06f,
              Fmt(L"poses: the compositor's own record of a capture's frame is used from the first capture on (%d of %d), the text within "
                  L"%.3f degrees", own.compUsed, own.captures, own.worstComp));
        // ... in the raw tracking space
        const PoseRun ownRaw = RunPoses(0, true, true, true, 1);
        check(ownRaw.compSpace == 1 && ownRaw.compUsed == ownRaw.captures && ownRaw.worstComp < 0.06f,
              Fmt(L"poses: the compositor's record in the raw tracking space is found to be (space %d) and brought to the standing one "
                  L"(within %.3f degrees)", ownRaw.compSpace, ownRaw.worstComp));
        // ... read a frame off: the readings show it, it is left aside, and SteamVR's record of the frame is used
        const PoseRun off = RunPoses(0, true, false, true, 2);
        check(!off.compHolds && off.compOffAt > 0 && off.compOffAt <= 40 && off.decided == FramePoses::kBase && off.worstLater < 0.06f,
              Fmt(L"poses: a compositor's record that is a frame off does not keep texts still: left aside after %d captures, and %s is "
                  L"used (within %.3f degrees from then on)", off.compOffAt, FramePoses::KindName(off.decided), off.worstLater));
        // ... a frame off, with no frame records to fall back on: the guess
        const PoseRun offBlind = RunPoses(3, false, false, true, 2);
        check(!offBlind.compHolds && offBlind.decided == -1,
              Fmt(L"poses: ... and with no record of SteamVR's that is right every time, the guess is (left aside after %d captures)",
                  offBlind.compOffAt));
    }
    return fails;
}

} // namespace app
