// Captions for what people say in a VR game: speech in one language, read in another.
//
// While it is on, the app listens to the sound VRChat plays (sound.h: Windows hands over a copy; nothing is
// loaded into VRChat), has it turned into text on this computer, sends each finished sentence to DeepL with the
// user's key (deepl.h), and shows the translations as a caption bar that stays low in the view (a SteamVR
// overlay that follows the head).
//
// Speech to text is NVIDIA's NeMo-Speech runtime with its Nemotron speech model, which the user puts into a
// folder ([speech] folder; by default "speech" beside the app, else in the settings folder). The app starts that
// runtime's own program as a helper process: on the CPU, with two threads, at low priority, answering on this
// computer only (127.0.0.1) and only with a key made for the run. The sound goes to it over that local
// connection; text comes back as it is spoken, and with each finished utterance who said which word.
//
// Off this computer go the sentences heard, to DeepL, and nothing else: no sound. Nothing is sent without a
// key, and nothing while SteamVR isn't running (there would be nowhere to show it).
//
// Settings: [speech] in the settings file (enabled, folder, program, speakers, threads, language, pauseMs,
// down, width, distance, textSize, rows, original, charsPerMinute, log); the DeepL key and the two languages are
// Translation's ([translate] deeplKey, source, target).
//
// Tests: VRUPSCALE_SPEECH_URL=ws://127.0.0.1:<port> stands in for the runtime (test/fake_speech.py; none is
// started then), VRUPSCALE_SPEECH_WAV for the game's sound (sound.h), VRUPSCALE_SPEECH_LOG names the log (the
// helper's own messages, speech-runtime.log, then go next to it instead of the settings folder).
#pragma once

#include <stdint.h>
#include <string>

namespace app {

struct SpeechStatus {
    enum State { Off, NoFiles, NoKey, NoSteamVR, NoProgram, Starting, Running, Trouble };
    State state = Off;
    std::wstring line;   // for the page: what it is doing, or what it needs
};

void SpeechStart();              // its threads (once; they idle while it is off)
void SpeechStop();               // before the app exits: the bar goes, the helper process ends
void SpeechSet(bool on);         // the switch
void SpeechReload();             // [speech] or [translate] in the settings file changed
SpeechStatus SpeechGetStatus();
bool SpeechWantsLink();          // it is on: the app keeps its connection to SteamVR open

int SpeechSelfTest(std::wstring &report);

} // namespace app
