// Speech captions (speech.h): the plain parts, without sound, network or SteamVR. All of it is covered by
// vrupscale.exe --test-speech.
#pragma once

#include <stdint.h>
#include <string>
#include <vector>

namespace app {

// ---- what the speech runtime says: the JSON events of its realtime socket ----------------------------

struct SpeechWord {
    std::wstring text;
    int speaker = 0;   // 1, 2, ...; 0: not told
};
struct SpeechEvent {
    enum Kind { Other, Session, Delta, Final, Error } kind = Other;
    std::wstring text;               // Delta: the piece added to the utterance; Final: the whole utterance; Error: the message
    double audio = 0;                // seconds of sound heard so far
    std::vector<SpeechWord> words;   // Final: its words (for Japanese, its characters) with who said them
};
bool ParseSpeechEvent(const std::string &json, SpeechEvent &e);
// The settings sent once before the sound: 16-bit mono at sampleRate, the language spoken ("ja-JP"; "" lets the
// runtime tell), speakers told apart or not, and how long a pause ends an utterance.
std::string SpeechSessionUpdate(int sampleRate, const std::wstring &language, bool speakers, int endpointMs);
// The runtime's name for a language the app keeps as "ja" or "en-US" ("" for one it should tell by itself).
std::wstring SpeechLanguageCode(const std::wstring &source);

// ---- utterances into sentences -----------------------------------------------------------------------

// Letters and digits of a text, those of Chinese, Japanese and Korean writing counted twice (they say more).
int TextWeight(const std::wstring &s);

struct Sentence {
    uint32_t id = 0;
    std::wstring text;
    int speaker = 0;   // 0 until the utterance is over (Tag)
};
struct SpeakerTag {
    uint32_t id = 0;
    int speaker = 0;
};

// Takes the runtime's pieces of an utterance and hands out its sentences as they are complete, so that a long
// utterance is translated while it is still being spoken. What is left when the utterance ends comes then, split
// where another speaker takes over.
class SpeechText {
public:
    void Delta(const std::wstring &piece, std::vector<Sentence> &done);
    void Final(const std::wstring &text, const std::vector<SpeechWord> &words, std::vector<Sentence> &done, std::vector<SpeakerTag> &tags);
    std::wstring Pending() const;   // heard in this utterance and not yet part of a sentence
    void Reset();

private:
    struct Out { uint32_t id; int from, to; };   // a sentence handed out: its letters in the utterance
    std::wstring utt_;
    size_t cut_ = 0;
    std::vector<Out> out_;
    uint32_t next_ = 1;
};

// ---- the caption bar ---------------------------------------------------------------------------------

struct CaptionLine {
    std::wstring text;
    int speaker = 0;
    bool faint = false;   // not translated yet
};
struct CaptionPicture {
    int w = 0, h = 0;
    std::vector<uint32_t> px;   // BGRA rows from the top, straight alpha
    int lines = 0;              // how many of the lines are in it (the newest ones)
};
// The newest lines that fit in maxRows rows of text, the newest at the bottom. width under 1000 pixels: vrupscale's
// DLL takes a texture of 1000 and more for an eye's picture.
CaptionPicture DrawCaptions(const std::vector<CaptionLine> &lines, int width, float fontPx, int maxRows);
uint32_t SpeakerColour(int speaker);   // 0xRRGGBB

// Where the bar sits: downDeg under straight ahead, widthDeg wide, distance metres from the eyes, facing them,
// its middle moved up by rise metres along itself (a bar with more rows grows upwards, its bottom edge stays).
// m: the head-to-bar transform SteamVR takes (HmdMatrix34_t).
void CaptionPlace(float downDeg, float widthDeg, float distance, float rise, float *widthMetres, float m[3][4]);

// How long a caption stays once its translation shows (ms): longer for more text.
uint32_t CaptionHoldMs(const std::wstring &text);

// ---- sound -------------------------------------------------------------------------------------------

// 48 kHz to 16 kHz (mono, 16 bit): a low-pass, then every third sample. state: 32 samples kept between calls.
struct Downsample3 {
    int16_t tail[32] = {};
    int phase = 0;
    void Run(const int16_t *in, size_t n, std::vector<int16_t> &out);
};
int SoundPeak(const int16_t *s, size_t n);   // the largest absolute sample

int SpeechCoreSelfTest(std::wstring &report);

} // namespace app
