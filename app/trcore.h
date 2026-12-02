// The parts of the translation feature (translate.h) that are plain computation: recognised words
// into blocks of text worth translating, where a block is in space from where it sits in each eye's
// picture, the colours to draw it in, and the picture of a translation. No SteamVR, no Direct3D, no
// network here, so TranslateCoreSelfTest covers all of it.
#pragma once

#include "ocr.h"

#include <stdint.h>
#include <string>
#include <vector>

namespace app {

// ---- text ---------------------------------------------------------------------------------------

// A block of text as it was read: one or more lines that belong together.
struct TextBlock {
    std::wstring text;      // what goes to the translator (lines of one sentence joined, others on lines of their own)
    float cx = 0, cy = 0;   // centre, in the picture's pixels
    float w = 0, h = 0;     // size along and across the text's direction
    float angle = 0;        // degrees clockwise the text is turned
    float lineH = 0;        // one line's height
    int lines = 0;
};
// Words into lines and lines into blocks. lang: the language read ("ja", "en-US"); it decides whether
// words are joined with spaces.
std::vector<TextBlock> GroupText(const OcrPage &page, int picW, int picH, const std::wstring &lang);
// Is this text of that language, and enough of it to be worth a translation? (The recogniser also
// "reads" a few characters into railings, tiles and fur.)
bool WorthTranslating(const std::wstring &text, const std::wstring &lang);
// How alike two readings of a text are: 1 the same, 0 nothing in common (the recogniser's reading of
// the same sign changes by a character now and then).
float TextSimilarity(const std::wstring &a, const std::wstring &b);
// A text with each number in it replaced by one 0: texts that differ in their numbers alone (a
// counter, a clock) have the same.
std::wstring WithoutNumbers(const std::wstring &text);
// How alike two readings are, with their numbers left out and the characters the recogniser takes
// for one another counted as the same (voiced and plain kana, the long-vowel mark and a hyphen,
// ni and two; spaces and commas come and go): what tells a text read again from another text.
float ReadingSimilarity(const std::wstring &a, const std::wstring &b);
// Two readings this alike are taken for one text, and the translator is asked about it once: they
// differ by a character in eight at most.
constexpr float kSameText = 0.875f;
// The translation of `known` made to fit `now`, a reading of the same text with other numbers in
// it: the numbers of `now` in place of the translation's. False if that can't be done: the two
// readings hold different counts of numbers, or the translation doesn't show those of `known`, in
// their order ("5 people" as "five people", a date turned round).
bool CarryNumbers(const std::wstring &known, const std::wstring &translation, const std::wstring &now, std::wstring *out);
// Does the block reach the edge of the picture it was read in (to within about a line's height,
// and no more than a 25th of the picture)? Then its text probably goes on beyond the edge, and
// what was read is a part of it.
bool CutAtEdge(const TextBlock &b, int picW, int picH);
std::wstring LanguageName(const std::wstring &tag);   // "ja" -> "Japanese" (the tag itself if not known)

// ---- geometry -----------------------------------------------------------------------------------

struct V3 {
    float x = 0, y = 0, z = 0;
};
struct M34 {
    float m[3][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };   // OpenVR's HmdMatrix34_t: rotation and position
};
V3 Apply(const M34 &m, const V3 &p);       // a point
V3 Rotate(const M34 &m, const V3 &d);      // a direction
M34 Mul(const M34 &a, const M34 &b);       // a after b
V3 Sub(const V3 &a, const V3 &b);
V3 Add(const V3 &a, const V3 &b);
V3 Scale(const V3 &a, float s);
float Dot(const V3 &a, const V3 &b);
float Length(const V3 &a);
V3 Normalized(const V3 &a);

// One eye's picture: its projection as SteamVR reports it (IVRSystem::GetProjectionRaw: left, right,
// top, bottom, where "bottom" is the tangent at the picture's top edge and "top" the one at its
// bottom edge, counted upwards), where the eye is in the head, and the picture's size in pixels.
struct EyeView {
    float l = -1, r = 1, t = -1, b = 1;
    M34 toHead;
    float picW = 1, picH = 1;
};
// A pixel of the eye's picture (from its top left) as a direction in the head's space (x right, y up,
// -z forward; not normalised: its length along the eye's forward axis is 1), and back.
V3 PixelRay(const EyeView &e, float px, float py);
bool ProjectToPixel(const EyeView &e, const V3 &headPoint, float *px, float *py);
V3 EyePosition(const EyeView &e);

// A grey picture: part of an eye's picture, starting at (x0, y0) of it.
struct Gray {
    int w = 0, h = 0;
    int x0 = 0, y0 = 0;
    std::vector<uint8_t> px;
    uint8_t at(int x, int y) const { return px[(size_t)y * w + x]; }
};
// How far away the patch (cx, cy, w, h; pixels of the left eye's picture) is, from where the same
// patch shows in the right eye's picture: the distance along the left eye's forward axis in metres.
// False if it can't be told (no clear match, or the patch is not in the right picture).
bool StereoDepth(const Gray &left, const EyeView &le, const Gray &right, const EyeView &re, float cx, float cy, float w, float h,
                 float *depth, float *score = nullptr);

// How far away what a box of a picture shows is, from depth that an avatar's shader wrote into the
// picture's alpha ([temporal] depth=alpha: alpha = scale / distance in metres along the view axis,
// in 8 bits). alpha: the captured part's alpha, w x h; the box in its pixels. The distance is that
// of the middle value under the box's inner part; nearest and farthest: what that value can stand
// for (one step of the 8 bits is 3% of the distance at 2 m with the scale 0.25, 6% at 4 m: coarser
// than the two eyes tell it). False where the alpha holds no distance: 0 (nothing wrote there: the
// sky, or too far away), 255 (what every opaque thing has without the shader), or one that would be
// nearer than 0.3 m or farther than 100 m.
bool AlphaDepth(const uint8_t *alpha, int w, int h, float cx, float cy, float bw, float bh, float scale, float *depth,
                float *nearest = nullptr, float *farthest = nullptr);

// A small copy of what a text looks like in the picture, to tell later whether the picture there is
// still the same. The recogniser can't be asked: of a short word (three to five characters) Windows'
// reads nothing in a third to three quarters of the pictures, with the word there all the while.
struct Patch {
    int w = 0, h = 0;       // cells
    float cell = 1;         // how many of the picture's pixels a cell is across
    float boxW = 0, boxH = 0;   // the box it was taken from, in those pixels
    float picW = 0;         // the eye picture's width when it was taken (a game changes its render size)
    std::vector<float> v;   // the cells' brightness
    bool Any() const { return w > 0; }
};
// The box (cx, cy, w, h; the eye picture's pixels) as it shows in the captured part `g` of a picture
// picW wide. Empty if the box is not all in `g`.
Patch TakePatch(const Gray &g, float picW, float cx, float cy, float w, float h);
// How well the patch is found again about (cx, cy) in another capture: the best zero-mean correlation
// over shifts of up to `reach` pixels, over the cells that are in `g` (six in ten have to be). 0 if
// the picture there is plain, or too little of the place is in `g`. It looks within 6 pixels first,
// and no further if that gives `enough`.
float FindPatch(const Gray &g, float picW, const Patch &p, float cx, float cy, float reach, float enough = 2.0f);
// From this correlation on, the picture under a label is taken to be what it was when its text was read.
constexpr float kSamePicture = 0.6f;

// Where a label goes: a flat rectangle in the head's space.
struct Placement {
    V3 centre, right, up;   // unit axes; it faces along right x up
    float width = 0, height = 0;   // metres
    float depth = 0;
};
// The rectangle that covers a block of the left eye's picture (centre, size, angle as TextBlock) at
// that depth, parallel to the picture.
Placement PlaceBlock(const EyeView &le, float cx, float cy, float w, float h, float angleDeg, float depth);

// ---- the head's pose for a capture ---------------------------------------------------------------

M34 Inverse(const M34 &m);                        // of a rotation and a position
float TurnBetween(const M34 &a, const M34 &b);    // degrees between two poses' orientations
V3 PositionOf(const M34 &m);

// SteamVR's record of a game frame (IVRCompositor::GetFrameTiming).
struct FrameEntry {
    uint32_t frame = 0;      // SteamVR's frame index
    uint32_t presents = 0;   // how often the frame had been shown when this was read
    M34 head;                // the head's pose the game rendered the frame with, in the space SteamVR keeps it in
};

// Which of SteamVR's frame records belongs to a capture, so that its texts are placed with the pose
// the captured frame was rendered with and not with a guess at it.
//
// Three things about those records are not written down anywhere and are found out here, while it
// runs, with the guess as what is used until they are:
//   - Which record. The records are numbered as they come (Entries), and the DLL counts the game
//     frames the compositor shows (a capture carries the count, `shown`). The two run in step, so
//     the difference between the newest record when a capture is noticed and the capture's count is
//     the same for every capture, but for a capture taken just as a frame changes. The difference
//     most captures agree on gives each capture its "base" record. Without a count from the DLL the
//     base is the newest record when the capture was noticed.
//   - Whether that base is the frame captured, or the record after it, or the one before
//     (SteamVR may hand out a frame's record before the frame is shown, or after). Settled by what
//     the poses are for: a text read again while the head turns stays where it was in the world
//     with the right pose and jumps with a wrong one (Evidence).
//   - Which tracking space the poses are in (Space).
//
// One more kind of pose comes with the capture itself where the DLL can read it (kComp): SteamVR's
// compositor's own record of the frame its draw shows, read at the draw the picture was taken at
// (src/compositor.cpp). That is the frame's pose by how it is read, so it is used first (Use), and the
// records above are what is used when it isn't there. The readings judge it like the others: it is
// left aside only once they make sure that it doesn't keep texts still (CompositorHolds).
class FramePoses {
public:
    enum { kGuess = 0, kNewer = 1, kBase = 2, kOlder = 3, kComp = 4, kKinds = 5 };
    static const wchar_t *KindName(int kind);

    void Reset();
    // SteamVR's records as they are now, oldest first. Returns how many were new.
    int Entries(const FrameEntry *e, int n);
    // A capture has been noticed (Entries called just before): the DLL's count of frames shown when
    // it was taken, 0 if it gave none.
    void Capture(uint32_t shown);
    // The capture's record of that kind (kNewer, kBase, kOlder). False while it is not there.
    bool Entry(int kind, FrameEntry *e) const;
    bool Counted() const { return counted_; }     // the base was found by counting frames
    bool Changing() const { return changing_; }   // a record was seen to change after it first appeared
    int Known() const { return (int)seq_.size(); }
    // The record `back` places before the newest known (0: the newest). False: there is none.
    bool Recent(int back, FrameEntry *e) const;

    // Which tracking space the records' poses are in: 0 the standing space, 1 the raw one, 2 the
    // seated one. now[]: the head's pose at one moment in those three (valid[]: which were had).
    // The space in which the records lie nearest the head, over the last captures. which: 0 SteamVR's
    // frame records, 1 the compositor's own (each is kept track of by itself).
    int Space(const M34 &pose, const M34 now[3], const bool valid[3], int which = 0);
    static M34 ToStanding(const M34 &pose, const M34 now[3], int space);

    // A text read at two captures running: how far apart (radians, as seen from the head) the two
    // readings put it in the world with each kind of pose; has[]: which kinds were there both
    // times. Counts only where the kinds differ enough to tell them apart.
    void Evidence(const float e[kKinds], const bool has[kKinds]);
    int Decided() const { return decided_; }      // the kind that keeps texts still, -1 while that is not known
    float Rms(int kind, float *weight = nullptr) const;   // radians, over the readings that counted
    float Still(int kind) const;                  // the share of those in which the kind kept the text still
    // False once the readings make sure that the compositor's record doesn't keep texts still.
    bool CompositorHolds() const { return !compOff_; }
    // The kind a capture's texts are placed with, of those it has: the one forced (0 or more), else
    // the compositor's record while it holds, else the record found (Decided), else the guess.
    int Use(const bool has[kKinds], int forced = -1) const;

private:
    struct Rec {
        FrameEntry e;
        long long number = 0;
    };
    std::vector<Rec> seq_;             // the records known, oldest first (the last 256)
    long long next_ = 1;
    std::vector<long long> offsets_;   // newest record's number minus the capture's count, of the last captures
    uint32_t lastShown_ = 0;
    long long base_ = -1;
    bool counted_ = false, changing_ = false;
    float spaceCost_[2][3] = {};
    double sum2_[kKinds] = {}, weight_[kKinds] = {}, good_[kKinds] = {};
    int decided_ = -1;
    bool compOff_ = false;
};

// ---- colours and the label's picture ------------------------------------------------------------

// The colours a text is written in: its background and its ink, from the picture (32-bit BGRA rows,
// `stride` pixels apart) inside the box.
void TextColours(const uint32_t *bgra, int picW, int picH, int stride, float cx, float cy, float w, float h, uint32_t *background,
                 uint32_t *ink);

struct LabelPicture {
    int w = 0, h = 0;
    std::vector<uint32_t> px;   // BGRA, opaque
    float grow = 1;             // how much larger than the text's own box it had to be, per axis
    float fontPx = 0;
};
// The translation drawn to cover a box of boxW x boxH pixels (lineH: a line's height there): on the
// background colour, wrapped, as large as fits up to the original's size. A translation that does
// not fit at a readable size gets a larger picture (grow). Needs GDI+ started (ui::Startup).
LabelPicture DrawLabel(const std::wstring &text, float boxW, float boxH, float lineH, uint32_t background, uint32_t ink);

int TranslateCoreSelfTest(std::wstring &report);

} // namespace app
