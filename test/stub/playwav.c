// Plays a WAV file through the default sound output and exits: a program whose sound vrupscale.exe can capture
// in a test of its captions for speech ([speech] program=playwav.exe), in place of VRChat.
// Build: gcc -O1 -municode -o playwav.exe test/stub/playwav.c -lwinmm
// Run:   playwav.exe <file.wav> [times]
#include <windows.h>
#include <mmsystem.h>
#include <stdlib.h>

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) return 2;
    const int times = argc > 2 ? _wtoi(argv[2]) : 1;
    for (int i = 0; i < times; ++i)
        if (!PlaySoundW(argv[1], NULL, SND_FILENAME | SND_SYNC | SND_NODEFAULT)) return 1;
    return 0;
}
