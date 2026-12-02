// The sound one program plays, as it plays: Windows' process loopback (Windows 10 version 2004 and later).
// Windows' sound engine hands over a copy of what that program and the programs it started send to the speakers;
// nothing is loaded into the program and nothing of it is read. Other programs' sound is not in it.
//
// A thread of its own finds the program by its file name ("VRChat.exe"), captures while it runs, and looks for it
// again when it has closed. The sound comes out as 16 kHz mono, 16 bits.
//
// VRUPSCALE_SPEECH_WAV (tests): a WAV file (16 kHz, mono, 16 bits) is "played" at its own speed instead, once.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>

namespace app {

struct SoundState {
    enum Kind { Stopped, NoProgram, Listening, Failed } kind = Stopped;
    std::wstring error;      // Failed: why (it is tried again every few seconds)
    unsigned long pid = 0;   // Listening: the program's process
};

constexpr int kSoundRate = 16000;

// Is the program running? (From the list of running programs. With the tests' sound file: always.)
bool SoundProgramRunning(const std::wstring &exeName);
void SoundStart(const std::wstring &exeName);   // (already running for that name: nothing)
void SoundStop();
SoundState SoundGetState();
// The samples captured since the last call, at most max. What nobody reads for five seconds is dropped.
size_t SoundRead(int16_t *out, size_t max);

} // namespace app
