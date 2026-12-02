# vrupscale: notes for Claude

vrupscale upscales VR eye images inside SteamVR's compositor. It has two parts:
- **`dxgi.dll`:** a proxy DLL that sits next to `vrcompositor.exe` in `SteamVR\bin\win64`. It hooks D3D11 and replaces each eye texture the compositor samples with an upscaled "proxy". There are three modes: Temporal (TAAU with motion estimated from colour alone; the game supplies no motion vectors), FSR 1 and bilinear.
- **`vrupscale.exe`:** the control app. It installs the DLL, changes settings live over shared memory, sets VRChat's SteamVR resolution and updates itself from GitHub releases. It also translates text in view (see "Open: Translation"), from pictures the DLL hands it, and captions what people say in VRChat (see "Open: speech captions").

The README covers user-facing behaviour, every setting and the build. This file holds what the README doesn't: the working rules, the build on Windows, the code map, and the work in progress.

The owner's repository is `Zakhazerd/vrupscale` on GitHub. Their setup:
- RTX 3090, Bigscreen Beyond 2e with eye tracking, VRChat (around 22 fps in heavy worlds).
- Native 1× on 4572×4572 per-eye textures.
- Temporal area 0.6 (0.5 while following the gaze), Moving objects (`localTrust`) 0.8, `residualTol` 0.9, Bilinear edges on.
- Sharpness 1.0, Sharpness area 0.8 while following the gaze.

The `u1` variant in `tools/ab/run.sh` uses these settings.

## Rules

- **Branches.** Work on `dev`; commit and push to `dev` freely. Merging or pushing to `main` needs the owner's explicit OK every time. Pushing `main` runs `.github/workflows/release.yml`, which publishes a GitHub release whenever `VU_VERSION_STR` (in `src/common.h`) has no release yet, and every installed app then offers that release as an update.
- **Commit messages.** End them with `Co-Authored-By: Claude <model> <noreply@anthropic.com>` only. No `Claude-Session:` trailer and no session links.
- **CHANGELOG.md.** Write only what users notice, concisely. No "X is unchanged" notes, and no UI placement details unless something moved. Add the entry when a change is going into a release, not for every experiment on `dev`.
- **Don't bring back:**
  - Frame generation. It was tried and rejected.
  - Patching SteamVR's own shaders or compositor internals beyond the D3D11 hooks we have. That was ruled out.
  - Anything loaded into VRChat's process. EAC protects it; vrupscale only ever touches `vrcompositor.exe`.
- **Licences.** Ported code keeps its licence: `third_party/ffx/LICENSE*.txt`, shipped in `LICENSES/` by `tools/package.sh`. Most of AMD's FidelityFX SDK 2.x is under a binary-only licence. Its `Kits/FidelityFX/docs/license.md` lists the files that are MIT, so check that list before porting anything else from it.
- **Translation's network use.** The owner chose DeepL, with a key of their own (2026-11-18). The recognised texts go there and nothing else goes anywhere: no pictures, no other service, no telemetry. Ask the owner before adding a provider or sending anything more. Never put a real key in a test, a log or a commit; tests use `test/fake_deepl.py` on 127.0.0.1. Speech captions (the owner's choice of 2026-12-01) send the sentences heard to DeepL the same way; the sound itself stays on the PC, with NVIDIA's speech runtime run locally and reachable from this PC only. The app downloads none of that runtime or its models: ask before it does.
- **Working with the owner.** No flattery. Don't ask them for what you can work out or look up. Report when something is done rather than sending progress updates. Give a plain account of what was measured and what wasn't.

## Writing for users

These rules are for the README, the change log, tooltips and other text in the app. They come from the owner's own edits of the 0.7.0 README (2026-11-23).

1. No status disclaimers or notes on how something was tested: not "tried in a headset only briefly", "not measured", or "that is reasoning, not a promise".
2. No internals or measurements. How it works, dB figures and test results belong in this file and in commit messages.
3. Say what the user sees and does, not the steps behind it. Leave out the update's checksum steps and the crop's size in pixels.
4. No repeated sections and no reassurance lines, such as "the defaults are a good start".
5. Everyday PC words: "mouse over", "toggles", "space bar", "desktop app". Not "point at", "hold the pointer still" or "Space flips switches".
6. Name the thing, then use the name. Don't describe it the long way to avoid a term. Not "keeps, for each eye, the picture it has built up from earlier frames", but "accumulates past frames … this history".
7. Start a sentence with its subject, not a back-reference. Not "Started this way, the app has no window."
8. Version history goes in the change log, not the README.
9. A short plain reason beats full precision when the detail doesn't change what the user does: "100% due to a very obvious gap in sharpening".

Check a draft against these before handing it over. In the owner's own drafts, fix the typos but keep their wording.

## Building

The compiled shaders are committed (`src/gen/shaders.bin`), so a plain build needs only MinGW-w64. After editing `shaders/*.hlsl`, regenerate `shaders.bin` and commit it with the change.

### Windows (MSYS2)

CI builds with Ubuntu's MinGW-w64 (GCC 13, win32 threads, msvcrt). On Windows:

1. Install MSYS2 (`winget install --id MSYS2.MSYS2`, into `C:\msys64`).
2. In its **MINGW64** shell (not UCRT64, which links the UCRT instead of msvcrt): `pacman -Syuu` twice (the first run updates the core and closes the shell), then `pacman -S --needed mingw-w64-x86_64-gcc mingw-w64-x86_64-python git`
3. Build:
   ```
   CC=gcc CXX=g++ WINDRES=windres sh build.sh          # build/dxgi.dll, build/vrupscale.exe
   CXX=g++ sh tools/ab/build-test.sh                   # build/selftest.exe (the test harness)
   CC=gcc CXX=g++ WINDRES=windres sh tools/package.sh  # the release zip, in build/
   D3DCOMPILER=C:/Windows/System32/d3dcompiler_47.dll CXX=g++ sh tools/shaders.sh   # after shader edits
   ```
4. Check the imports: `objdump -p build/dxgi.dll | grep "DLL Name"` must list only `KERNEL32.dll` and `msvcrt.dll`. If MSYS2's GCC pulls in more, `libwinpthread` for example, fix the link flags before shipping.
5. Check the compiler: `tools/shaders.sh` should reproduce `src/gen/shaders.bin` byte for byte (`git status` stays clean) when no shader changed.

**Verified on the owner's PC (2026-11-18, `dev` 52e28c2, MSYS2 GCC 16.2.0, no script changes needed):**
- All four builds succeed without warnings. `dxgi.dll` imports only `KERNEL32.dll` and `msvcrt.dll`.
- `tools/shaders.sh` with System32's `d3dcompiler_47.dll` reproduced `shaders.bin` byte for byte (FXC still prints its X4000 warnings for `upscale.hlsl` line 208).
- `selftest.sh` both ways on the RTX 3090: 0 failed, with the eye-tracking checks skipped (see Testing).
- The standard A/B check below (`build-at.sh`, `run.sh`, `cmp.py`) ran as written: all IDENTICAL. The worktree build of the same commit gave a byte-identical `dxgi.dll`.
- Not verified: whether this GCC 16 build behaves like CI's GCC 13 build (no A/B against a CI-built DLL), and nothing has run in SteamVR.

**Gotchas:**
- MSYS2's git lacks the `core.autocrlf=true` that Git for Windows sets system-wide. In a checkout made by Git for Windows it lists about 117 files as modified (line endings only). Use Git for Windows' git, or `git -c core.autocrlf=true status`.
- From PowerShell (Claude sessions): `$env:MSYSTEM='MINGW64'; $env:CHERE_INVOKING='1'; C:\msys64\usr\bin\bash.exe -lc '...'` runs in MINGW64 in the current folder. Windows PowerShell 5.1 breaks double quotes inside that argument, so use none or put the commands in a script file.

WSL2 with Ubuntu is the fallback. It builds exactly like CI (the Linux steps below), and the outputs run on Windows.

### Linux (CI, cloud sessions)

```
sudo apt-get install mingw-w64 && sh build.sh
sh tools/ab/setup-wine.sh     # once: Wine prefix with DXVK, tools/d3dcompiler_47.dll (for shaders.sh and the harness)
sh tools/shaders.sh           # after shader edits (runs Microsoft's compiler under Wine)
```

- **Shader toolchain check:** with Electron 33.2.1's `d3dcompiler_47.dll`, which `setup-wine.sh` fetches, `tools/shaders.sh` reproduced the committed `shaders.bin` bit for bit (2026-11-19).
- **Wine 9.0 crash:** Wine aborts with `free(): invalid pointer` when `/run/user/<uid>` is missing, as it is in containers. `setup-wine.sh` and `tools/ab` create that folder.
- **Cloud machine:** 2 cores and 8 GB. Run at most two harness runs at once at the default scene size. Two 1200×1320 runs at once ran out of memory, so run large scenes (1000×1100 and up) one at a time.

## Testing

`tools/ab/` holds the harness scripts. They run natively on Windows (MSYS2 or Git Bash, on the real GPU) and under Wine on Linux (DXVK on lavapipe, a software GPU). Each script prints its options when run without arguments.

| Script | What it does |
|---|---|
| `selftest.sh <dll> <dir> [deferred]` | The full self-test, the same as the release's `selftest\selftest.cmd`: 224 checks drawing directly, 226 with `deferred` (command lists, like SteamVR). Expect `0 failed`. Its performance section gives real GPU times only on Windows. `VRUPSCALE_TEST_ONLY=capture` (or `gaze`, `switch`, …) in the environment runs one test. |
| `build-at.sh <commit> <out.dll>` | Builds `dxgi.dll` at any commit in a temporary worktree: the "before" side of an A/B. |
| `run.sh <dll> <dir>` | The A/B variants (v1–v14 scaled, u1–u3 at 1×, w1/w3/w8/x1 with `opticalFlow=fsr3`). Writes every frame of both eyes as raw RGBA. Options: `VARIANTS="v1 v3 v8 u1"`, `NOTIME=1`, `STATS=1` (per-pass GPU ms), `TOGA=n TOGB=n` (Ctrl+F10 before frame n), `W H FACTOR FRAMES MOTION`. |
| `cmp.py <dirA>[:tag] <dirB>[:tag] [-v]` | Compares two runs per variant: IDENTICAL, or the differing values and PSNR. Exits 0 only if everything is identical. On Windows run it as `python tools/ab/cmp.py`. |
| `quality.sh <dll> <dir> ["extra settings"]` | The quality table: FSR 1 vs temporal against ground truth per region (background, grating, trail, object, whole, steadiness), plus flow error against the true motion. `MOTION=40` is fast and `100` very fast and jerky. `W=1000 H=1100 FACTOR=1.0 FRAMES=16` is closer to a headset. `FULL=1` adds all the quality checks. |
| `depth.sh <dll> <dir> ["extra settings"]` | The depth-from-alpha table (see "Open: depth from alpha"): a depth scene (panels at four distances in front of the world, the head moving sideways as well as turning, 8-bit inverse depth in alpha) through FSR 1, temporal, and temporal with `depth=alpha`, per region (far, near, edges, revealed, object, steadiness), plus each layer's per-cell motion error and confidence. `PARALLAX=1` (sideways movement; 0 none), `MOTION`, `W H FACTOR FRAMES`. |
| `pose.sh <dll> <dir> ["A settings"] ["B settings"]` | The pose scene (see "Open: the head model"): a room in 3D through a Beyond 2e's projection, the head turning, tilting and moving, depth in alpha; FSR 1, temporal with A's settings and with B's (B's own win), per region (room, panels, edges, revealed, object, steadiness), plus the motion per cell. `TURN` (degrees a frame), `PARALLAX` (cm a frame), `STICK`, `MEASURE` (centred part measured), `POSES=1` (head poses to the DLL as the app sends them), `POSE_LAG=1`, `W H FACTOR FRAMES` (640×640 at 1.3). About 15 s. |
| `translate.sh <dll> <dir>` | Translation end to end, Windows only (it needs Windows' English OCR): the harness shows signs with text in stereo, `build/vrupscale.exe` reads them against the OpenVR stub and `test/fake_deepl.py`, and `translate_check.py` checks what was sent, drawn and placed: 26 checks. `VRUPSCALE_TEST_TEXT_SCENE=unsteady` in the environment shows the unsteady scene instead (four signs read differently, or not at all, from one capture to the next; each text must reach DeepL once and its label must stay): 20 checks. Options: `FACTOR=1.3`, `HEAD="x y z yaw"`, `VRUPSCALE_TEST_DEFERRED=1`. Needs `CC` for the stub and `python3`. Put `<dir>` on C: (the scratchpad): on F: the logs' writes stall for up to 1.5 s now and then, which fails its timing checks. It refuses to start (exit 2) while any vrupscale.exe is open: the app runs as one instance, so the test's copy would quit at once. If its copy doesn't close when asked, it kills that one by its Windows process id. (Until 2026-11-19 it ran anyway and killed every vrupscale.exe, which closed the owner's open app once.) |
| `speech.sh <dir>` | Speech captions end to end, Windows only: a sound file stands in for VRChat's sound, `test/fake_speech.py` for the speech runtime (it "hears" a short conversation in it), `test/fake_deepl.py` for DeepL and the OpenVR stub for SteamVR; `speech_check.py` checks what the app sent, asked and showed: 19 checks. Needs `build/vrupscale.exe`, `CC` for the stub and `python3`; no model and no runtime. Put `<dir>` on C:. Like `translate.sh` it refuses to start while a vrupscale.exe is open. |

**Standard check for a change meant to leave the picture alone** (refactors, speed-ups):

```
sh tools/ab/build-at.sh dev /tmp/before.dll && sh build.sh && sh tools/ab/build-test.sh
NOTIME=1 VARIANTS="v1 v3 v8 u1" sh tools/ab/run.sh /tmp/before.dll /tmp/ab_before
NOTIME=1 VARIANTS="v1 v3 v8 u1" sh tools/ab/run.sh build/dxgi.dll /tmp/ab_after
python3 tools/ab/cmp.py /tmp/ab_before /tmp/ab_after     # every variant: IDENTICAL
```

Add variants that cover the code touched (v7/v10–v14 for FSR 1 mode, v9 for no command lists, v5/v6/v12/v14 for FXAA). Then run `selftest.sh` both ways.

**On the owner's PC (real GPU):**
- **Not while the owner is in VR.** Before anything that loads the CPU or GPU (benchmarks, the speech model, harness runs), check that `VRChat.exe`, `vrcompositor.exe` and `vrupscale.exe` are not running; VR gets started without notice. See "Open: speech captions" for the day this was learnt.
- **Eye tracker:** Bigscreen's real `VRCFTMemmapData` gaze mapping exists whenever its eye tracking client runs. On the owner's PC that is always, since `BeyondHID.exe` (the Beyond driver) runs in the background. Since 2026-11-19 the harness sets `VRUPSCALE_GAZE_MAP` to a name of its own, and the DLL and the stand-in both use it, so the gaze test runs there too and never touches the real data. It still skips (with a note on the RESULT line) if that name is taken, which only happens if you point `VRUPSCALE_GAZE_MAP` at the real data. (Before 2026-11-18 the test wrote into the real mapping; from then until 2026-11-19 it skipped whenever Bigscreen's client ran.)
- **GPU times:** `run.sh STATS=1` gives no usable times. The same pass varied up to 17× between identical runs, probably because its sparse frames let the GPU clock down. Use the sustained-load performance section instead: `VRUPSCALE_TEST_PERF_ONLY=1 sh tools/ab/selftest.sh build/dxgi.dll <dir>`, adding `VRUPSCALE_TEST_EXTRA=opticalFlow=fsr3` (or any other `[temporal]` lines) to time other settings. Its small passes repeat within about 0.005 ms. Accumulate and output still vary 2–4× between runs at 2756², so its "cheaper than" timing checks can fail from noise (one did, in one of six runs).

The harness runs `test/fake_compositor.cpp`, which includes `test/temporal_tests.inc`. It acts like the compositor and draws a procedural scene with ground truth (sub-pixel head motion, a moving object, a grating above Nyquist). The `VRUPSCALE_TEST_*` environment variables are listed in the README's "Building from source" section; `VRUPSCALE_TEST_ONLY=abdump` is the `run.sh` mode.

**Logs.** The DLL logs to `%LOCALAPPDATA%\vrupscale\vrupscale.log`, or to `VRUPSCALE_LOG`. The owner's logs from SteamVR are the main real-world evidence. The periodic stats line has per-pass GPU ms (luma+decide, pyramid, search, lucas-kanade, global fit, refine, accumulate, output, copy). Settings live in `%LOCALAPPDATA%\vrupscale\vrupscale.ini`, which the app manages.

## Code map

`src/` (the DLL):
- `dllmain.cpp`: attach. The process is the target if it's `vrcompositor.exe` or `VRUPSCALE_FORCE` is set. Also the log and settings paths.
- `exports.S`, `exports.def`, `proxy.cpp`: forward the dxgi exports to the real `System32\dxgi.dll`.
- `hooks.cpp`, `vtables.c/.h`: MinHook detours on D3D11 device and context methods (every method-body variant), found by name from live objects.
- `upscaler.cpp`:
  - Classifies the views the compositor binds, makes the proxies, and runs jobs before draws that sample them.
  - The spatial path (FSR 1, bilinear) and command-list handling.
  - Hotkeys: `ApplyHotkey`. Ctrl+F1–F11 are on/off, mode, debug tint, sharpness, preset, sharp history, bilinear edges, calibrate, FXAA, the optical-flow experiment, and Translation.
  - `OnBeforeDraw` calls `CaptureAtDraw` (capture.cpp) for every draw that samples an upscaled eye texture, once that draw's upscale work is issued or queued.
  - Config apply and reload (`ApplyConfig`, `ApplyFileConfig`), stats, and the debug exports the harness uses (`VrUpscaleDebug*`).
- `temporal.cpp`:
  - Per-eye streams (history, pyramid, flow) and the eye pools: one history per eye across its swapchain textures and size changes.
  - Content rectangles (the game rendering into part of larger textures) and region planning (`PlanRegion`, `PlaceRegion`).
  - `IssueStream`, the pass sequence below.
- `internal.h`: types shared by the two paths. `common.h`: `Config` and version. `config.cpp`: ini parsing.
- `control.cpp`, `control_shared.h`: the app channel. Plain C layout; bump `kVuLayout` on any change. Beside it, the head poses' mapping (`VuPoseShare`, the channel's name + `.poses`) and `ControlPoseTurn` (see "Open: the head model").
- `gaze.cpp`: Beyond 2e gaze from Bigscreen's `VRCFTMemmapData` shared memory (or the one `VRUPSCALE_GAZE_MAP` names, which the harness sets), placed in each eye's picture through its projection (`Proj`, raw "bottom" at the top edge). `log.cpp`: the log.
- `capture.cpp`: Translation's pictures. While `[translate] enabled`, `captureHz` times a second, one `CopySubresourceRegion` per eye from the proxy into a shared texture of ours (`captureSize` px around the gaze, or straight ahead), published as `VuCapture` with an event. A capture starts with the eye the compositor draws first, so both eyes are of one frame. Nothing is read back. With no app acknowledging (`captureAck`), one capture every two seconds.
- `permutations.h`: every compiled shader variant. `shaders.cpp` and `shader_pack.S` embed `gen/shaders.bin`.

`shaders/`:
- `temporal.hlsl`: all temporal passes, selected by `TPASS`. Its header comment describes each pass.
- `upscale.hlsl`: FSR 1 EASU / EASU+RCAS / bilinear / OUTER / FXAA (`PASS` 0–4).
- All shaders are cs_5_0 compiled with FXC. That means no wave ops, no typed UAV loads beyond single 32-bit formats, and at most 8 UAVs and 8 SRVs per pass (`kCsUavSlots` / `kCsSrvSlots`).

`app/`:
- `main.cpp`: window, install/uninstall, settings, command-line modes.
- `ui.cpp`: hand-drawn UI in the style of Valve's hardware pages, using GDI+ and GDI.
- `update.cpp`: GitHub release updater. It reads a stored, uncompressed zip with no decompressor and checks the SHA-256.
- `gameres.cpp`: sets VRChat's SteamVR resolution. `vrlink.cpp`: the OpenVR connection and the startup entry. `changelog.cpp`: shows CHANGELOG.md.
- `poses.cpp`: SteamVR's head poses for the DLL (`headModel=pose`): a thread reading `IVRCompositor_029::GetFrameTiming` every 2 ms while the DLL asks; `--test-poses` against the stand-in.
- `vroverlay.cpp`: the page as a SteamVR dashboard overlay (IVROverlay_028 by function-table slot, a D3D11 texture on the headset's adapter). `main.cpp` draws it apart from the window at 96 dpi (1120×900, under the DLL's 1000 px eye-texture minimum, so the compositor never upscales it) and feeds the laser into the same pointer handlers as the mouse.
- Translation (see "Open: Translation" for how it works):
  - `translate.cpp`: the worker thread (captures → OCR → blocks → distances → labels → overlays) and the DeepL thread. Its overlays are plain IVROverlay_028 overlays in the standing space, one per label (`zakhazerd.vrupscale.label.N`, at most 24), by function-table slot like `vroverlay.cpp`. It reads the shared textures on a D3D11 device of its own, on whichever adapter opens them.
  - `ocr.cpp`: Windows.Media.Ocr by vtable slot (MinGW-w64 has no header for it; the IDs and method orders come from Windows' metadata). One language per engine. An `Ocr` belongs to its thread.
  - `trcore.cpp`: the plain computation, all covered by `--test-translate`: words into blocks, what is worth translating, which readings are one text (`ReadingSimilarity`, `CarryNumbers`, `CutAtEdge`), pixel ↔ ray, distance from the two eyes (`StereoDepth`), a label's place and colours, its picture (GDI+).
  - `deepl.cpp`: DeepL's `/v2/translate` and `/v2/usage` over WinHTTP. `VRUPSCALE_DEEPL_URL` replaces the server, with one on 127.0.0.1 or localhost only.
  - `main.cpp`: the Translation card (`IDC_TRANSLATE`, `IDC_TRKEY`, `IDC_TRCOPY`, and `IDC_SPEECH` for speech captions, whose switch is `[speech] enabled` and not part of the settings the DLL shares), `SyncTranslate` (the switch from the page, Ctrl+F11 mirrored from the DLL, Restore defaults), and `g_linkTr`, which keeps the lasting connection open while it is on.
- Speech captions (see "Open: speech captions" for how they work):
  - `sound.cpp`: one program's sound by Windows' process loopback, on a thread of its own. Its COM interfaces are declared in the file (an older MinGW-w64 has no header for them); `VuActivateOp` must stay outside the unnamed namespace, or GCC at -O2 drops the calls through it (the app crashed at the first capture until it was moved; -O1 hid it).
  - `spcore.cpp`: the plain parts, all covered by `--test-speech`: the runtime's events, utterances into sentences (`SpeechText`), the bar's picture and place, 48 to 16 kHz.
  - `speech.cpp`: the worker (the helper process, its socket over WinHTTP, the sound fed to it, sentences, the bar's overlay) and a DeepL thread of its own. `VRUPSCALE_SPEECH_URL` (a `ws://127.0.0.1:` address only) replaces the helper, `VRUPSCALE_SPEECH_WAV` the game's sound, `VRUPSCALE_SPEECH_LOG` names the log (the helper's own messages, `speech-runtime.log`, then go next to it).
- Testing it without SteamVR: build `test/stub/openvr_stub.c` (its header has the command), then run `vrupscale.exe --settings <test ini> --channel <name> --from-steamvr` with `VRUPSCALE_TEST_OPENVR` (the stub), `VRUPSCALE_TEST_STEAMVR_FLAG` (an existing file), `STUB_LOG`, `STUB_OVERLAY_EVENTS` (a laser script) and `STUB_DUMP_DIR` (the pictures sent) set. `Save()` rewrites the ini key by key on the window's thread: with a test ini on F: that took about 1.1 s, during which the page doesn't respond.

`test/`:
- `fake_compositor.cpp` and `temporal_tests.inc`: the harness. `DrawWindow` is a pass like SteamVR's VR View: an eye's texture over a window's whole target.
- `stub/openvr_stub.c`: stands in for `openvr_api.dll`, including Translation's label overlays, the speech captions' bar, the eyes (64 mm apart) and a head pose (`STUB_HEAD`). `stub/playwav.c`: plays a sound file, as the program whose sound the app captures in a test by hand. `stub/fakegaze.c`: stands in for Bigscreen's eye tracking client.
- `capture_test.inc`: the DLL's captures (21 checks, in the self-test). `pose_test.inc`: the pose scene (`pose.sh`). `depth_test.inc`: the depth scene (`depth.sh`). `text_scene.inc`: signs with text in stereo for `translate.sh` (`VRUPSCALE_TEST_SERVE_TEXT=1`), and its unsteady scene (`VRUPSCALE_TEST_TEXT_SCENE=unsteady`). `fake_deepl.py`: DeepL's stand-in. `fake_speech.py`: the speech runtime's (its realtime socket, a script of what it "hears").

`tools/`:
- `shaders.sh` and `compile_shaders.cpp`: build `shaders.bin`. `package.sh`: the release zip. `release_notes.py`: the release notes. `fonts.py`, `icon.py`: app assets.
- `ab/`: the harness scripts above.

### Temporal pass sequence (one eye stream, `IssueStream` in `src/temporal.cpp`)

| Pass | Grid | Does |
|---|---|---|
| FP + DECIDE | 1/64 | Sparse fingerprint of the texture. Its last group decides whether this is a new frame and writes the `DispatchIndirect` args for every pass after it: zero for a repeated frame, so nothing runs. |
| (FXPRE) | input | FXAA before the upscale, when on. |
| LUMA | input → L1 | Perceptual luma, straight to L1 (half resolution). |
| DOWN | L2–L4 | The pyramid plus (I, dI/dx, dI/dy) packs. L5–L7 too, only with `opticalFlow=fsr3`. |
| SEARCH | L4 (1/16) | Integer block search, ±3 L4 px, seeded by last frame's flow. Writes `Flow4` (R16G16F, L4 px). With `fsr3` the OF passes replace it (below). |
| LK | L3 grid | Pyramidal Lucas-Kanade L3 → L2 → L1, starting at `Flow4`·2. Writes `FlowLoc`. |
| GLOBAL | 1 group/eye | Robust affine fit (IRLS) of `FlowLoc`: the head motion. OUTER runs beside it. |
| REFINE | L2 grid | Per cell: the global model unless a local candidate fits clearly better, plus a confidence. Writes `flow2`. COPY runs beside the accumulation. |
| ACCUM ×2 | region | Reconstruction plus reprojected history (Catmull-Rom, or Lanczos-3 with Sharp history), YCoCg clip, residual rejection. The history is ping-ponged between two textures, and the GPU tracks which is current. |
| OUT ×2 | region | RCAS (or copy) into the proxy, fading into OUTER across a band at the region's edge. |
| OUTER | output | Outside the region: Catmull-Rom or bilinear of this frame alone, with RCAS inside the Sharpness area. |
| (MARGIN, FXPOST) | | Outside the content rectangle (repaints only); FXAA after the upscale. |
| COPY | L1–L4 | This pyramid and `flow2` become next frame's "prev". L5–L7 too with `fsr3`. |

- **Region:** the Temporal area, a rectangle placed per frame (it follows the gaze if set). Motion passes cover `Work`: the region in L4 px plus `workMargin`.
- **Timing:** `Mark()` timestamps split the run into the 9 named pass groups in the stats.
- **Command-list replay:** each texture's passes are recorded once and replayed. Anything that changes which dispatches run needs a `SHAPE_*` bit, so the list gets re-recorded.

Adding a temporal pass touches:
- `temporal.hlsl`: the `TP_*` define and section.
- `permutations.h`: an `X(...)` line.
- The `A_*` args enum in both `temporal.cpp` and DECIDE in `temporal.hlsl`. A `static_assert` checks that they match, and DECIDE's `SetArgs` must be filled in too.
- `BindCS` + `Indirect` in `IssueStream`.
- A `SHAPE_*` bit if the pass is conditional.
- Regenerated `shaders.bin`, then an A/B.

## Open: the FSR 3 optical flow experiment (`dev` 0bfbb15)

`[temporal] opticalFlow=fsr3` (the app's **FSR 3 optical flow** switch in the Temporal card, or Ctrl+F10 in VR; each switch restarts the history) replaces SEARCH with a port of FSR 3's optical flow. The source is the AMD FidelityFX SDK's `framegeneration/fsr3` `ffx_opticalflow_*` files: search, filter, scale. The port:
- **Levels:** our L1–L7 (L1 = FSR 3's level 0). L5–L7 are built only for it, and each level is limited to the work area.
- **Per level, from the top:**
  - OFSEARCH: 8×8 blocks, ±8 px SAD search around the upscaled vector from the level above, with FSR 3's top-left-bias fix and its zero-motion fallback at L1.
  - OFFILTER: each vector replaced by the one in its 3×3 neighbourhood closest to all the others.
  - OFSCALE: of the 4 nearest coarse vectors, doubled, the one with the lowest SAD.
- **Output:** L1's vectors ÷ 8 go to `Flow4`, where LK starts. Everything after is unchanged.
- **cs_5_0 changes:** groupshared `InterlockedMin`/`InterlockedAdd` instead of wave ops; two `R16G16_SINT` textures per level (T1: prediction, then filtered; T2: raw) because SM5 can't do typed UAV loads of that format; the plain SAD instead of `msad4`.
- FSR 3's scene-change detection is left out.
- With it off (the default), the output is bit-exact with 85d758a (`run.sh` v1 v3 v8 u1, untimed).

Harness results (`quality.sh`):

| Scene | Flow error, background (ours → FSR 3) | Picture with FSR 3 |
|---|---|---|
| 400×440, motion 1 | identical | identical |
| 1000×1100 at 1×, motion 40 (about 15 px/frame) | mean 1.09 → 0.27 px, median 0.27 → 0.11 | steadiness +1.65 dB, grating +0.5, trail +0.5, object −0.7, whole +0.15 |
| 1000×1100 at 1×, motion 100 (about 37 px drift, ±45 random) | mean 33 → 4.1 px, median 17.5 → 0.4 | background −3.8 dB, trail −3.7, whole −2.9, steadiness −1.7, object +2.3 |
| 400×440, motion 40 | median 1.24 → 0.23 but mean 4.1 → 24.7 (outliers) | whole +0.34, steadiness +0.74, trail −0.8 |

At motion 100, ours fails outright, so the history is dropped and the output is close to the current frame alone. FSR 3's flow is mostly right but a few px off in places, so slightly misaligned history is kept. The test motion is also much jerkier than a real head. The small scene's top pyramid levels are only a few pixels wide, so its outliers say little about a 4572² eye.

**Waiting on a headset A/B.** The owner has the test build (`vrupscale-0.6.7-fsr3flow.zip`, which is `dev` 0bfbb15), and is checking:
- Fast head turns and moving people: frizz, smear, ghosting.
- The GPU cost: the log's "search" pass time with the experiment on and off.

GPU cost in the harness (RTX 3090, self-test performance section, area 0.6, GPU ms per eye, two runs each, 2026-11-18):

| Input per eye | search, default → fsr3 | pyramid, default → fsr3 |
|---|---|---|
| 1561×1735 | 0.010 → 0.157–0.160 | 0.018 → 0.025 |
| 2756×2756 | 0.012 → 0.32–0.45 | 0.026 → 0.034–0.063 |

LK, global fit and refine don't change. The search cost grows roughly with the pixel count, which suggests about 1 ms per eye at 4572² (not measured).

What happens next depends on the answer:
- **If kept:** decide whether it becomes the default (it has had an app switch since 2026-11-27, and a CHANGELOG line in 0.7.0), and consider `msad4` (FSR 3's default path; on NVIDIA it's emulated anyway).
- **If rejected:** revert 0bfbb15, which takes its README lines and licence file with it, and the commit "FSR 3 optical flow: a switch in the app" (the switch, the channel's `fsrFlow` and the app saving `opticalFlow`). Drop its CHANGELOG line.

Not tried yet: a temporal predictor for the top level, and robustness to extreme motion.

## Open: the head model (`[temporal] headModel=turn|pose`, an experiment, harness only)

The owner asked for two things on 2026-12-02: better motion, with depth, and SteamVR's own head pose in it.

**What was wrong.** Each eye's picture is a wide, off-centre perspective projection (a Beyond 2e's left eye spans tangents -1.41 to 0.90 across and -1.32 to 0.96 down to up). Turning the head by θ moves a point at tangents (u, v) by about -θ(1 + u²) across and -θuv up or down: more at the edges than in the middle, and vertically away from the centre lines. The global fit was affine, which can't follow that. Over a region of 0.6 to 0.7 of the width the misfit is about 0.2 to 0.3 θ in tangents: at 2372 px per eye (about 1030 px per tangent) and 22 fps, a slow 10°/s turn is already off by about 2 px at parts of the region. The other harness scenes move the picture by shifts, which an affine model fits exactly, so they never showed it. The pose scene does (`tools/ab/pose.sh`, `test/pose_test.inc`: a room with panels in 3D, seen through a Beyond 2e's projection, the head turning, tilting and moving as in VR, depth in alpha, poses fed to the DLL as the app would).

What it does (`HMODEL` variants of SEARCH, GLOBAL, REFINE; ACCUM with depth):
- **The model** (`HeadModel` in `temporal.hlsl`): SteamVR's turn between the last two game frames (`PoseMotion`: each view direction through the rotation `E^T Hold^T Hnew E` and the eye's projection), plus a fit: affine as before, plus two quadratic terms g, h shared by x and y, (g X² + h XY, A (g XY + h Y²)) with A the height over the width. That is a turn's first-order motion on any perspective picture, whatever the projection, so the fit needs no projection. With depth also w (tx, ty) and w tz (X, A Y). The fit is solved by blocks: B (basis 1, X, Y (, w)) by Cholesky, the shared terms (g, h (, tz)) by their Schur complement, then back; the sums are monomials (22, or 37 with depth). All in registers.
- **SEARCH** gets the poses' turn as a second predictor (searched ±1 around it when it is beyond ±2 L4 px), so a fast turn is found from its first frame.
- **Model buffer**: g, h at +44 (tx, ty, tz at +32).
- **`headModel=turn`**: the fit alone. **`headModel=pose`**: the fit on top of the poses' turn, where the app sends poses; without them, the fit alone. `depth=alpha` always comes with the head model (its 9×9 elimination is gone). The default stays `affine`: the old passes, unchanged.

**The poses** (`app/poses.cpp`, `VuPoseShare` in `control_shared.h`):
- The DLL makes a mapping of its own beside the channel (the channel's name + `.poses`), so neither side's channel layout changed and an older app or DLL leaves it alone. It sets `wanted` while `headModel=pose` and Temporal is on.
- While `wanted`, the app's pose thread keeps the lasting connection to SteamVR open (`PoseFeedWantsLink`), calls `IVRCompositor_029::GetFrameTiming` (slot 10) every 2 ms and writes each new `m_HmdPose` ("pose used by app to render this frame") with SteamVR's frame index and the QPC time it saw it; and on each new connection the eyes' poses in the head (`IVRSystem_026` slot 5). A new pose is one that differs from the last (one per game frame; a still head can merge two, which changes nothing).
- The DLL (`ControlPoseTurn`, per run in `PrepareStream`) takes the last two poses if the newest is under 0.5 s old and the two under 0.5 s apart, and puts each slice's rotation and projection (`eyeProj`, which the app sends) into `TParams` (`PoseInfo`, `PoseR0/1`, `Proj0/1`; `TParams` is 480 B now).
- When the newest game frame's pose comes a frame late, the DLL uses the turn between the two frames before; the fit takes up the difference.
- Slots and layouts are from `openvr_capi.h` (master, read 2026-12-02): `Compositor_FrameTiming` is 192 B with `m_HmdPose` at 96.

Measured (RTX 3090, 2026-12-02). The pose scene at 640×640 → 832×832 (1.3), 24 frames, area 1 unless noted; whole-frame PSNR in dB, and in brackets the motion error of the room's cells (px, eye 0, against the true motion):

| Head turn per frame (at 22 fps) | FSR 1 | affine | turn | turn + poses |
|---|---|---|---|---|
| none (tremor, 0.3 cm sideways) | 32.73 | 33.09 (0.19) | 33.11 (0.18) | |
| 0.5° (11°/s) | 32.71 | 32.47 (0.98) | 33.11 (0.19) | 33.10 (0.19) |
| 2° (44°/s) | 32.55 | 32.79 (3.73) | 32.89 (0.40) | 32.95 (0.33); a frame late 32.94 (0.33) |
| 4° (88°/s) | 32.33 | | 32.34 (3.11) | 32.41 (1.51) |
| 0.5°, and 0.5° with the stick | 32.63 | | 33.02 (0.24) | 33.02 (0.24) |
| area 0.6 (measured there), 0.5° | 30.72 | 30.66 (0.40) | 31.11 (0.14) | |
| area 0.6, 2° | 30.10 | 30.21 (1.69) | 30.57 (0.13) | 30.60 (0.11) |

- With `opticalFlow=fsr3` (the owner's) at area 0.6 and 0.5°: the same as the default flow (30.66 → 31.11).
- With `depth=alpha`: 0.5° 33.36 (room 0.10, panels 0.12 px); 2° 33.04, with poses 33.13 (0.31 → 0.23); 4° 32.39, with poses 32.51 (room 3.34 → 1.64, panels 1.90 → 0.45). Sideways 1 cm a frame at 0.5°: turn 32.87 (panels 1.84 px) → poses and depth 33.36 (0.17). Motion tolerance 0.9 at 0.5°: turn alone 31.11, the panels smearing (33.43 against FSR 1's 36.51) → poses and depth 33.08.
- The depth scene (flat panels, shifts): with the new fit within 0.07 dB of before.
- The flat scenes (`quality.sh`, turn against affine): the default scene the same (background 23.86, flow 0.140 / 0.141 px); motion 40 a little better (26.50 → 26.63); the large scene at motion 40 worse: background 42.90 → 42.59, flow mean 1.42 → 1.88 px, median 0.25 → 0.39. There the search fails on many jerky 15 px shifts and the quadratic terms bend towards those outliers. Leaving them out of the first, unweighted round didn't help there (42.63) and cost much in turns (2°: 0.40 → 1.33 px): reverted.
- GPU per eye (self-test performance section, area 0.6, two runs each): global fit affine 0.025–0.027 ms at 1561², 0.041–0.042 at 2756²; turn 0.030 and 0.054–0.093; with depth 0.104–0.105 and 0.267–0.270 (the 9×9 solve took 0.170 at 1561²). All passes: affine 0.30 and 0.70–0.75 ms, turn 0.31–0.32 and 0.65–0.74, depth 0.41–0.50 and 0.93–0.98 (were 1.0–1.27).
- Default (affine): A/B v1 v3 v7 v8 v9 u1 w1 x1 IDENTICAL to before; self-test 224 and 226 passed; `dxgi.dll` imports only KERNEL32 and msvcrt. The app: `--test-poses` 8 of 8 against the stand-in (a pose per game frame, each one frame's turn on, stops when the DLL stops asking); its other self-tests pass.

Not verified (only SteamVR and the headset can show):
- **The poses' timing.** Whether `GetFrameTiming`'s newest entry already holds the pose of the frame the compositor is about to show, or only of the one before. The harness shows a frame's lag costs nothing measurable (the fit takes it up), but not what SteamVR does. Also whether the owner's SteamVR offers `IVRCompositor_029` (if not: no poses, the fit alone), and that `m_HmdPose` is the game's render pose (its header says "pose used by app to render this frame").
- **The cost** of the app's 2 ms polling (one call to SteamVR each), and canted displays (the eyes' rotations in the head are applied; untested).
- **The headset**: whether turns lose their smear and frizz with `headModel=turn`, and what `pose` adds. Then whether `turn` becomes the default (after the flat-scene regression above is understood).
- The harness's ini: Windows' `GetPrivateProfileString` takes a key's first line, so `depth.sh`'s extra settings can't override its `temporalArea=1`; `pose.sh` puts them first.

## Open: depth from alpha (`[temporal] depth=alpha`, an experiment, harness only)

Where it comes from (2026-12-02): another VRChat user described on Twitter (the code is private) an avatar shader, seen by its wearer alone, that writes depth into the eye texture's alpha, and masks beside it (with a light of the avatar's and one more shader). A program outside VRChat decodes it, makes motion vectors from it for DLSS, and reprojects by it. The question was whether our TAA (or FSR 3's upscaler, whose source is MIT in the FidelityFX SDK, like FSR 2's) could use the same. Nothing is loaded into VRChat's process: an avatar shader is content VRChat runs itself, so the EAC rule doesn't apply; the cost is that it works only while the user wears an avatar with the shader.

What it does, with the source's alpha read as each pixel's inverse depth w (anything proportional to 1/distance: the scale cancels in the motion model, so near and far planes are not needed; VRChat can force them anyway, and then Unity's reversed-Z depth is itself about near/distance):
- **GLOBAL** (`TP_GLOBAL`, `DEPTH=1`): nine parameters instead of six. The affine model (turning) plus w·(tx, ty) and w·tz·(distance from the centre), fitted together (29 sums, a 9×9 solve with pivoting in one thread, a small ridge so a flat depth leaves the translation at 0). tx, ty, tz go to `Model` at +32.
- **REFINE**: the global model at the cell centre's own depth.
- **ACCUM**: a pixel whose nearest L2 cell follows the global model takes the model's motion at its own depth (the nearest input pixel's). A second history (`dhist[2]`, R16F, region size, ping-ponged with `hist`, made only when the setting is on) holds the depth each history pixel was made at; if none of the four history pixels round the reprojected point is within 10% (+2.5/255) of this pixel's depth, the history there was something else and is dropped (disocclusion).
- Off (the default), the passes and their output are unchanged (see below). The setting is file-only (not in the app or the channel); changing it re-plans the streams.

The harness scene (`VRUPSCALE_TEST_ONLY=depth`, `test/depth_test.inc`, `SceneAtD` in `temporal_tests.inc`): the world as background (w 0.1) and four panels with brick-and-speckle textures (w 0.45, 0.7, 1.1, 1.6) in front of it, the moving object at w 0.8, eye 1's disparity 64·w px, the head moving sideways by (0.5 ± 0.9, 0.15 ± 0.6)·`PARALLAX` px at w = 1 per frame as well as turning. Regions are exact: a pixel is "revealed" if its point was behind something nearer in any of the last 4 frames.

Measured (RTX 3090, 2026-12-02, PSNR in dB, temporal → with depth; 400×440 → 520×572 at 1.3, 24 frames, unless noted):

| Case | far | near | edges | revealed | object | whole | steadiness |
|---|---|---|---|---|---|---|---|
| ×1, Motion tolerance 0.3 (default) | 22.56 → 23.74 | 21.72 → 21.81 | 22.54 → 22.83 | 21.20 → 21.63 | 20.55 → 20.55 | 22.18 → 22.82 | 23.95 → 24.36 |
| ×4, 0.3 | 22.23 → 22.85 | 21.48 → 21.53 | 22.71 → 22.92 | 21.72 → 22.35 | 20.55 → 20.59 | 21.91 → 22.28 | 23.18 → 23.64 |
| ×1, 0.9 (the owner's) | 21.93 → 23.89 | 21.17 → 22.28 | 20.71 → 21.94 | 20.58 → 21.49 | 20.21 → 20.24 | 21.54 → 23.04 | 24.39 → 25.91 |
| ×4, 0.9 | 21.61 → 22.56 | 21.01 → 21.68 | 20.87 → 21.99 | 21.16 → 22.13 | 19.71 → 20.05 | 21.30 → 22.14 | 23.33 → 24.96 |
| ×0 (no parallax), 0.3 | 23.84 → 23.86 | 21.71 → 21.71 | 23.11 → 23.10 | 21.82 → 21.83 | 20.53 → 20.53 | 22.83 → 22.84 | 24.73 → 24.73 |
| 1000×1100 at 1×, ×2, 0.3 | 42.10 → 43.05 | 33.71 → 33.79 | 34.79 → 35.17 | 39.71 → 40.00 | 36.83 → 36.90 | 36.90 → 37.14 | 39.69 → 40.19 |
| 1000×1100 at 1×, ×2, 0.9 | 38.26 → 43.30 | 29.12 → 31.35 | 26.57 → 29.18 | 35.51 → 38.79 | 32.56 → **25.05** | 32.22 → 34.69 | 31.40 → 33.61 |

FSR 1 for reference: 23.06 far / 22.27 whole at ×1, 22.80 / 22.06 at ×4, 39.79 / 34.22 on the large scene. Without depth, parallax pulls the affine model off (the panels are 36% of the picture), and temporal falls behind FSR 1 on the far background; at tolerance 0.9 more so (smearing).

The motion itself (per L2 cell against the true motion, cells away from edges): far background 0.63 → 0.19 px at ×1, 1.78 → 0.48 px at ×4 (cells on the global model: 2.09 → 0.22); panels 0.34 → 0.11 and 0.54 → 0.16. The rest of the far error at ×4 is the 4% of cells that switched to a local motion. At the default Motion tolerance the panels' confidence stays at 0.08–0.12 with depth too: their speckle is finer than an input pixel and doesn't match from frame to frame even with exact motion, so 0.3 rejects it; that is why near gains little there.

With FSR 3 optical flow (`opticalFlow=fsr3`, same scenes, same day): without depth it is no better than the default flow. Whole frame within 0.07 dB at 400×440, 36.90 → 36.92 and 32.22 → 32.05 on the large scene; far cells 0.62–0.65 px at ×1, 1.85–2.14 at ×4, 1.68–1.72 on the large scene. It replaces only the coarse search, and what goes wrong is the one affine head model, which 88–99% of the cells use. With depth it does a little better than the default flow: ×4 at 0.9 whole 22.14 → 22.47, the large scene at 0.9 34.69 → 34.80. The moving object is as bad (24.90).

Since d1d1bc9 depth comes with the head model (see "Open: the head model"), whose fit replaced the 9×9 elimination below: global fit 0.104 ms at 1561², 0.27 at 2756², all passes 0.41–0.50 and 0.93–0.98 ms per eye. Before that: GPU cost (self-test performance section, area 0.6, per eye; the test's alpha is flat, so this is the cost, not the quality): 0.295 → 0.459 ms at 1561², 0.63 → 1.0–1.27 ms at 2756². Nearly all of it is GLOBAL (0.025 → 0.170 ms at 1561²): one thread solves the 9×9 system four times with indexed arrays (local memory), and 29 sums are reduced instead of 13. Not optimised; the system's block structure (x and y blocks of 4 joined only by tz) would allow a closed form. ACCUM 0.075 → 0.087.

**Moving things at a high Motion tolerance (fixed in REFINE, 2026-12-02).** On the large scene at 0.9 the object fell from 32.56 to 25.05 dB: a third of its cells kept the head model, whose residual there was under `localGate` (its pattern is periodic, so a wrong offset can match), and the depth check can't see wrong motion inside an object (the history there has the object's depth too). With depth the model is right for everything static, so REFINE (`DEPTH=1` only) now also looks for local motion where LK's flow is well determined (`lf.z > 2e-4`) and further than `localAgree` from the model; the local motion then needs only to fit better than the model, not by `localRatio`; and where the checks doubt it, the model gets no confidence either. Large scene at 0.9: object 25.05 → 32.78 (32.56 without depth), edges 29.18 → 30.30, whole 34.69 → 35.03; 400×440 ×4 at 0.9: whole 22.14 → 22.31, edges 21.99 → 22.47, object 20.05 → 20.36. At 0.3 within 0.02 dB of before. Depth off: A/B v1 v3 v7 v8 v9 u1 w1 x1 IDENTICAL.

Problems found, not solved:
- **Edges at 0.9** stay under FSR 1 (30.30 against 34.75 on the large scene).
- With FXAA before the upscale, the passes read FXAA's copy; whether it keeps alpha was not checked.

Not tried or not verified:
- Anything in VRChat: the shader (depth only into the VR eye cameras, not mirrors or VRChat's cameras, local only, a marker so the DLL knows the alpha holds depth this frame), what a depth texture costs VRChat in heavy worlds (usually a depth light: the scene drawn once more), and whether the alpha survives worlds with post-processing. VRChat's eye textures are R8G8B8A8_UNORM_SRGB (the headset log), so 8 bits of alpha; 1/distance spends them where parallax is.
- The dilated depth at edges (the nearest surface of the 3×3, as FSR 2 does) instead of the nearest input pixel's.
- FSR 3's upscaler fed with this depth and these motion vectors. FSR 3 has no motion estimation for its upscaler (its optical flow is frame generation's, and already our coarse search), so this would replace ACCUM and OUT only. FSR 2's accumulation in place of ours (`fsr2-experiments` 9321728, 2026-10-16) lost 1.54 dB on the whole frame and 3.71 on the moving object, and 1.1 on the background even with the true motion; our confidence stood in for its depth clip, so depth would change only the revealed areas (1–4% of the pixels here). FSR is built for a camera jittered every frame and exact motion vectors; VRChat has neither, and an avatar shader can't jitter the world. The harness can settle it with the true motion and depth (FSR's best case) before anything else.

## Open: the gaze read the right way up (`dev`, not released, not tried in a headset)

The owner allowed this on 2026-11-19 (through the Translation session). `gaze.cpp`'s `Proj()` / `ToPicture()` took SteamVR's raw top (the negative tangent) for the picture's top edge. In each eye that put every gaze point, the calibration cross among them, where a gaze lower by `t + b` (in tangents) belongs. On the owner's Beyond 2e that is -0.359 in the left eye and -0.423 in the right: 20° and 23° low, 3.6° apart. A calibration took out most of it; the owner's -0.4755 is about the mean of the two plus the tracker's own error of about -0.08 (5°). Now straight ahead lands at `v = top / (top - bottom)`, with top the larger raw value and bottom the smaller, as in `trcore.cpp` and `capture.cpp`.

Carrying calibrations over:
- **Where it is stored.** The calibration has a new key, `[eyes] offset = x y`. Without it, the DLL (`LoadConfig`) and the app (`LoadSettings`) read `offsetX` / `offsetY` and pass `offsetY` through `VuOffsetYFromOld` (`control_shared.h`), which takes off the mean over the two eyes of `t + b`. The app then saves `offset` (through `adjusted`). The old keys are never written again and stay in the file.
- **Why a new key rather than a marker.** After an update, a DLL from before the fix keeps running in SteamVR until SteamVR closes, and it re-reads the ini within a second; with a new key it keeps reading its own `offsetY`. For the same reason `kVuLayout` went from 5 to 6, so an old app and a new DLL (or the reverse) never hand each other offsets over the channel.
- **The owner's file.** `offsetX=0.0011`, `offsetY=-0.4755`, projection `-1.41254 0.89592 -1.31704 0.95767 -0.92093 1.38990 -1.36232 0.93908`, which gives `offset=0.0011 -0.0842` (exactly -0.084195).
  - Averaged over the two eyes, the area stays where it was.
  - In each eye it moves by 0.032 in tangents (1.8°), down in the left eye and up in the right, so both eyes now point the same way. Looking where the old cross was, the area's centre goes from 0.579 to 0.593 of the height in the left eye, and from 0.592 to 0.578 in the right.
  - The app's calibration line changes from "corrects 25.4° down" to "4.8° down".

Measured on the owner's PC (RTX 3090, 2026-11-19, `BeyondHID.exe` running):
- **The gaze test runs now.** The harness sets `VRUPSCALE_GAZE_MAP` to a name of its own, which `gaze.cpp` reads instead of `VRCFTMemmapData`, so the test no longer skips when Bigscreen's client runs (see Testing).
- **New gaze-test checks (step 7, 7 checks), all with the owner's projection.** For straight ahead and for a gaze left and up, the area sits within 1 px of the expected place in each eye; the old reading would have put straight ahead at 0.579 / 0.592 of the height instead of 0.421 / 0.407. The calibration cross is drawn at straight ahead in each eye, and after a calibration, looking at it centres the area on it. An old `offsetY` of -0.4755 is read as -0.0842, and the area then lands as computed. An `offset` key wins over the old keys.
- **Self-test:** 221 passed drawing directly, 223 with `deferred`, 0 failed, none skipped (the 15 gaze checks that used to skip on this PC, plus the 7 new ones). The app's `--test-update`, `--test-changelog`, `--test-steamvr-link`, `--test-game-resolution` and `--test-translate` all pass.
- **A/B against `dev` 3b13d88 (eye tracking off):** v1 v3 v7 v8 v9 u1, all IDENTICAL.
- **`translate.sh`** with this build (control layout 6 on both sides), its folder on C:, the owner's app closed: 26 of 26. The first try failed because it was open (see Testing).
- **App side.** On a test ini with the old keys and the owner's projection, `vrupscale.exe --settings <ini> --channel <unused> --set showGaze=0` wrote `offset=0.0011 -0.0842`. A second load left it as it was, `--set offsetY=-0.05` set it with the new meaning, and with no `projection` the value stayed at -0.4755 (the old default projection was symmetric, so it had no error).

Only the headset can show:
- **Uncalibrated** (Clear calibration): the cross and the ring should now be where the user looks, off by at most the tracker's own error (about 5°). Before the fix they were about 20° low.
- **With the carried-over offset:** the ring should sit on what the user looks at, at the same place in both eyes. After that, one new calibration; its offset should be small (about -0.08 if the tracker's error is as estimated).
- **What the carry-over assumes:** that during the old calibration the owner looked at the mean of the two crosses, which were 3.6° apart vertically. Whether Bigscreen's combined gaze is the mean of the two eyes can't be checked in the harness.

On release: a CHANGELOG line along the lines of "Follow gaze: without a calibration, the area and the calibration cross sat about 20° too low on a Bigscreen Beyond 2e. Existing calibrations are carried over; calibrating once more is worthwhile."

## Open: Translation (`dev`, not released; tried twice in the headset, each time before the fix that followed)

The owner asked for it on 2026-11-18 and chose, of the options put to them: frames as a part around the gaze 3 times a second; Windows' own OCR; DeepL with their own key; Japanese to English; the translation over the text in the world. The README's Translation section is the user's view. How it works:

1. **DLL** (`capture.cpp`): a part of each eye's proxy into a shared texture, `VuCapture` and an event. Only at draws that tell which eye they show (the viewport is the left or right half of a wider target). SteamVR's VR View draws both eyes' textures over its whole window; those draws give no picture.
2. **App worker** (`translate.cpp`), per capture:
   - The head pose from `IVRSystem::GetDeviceToAbsoluteTrackingPose` (standing), asked for half a game frame back (`poseMs`), as soon as the event wakes it.
   - It waits `kVuCaptureSettleMs` (30) for the compositor's frame to run the copy, reads both textures, and drops the capture if `round` changed meanwhile.
   - OCR on the left eye's part, words into blocks (`GroupText`), blocks not worth translating dropped (`WorthTranslating`: for Japanese, at least two kana or kanji of which one is more than strokes).
   - Each block's distance: its patch matched along the line it can lie on in the right eye's part (`StereoDepth`, zero-mean correlation at whole pixels, then between pixels by a parabola). No match: the median of the others, else `distance`.
   - Labels: a block is a label's text again if it reads alike (similarity 0.7) and sits about where the label is in the picture; failing that, if it reads like a label whose own place in the picture shows nothing of its text (the world moved: walking or turning with the stick doesn't show in the head's pose), and that label goes with it. A block that reaches the picture's edge (`CutAtEdge`) is part of a text: it makes no label and only keeps the one under it. A label moves only when the new reading is off by more than the reading's jitter. A text that is no label's replaces a label that was not read again and that it sits inside. Not found twice while it should be in the picture: gone, unless the picture under it is what it was when its text was last read (`TakePatch` / `FindPatch`, a correlation of `kSamePicture` 0.6 or more, for ten seconds after the last reading); a reading unlike the label's inside it replaces the label only if the picture has changed too. Out of the picture: kept 10 s, or until the head has moved 35 cm, or until the world has moved (a label's text was elsewhere in the picture, or the labels in the picture are gone and none has its text in place).
3. **What DeepL is asked** (`Translations`): a label's reading first takes a translation that is there already: its own; that of the text its label showed, or the label that stood in its place (`places`), if it reads within 0.7 of it; that of any text within `kSameText` (a character in eight). `ReadingSimilarity` leaves numbers out and counts characters the recogniser takes for one another as the same; changed numbers are put into the translation (`CarryNumbers`). Only a reading none of that covers is asked about, once it was read the same way twice running or four times in all, and a label asks every ten seconds at most.
4. **DeepL thread**: up to 16 texts per request; `charsPerMinute`; results in a map until the app closes. A failure backs off 3 s doubling to 30 s; 403 and 456 stop it until the key or the switch changes.
5. **Overlays**: one per label, `SetOverlayTransformAbsolute` in the standing space, parallel to the eye's picture at the block's distance, the picture from `DrawLabel` (under 1000 px a side, so the DLL never takes it for an eye texture).

Measured on the owner's PC (RTX 3090, 2026-11-18; `translate.sh` with its folder on C:):
- Self-test both ways with the final DLL: 199 and 201 passed, 0 failed (gaze checks skipped). A/B against `dev` e63dbb1 with Translation off (v1 v3 v7 v8 v9 u1): all IDENTICAL.
- `translate.sh`: 26 of 26 at factor 1.0, at 1.3 with the head at -0.4 1.2 0.5 turned -40°, with the head at 0.3 1.5 -0.2 turned 25°, and through command lists. Signs at 2 m and 4 m came out at 2.03–2.04 m and 3.98–4.03 m. A capture was in memory 38 ms after it was taken (30 of that is the wait), read in 9–10 ms (1024², English), distances in 1–2 ms.
- OCR alone: 15–16 ms for a 1536² picture of English text. Japanese: not measured (no pack on this PC).
- The DLL's cost on the compositor's thread (its stats line, the text scene at 64 fps): 1.9–2.0 ms per second in hooks with Translation on, 1.85–1.9 off; the longest call 0.04–0.18 ms either way, and 0.2 ms in the second it is switched on (the two textures are made then). GPU time per batch of upscale work: the same within its noise (1.2–1.7 ms). The copies' own GPU time was not isolated.
- `--test-translate`: 25 checks then (31 now), all pass, including turned text (Windows reports the angle clockwise, and its boxes are in the upright picture).

The first try in the headset (2026-11-19, Japanese recognition installed, the owner's DeepL key, `dev` 3b13d88): it works, but one text went to DeepL many times. Nothing else was reported: not how the labels sit, hold still or read.

Why it repeated, and what was done (2026-11-19, same PC):
- Every reading was a text of its own, and the recogniser reads one sign differently from capture to capture. Measured with Windows' Japanese OCR on 192 signs (8 texts of 6 to 51 characters, at 14, 18, 24 and 34 px, in 3 fonts and 2 colourings), 48 pictures of each, shifted by quarter pixels at three sizes with a little noise: 142 signs came out in more than one way, up to 29 ways, and 76% of the pictures gave their sign's commonest reading. What differed most: the long-vowel mark read as a hyphen, da as ta, zu as su, ni as the kanji two, a colon dropped.
- Requests for those 192 signs, each sign's 48 readings in a random order: 1025 with one per reading (before); 315 with readings within a character in eight one text (the worst case now: a sign met somewhere else every time); 221 within 0.7 (a sign in its place). The wait for a reading that came out twice is not in these counts.
- Other causes, found by reasoning and reproduced in the unsteady scene, not seen in a headset: a text cut off at the picture's edge (the edge moves with the gaze, every cut another text), numbers that run, and labels losing their text when the user walks with the stick.
- `translate.sh` with the unsteady scene: 24 texts sent for its three signs before, 3 after. 19 of 19 at factor 1.0, at 1.3, through command lists, and with the head at 0.3 1.5 -0.2 turned 25°. The steady scene: 26 of 26 at 1.0, at 1.3, through command lists, and with the head at -0.4 1.2 0.5 turned -40°; its changed sign has its label 0.50–0.56 s after the change (0.16–0.44 before: a reading has to come out twice now).
- A first version took a block within a line and a half of the edge for cut off; at factor 1.3 that hid the steady scene's first sign, about 50 px inside the edge. The margin is a line's height now, and at most a 25th of the picture.

The second try (2026-11-19, the app of 0258793 with 3b13d88's DLL; a 24 s recording of SteamVR's VR View, which shows both eyes over one another): it works, with labels now and then away from their texts. In the recording:
- **Labels to the left of their text.** They appear about a quarter of the view's width to the left, all by the same amount, jump between there and the right place from capture to capture, and some stay behind for ten seconds. Cause: `CaptureAtDraw` took a picture at every draw that samples an eye texture. The VR View draws each eye's texture over its whole window (in the DLL's log: viewport 0,0 2560x1336 next to the headset's 5088x2544 target); such a draw says nothing about the eye, and its picture went out as the left eye's (slot 0 with `side` -1, which the app didn't look at). A right eye's picture read with the left eye's projection has every text 26° to the left on a Beyond 2e (the two projections' centres are 0.49 apart in tangents), and no distance can be told from two pictures of one eye.
- **The fix.** The DLL takes no picture at a draw that doesn't tell the eye (a texture holding both eyes is still taken by its slices where no draw has told for a second). The app doesn't use a capture whose `side` isn't its slot, and says so in `translate.log`.
- **Reproduced** by `DrawWindow` in the harness (both eyes into a window every frame, the right eye first), in `capture_test.inc` and `text_scene.inc`. Before: 4 checks of the capture test fail, and `translate.sh` puts its labels 124 to 136 px to the left with no distance (8 of 26 fail). After: self-test 221 and 223, 0 failed; `translate.sh` 26 of 26 and 19 of 19 at factor 1.0, at 1.3, through command lists and with the head moved. The new app with the old DLL: all 83 captures of a run refused, nothing placed (the test's window pass comes first in every frame; in the recording good and bad captures alternated).
- **Labels hanging in the air** after walking on: labels out of the picture kept their ten seconds. They go now when the world has moved (see Labels above). Not covered by a test.
- **Labels trailing, and too small or large, while walking with the stick:** they follow at the next capture, 3 a second. Not changed; `[translate] captureHz` (up to 15) shortens it, at 15 ms of the CPU per capture.

The third report (2026-11-23, test build 3, which is `dev` 35e21a4): labels vanish and come back soon after, with the head nearly still. The app's log was off, so what follows is from the code and from Windows' Japanese OCR on this PC, not from that session.
- **Cause.** A label went when its text was not read in two captures running, and came back at the next reading. Windows' OCR returns nothing for a short word in many pictures of it, with the word there all the while. Read, of 768 pictures each (14 to 34 px, 2 fonts, quarter-pixel shifts, a little noise): ギター 57%, ドラム 58%, 三味線 24%, ピアノ 54%, ピクサー 70%, ディズニー 64%, 同意する 93%, 出口はこちら 99%; sentences about 100%. A closer look is no cure: the word's surroundings cropped and enlarged 2x or 3x are read in 70% and 77% over all short words, against 65% for the whole picture. A reading under 0.7 like the label's, which replaced the label at once, started about 1% of the blinks.
- **Fix.** A label keeps a small picture of its text from each reading (`Patch`, at most about 3000 cells). When its text is not read, or read as something else, it stays if that picture is found again in its place (`FindPatch`, see Labels above). On Japanese renders the same text scored 0.92 in the middle (1 in 20 under 0.79), another short word at most 0.32, a plain wall at most 0.16. A text 1.5 to 3.5% larger or smaller scored 0.81 in the middle but 1 in 20 under 0.36: it holds for a viewer who stays put, not one walking up to the sign.
- **Replay** of 1000 s per sign through a model of the label rules, on those readings and pictures (the three sizes mixed): words of 3 to 5 characters 7.1 blinks a minute and hidden 18% of the time before, 0.5 a minute and 4% after; texts of 6 characters and more 0.24 a minute before, 0.04 after.
- **Tests.** The unsteady scene has a sign too faint to read for 1.4 s in every 4.2, and there all the while: before, its label was hidden 4 times in 18 s; after, it stays. `translate.sh` 26 of 26 and 20 of 20 at factor 1.0, at 1.3, through command lists and with the head moved. `--test-translate` 30. `FindPatch` takes 0.3 to 0.6 ms for a label whose text is there and about 3 ms for one whose text is gone (a 1536² capture, 23 px of reach).
- **Not changed:** how long a short word takes to get its first label. It has to be read the same way twice, or four times.

Not verified, in the order it matters:
- **The fixes in the headset**, and how the labels sit, hold still and read there. Whether SteamVR 2.19.3 treats 24 small overlays fine.
- **How well text in VRChat worlds is read**, and how its readings differ there: the measurement above shifts clean writing; shimmer, distance and slanted walls are not in it. DeepL itself is only reached from the owner's runs; the tests use the stand-in.
- **The head pose's timing.** A captured frame was drawn for a pose somewhat before it is shown; the app asks for the pose half a game frame back (from the status's new-frames rate), which assumes SteamVR extrapolates backwards for a negative time. If labels trail or lead while the head turns, try `[translate] poseMs`. `IVRCompositor::GetFrameTiming`'s `m_HmdPose` would give the exact pose (slot 10 of IVRCompositor_029) but its time base and tracking space would need checking in SteamVR.
- **SteamVR's projection convention.** `trcore.cpp` takes raw "bottom" (the positive value) as the tangent at the picture's top edge, as SteamVR's own projection matrix does, and so do `capture.cpp` and (since the fix below) `gaze.cpp`. Evidence on the owner's Beyond 2e: its raw values are -1.317 and 0.958, and its gaze calibration offset was -0.4755, about what the opposite reading in the old `gaze.cpp` had to be corrected by (predicted -0.36 to -0.42). If labels sit a constant 10°+ too high or low, this is the place, and the gaze ring and cross would then be off the same way.
- **Wine:** `capture_test.inc` skips its pixel checks if the shared texture can't be opened from a second device (4 fewer checks). Not run under Wine.

Follow-ups noticed, not done:
- **The VR View and Temporal mode** (the upscaler's side, not Translation's; not looked into): in the log of the second try, "the textures drawn into the eye viewport (0,0 2560x1336) are on different histories; FSR 1 for all of them until they share one" comes 23 times between 08:11 and 08:23: the VR View's pass, both eyes into one viewport, seems to put the eyes on FSR 1 now and then. In the same log the stream numbers go from #14153 to #15190 between 08:23 and 08:26; VRChat changes its render size there ("now renders 2372x2372"), which starts new streams too, so the VR View's part in that is not known.
- If texts still go out more than once: `[translate] log=1` writes an `ask "…"` line to `translate.log` for each text sent, with the readings around it.
- Walking with the stick: a label out of the picture stays where it was for up to ten seconds, and `places` are in the standing space, so a sign met again after walking is only covered by the character-in-eight rule.
- When the recogniser groups a sign's lines differently (two blocks, then one), each grouping is a text of its own and is asked about once.
- A label is flat and faces the viewer; a text on a wall seen at an angle could get the wall's slant from the distances of its two ends.
- A short word's first label can take seconds, since Windows' OCR reads it in a quarter to two thirds of the pictures; a recogniser that reads short words would cure it (next item).
- If Windows' OCR reads too little in real worlds, the next step, which the owner knows about, is a neural scene-text model (PaddleOCR on ONNX Runtime): a much bigger job.
- Translations are kept in memory only. A file would save DeepL characters across runs, and would be a record of what was read (other people's chat boxes too): ask first.
- No CHANGELOG entry yet: it goes in when this is released.

## Open: speech captions (`dev`, not released, not tried in a headset, not tried with Japanese speech)

The owner asked for it on 2026-12-01: captions of what people say, translated as they speak, with NVIDIA's new transcriber for several speakers if it fits. Chosen of the options put to them: VRChat's sound only; DeepL with their key; a caption bar that follows the view; and the download of NVIDIA's runtime and two models for a trial (about 880 MB, into the ignored `build\speech`).

What NVIDIA has (read on 2026-12-01 from the model cards and the runtime's repository):
- **The multi-person transcriber** is `nvidia/multitalker-parakeet-streaming-0.6b-v1`: English only, and only in NVIDIA's Python framework. Not usable for Japanese.
- **`nvidia/nemotron-3.5-asr-streaming-0.6b`** (2026-06-04, OpenMDW-1.1): streaming speech to text in 40 language-locales, Japanese among them (its card: 11.5 to 13.9% of characters wrong on read Japanese, by how much delay it is allowed). One stream of text, no speakers.
- **`nvidia/diar_streaming_sortformer_4spk-v2`** (CC-BY-4.0): tells up to four speakers apart, streaming.
- **NeMo-Speech.cpp** (`github.com/NVIDIA/NeMo-Speech.cpp`, Apache-2.0, v0.3.0 of 2026-10-30): NVIDIA's own native runtime for these, with Windows archives. Its program `nemo-speech.exe serve` answers on a local port with a realtime WebSocket: 16-bit sound in, JSON events out (`...transcription.delta` pieces as they are spoken, `...transcription.completed` per utterance with each word's speaker).

How it works:
1. **Sound** (`sound.cpp`): Windows' process loopback of `VRChat.exe` (`[speech] program`), found in the list of running programs. No handle to VRChat is opened and nothing is loaded into it. 16 kHz mono straight from Windows.
2. **The helper** (`speech.cpp`): the app finds `nemo-speech.exe` and the two `.gguf` models under `[speech] folder` (default: `speech` beside the app, else in the settings folder; the archives unpacked as they are) and starts `nemo-speech.exe serve` on 127.0.0.1 with a free port, a key made for the run (`NEMO_SPEECH_HTTP_API_KEY`), `--asr.backend.gpu -1 --asr.backend.threads 2`, endpointing on, `OMP_WAIT_POLICY=PASSIVE`, at below-normal priority, in a job object that ends it with the app. `NEMO_SPEECH_MODEL_DIR` points at the models' folder and the model paths are files that exist, so the runtime never fetches a model itself. It runs only while the switch is on, SteamVR runs, a DeepL key is set and VRChat runs (30 s longer, in case VRChat restarts).
3. **Feeding it**: messages of exactly 640 samples (40 ms; see the dropped connections below). Time in which VRChat plays nothing is sent as silence (an utterance ends by the pause after it, `pauseMs` 600). After 4 s without a sample of 60 or more (of 32768) and nothing being said, nothing is sent until there is sound again; the 0.3 s before it go first.
4. **Sentences** (`SpeechText` in `spcore.cpp`): a sentence goes to DeepL as soon as its full stop or question mark is heard, without waiting for the utterance's end; the rest at the end, split where another speaker takes over. A long utterance without a full stop is cut at a comma. Each sentence once per run (a cache); the two sentences before it go along as DeepL's `context`.
5. **The bar** (`DrawCaptions`, `CaptionPlace`): one overlay (`zakhazerd.vrupscale.captions`), `SetOverlayTransformTrackedDeviceRelative` to the headset, 16 degrees under straight ahead, 40 degrees wide, 1.2 m away, its bottom edge fixed. 960 pixels wide, up to three rows; a speaker's sentences in a row share a line with a mark in that speaker's colour; a faint "…" while something is being said or translated. A caption stays 5 to 12 s by its length.

Why a helper process, and why the CPU (measured on the owner's PC, 7800X3D and RTX 3090, 2026-12-01 and 02):
- With VRChat and SteamVR running: the model transcribed a file 5.7 times faster than real time on the CPU, 4.2 times on the RTX 3090 through Vulkan (which VRChat was using).
- Loaded into a process through the runtime's C interface (`nemo_speech_asr_c.dll`), it kept about 7 cores busy and has no setting for its threads (v0.3.0's `nemo_speech_asr_backend_config` holds only `gpu`; `OMP_NUM_THREADS` changes nothing). The runtime's own program has `--asr.backend.threads`.
- As the helper, fed at the speed of speech, PC otherwise idle: 2 threads with speakers told apart 1.12 cores (1.47 without `OMP_WAIT_POLICY=PASSIVE`), without speakers 0.49 cores; 3 threads 1.18; 1 thread doesn't keep up (text up to 5.7 s late). Telling speakers apart less often (`--asr.diar.chunk` 12 or 25) saves nothing.
- Text arrives 50 to 60 ms after its sound in the middle; with speakers 1 in 20 pieces 0.5 s late, the worst 0.85 s; without speakers all within 60 ms.
- Memory 1.06 GB with speakers, 0.88 GB without. Ready 2 to 8 s after its start with the model in Windows' file cache.
- Told the language (`ja-JP`), it gives no text for English speech; a code it doesn't know (`ja`) makes it tell the language itself. `SpeechLanguageCode` has the codes the model file names.

Checked on that PC:
- `vrupscale.exe --test-speech`: 26 checks. `tools/ab/speech.sh`: 19 of 19 (stand-ins for the runtime, DeepL and SteamVR, a sound file for VRChat). `translate.sh` 26 of 26 and the app's other self-tests as before; `--test-translate` has one check more (DeepL's context), 31.
- With the real runtime and a spoken English conversation (Windows' two voices) as the sound file: every sentence heard after the model had loaded came out right, with the two voices in two colours; the helper ran at below-normal priority and was gone when the app closed.
- The real capture: `test/stub/playwav.c` playing that conversation at -34 dB as `[speech] program=playwav.exe`. Samples arrived as played (peak 625 for 620), the program was found within 1.5 s and its closing noticed within a second, and the real runtime transcribed it.
- The helper's connections while it ran: listening on 127.0.0.1 only, one connection, from the app. Killing the app ended the helper within 0.4 s.

**The runtime drops the connection over messages of unequal length** (v0.3.0, with speakers told apart). The app first sent whatever had arrived every 20 ms. In 3 of 10 runs of 27 to 51 s the connection was reset mid-conversation (WinHTTP's 12030 at the client, nothing in the runtime's messages, the runtime still running); the app connected again at once, but the sentence being said was lost and the speakers were numbered anew. Reproduced with a stand-alone client: one sequence of lengths (320 samples give or take 40) fails at the same moment every time, 8.35 s in, at a change of speaker; messages of one length never failed, whatever the length (300, 320, 333, 640, 700, 1280, 2560 samples; about 30 runs), nor did unequal ones without speakers (6 runs). A low priority for the helper made no difference (6 runs). With the app sending 640 samples a message: 10 of 10 runs of 37 s without a drop. `speech.log` gives the reason when a connection closes. Not reported to NVIDIA (that would be a public post from the owner's account: their call).

Not verified, in the order it matters:
- **Japanese speech.** There was no Japanese sound on the PC (no Japanese voice in Windows, nothing downloaded for it). All speech tried was English from Windows' voices.
- **VRChat's voices**: many at once, music under them, voices from far away. The model card's error rates are for read speech.
- **The bar in a headset**: its place, size and readability, whether head-locked text is comfortable.
- **The cost in VR**: frame times with the helper running next to VRChat.

On 2026-12-01 the PC went down about eight minutes after speed tests that kept up to 7 cores busy, and once the GPU through Vulkan, while VRChat and SteamVR ran. Windows recorded an unexpected shutdown (Kernel-Power 41) and no blue screen; it has the same event 11 times in the 30 days before. Nothing shows that the tests caused it. Heavy tests are for when VRChat and SteamVR are closed (see Testing).

Follow-ups noticed, not done:
- **Getting the files.** The user has to download NVIDIA's archive and two models by hand. A button that fetches them (about 880 MB from GitHub and Hugging Face, with pinned SHA-256) needs the owner's OK: it is a new use of the network. Nothing of NVIDIA's is in the repository or the release, so `LICENSES/` is unchanged; shipping or fetching it would bring Apache-2.0 with its NOTICE, and the models' licences (OpenMDW-1.1, CC-BY-4.0).
- **The README.** The owner has an uncommitted rewrite of README.md in the main checkout, so this work left it alone. A draft of the section is in `build\speech\README-speech-captions.md` (ignored); the app's status line and tooltip already point at the README.
- No shortcut in VR (the DLL's Ctrl+F keys are all taken up to F11; one more needs the DLL and the control layout). The switch is on the page, in the dashboard too.
- The runtime's GPU builds (Vulkan 21 MB, CUDA 485 MB) are not used. On a PC whose GPU has room they would take the CPU load away.
- A connection that does close (the helper crashing, say) loses the utterance being said, and the speakers' colours start anew. Keeping the sound since the last finished utterance and sending it again would mend the first.
- With `[speech] language=auto` the model tells the language, and what is already in the target language could be shown as it is, untranslated. Not built: everything heard goes to DeepL.
- `tools/ab/translate.sh` and `speech.sh` read the app's Windows process id from `/proc/$!/winpid` right after starting it; in a subshell that can still be the shell's own id, so their "kill only the test's copy" fallback may miss. Seen with a scratch copy of the script, not with the scripts themselves.
- No CHANGELOG entry yet: it goes in when this is released.

## History worth knowing

- **Releases.** v0.6.7 is the latest. `main` = 85d758a ("Less GPU time in Temporal and FSR 1 mode, same picture"). A quality drop after 85d758a was reported once; it was bit-exact in every harness path, and a second look in VR showed no difference.
- **`fsr2-experiments` (pushed, not merged).** FSR 2's thin-feature locks and luma instability as `[temporal] locks` / `lumaStability`. By themselves they changed quality by 0.05 dB or less. With both on and clipGamma 0.75, the moving object gained 0.4–0.6 dB, and the accumulate pass took about 50% longer. FSR 2's own accumulation (`fsrHistory`) measured worse than ours and was dropped.
- **VRSS 2 (NVIDIA foveated shading) can't be driven from the compositor.** NVAPI's gaze handler is per process. The owner's probe on driver 616.56 showed in-process yes, cross-process no. The probe tool was never pushed.
- **Neural optical flow was considered and not pursued:** too slow at these resolutions, and not sub-pixel precise.
