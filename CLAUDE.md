# vrupscale: notes for Claude

vrupscale upscales VR eye images inside SteamVR's compositor. It has two parts:
- **`dxgi.dll`:** a proxy DLL that sits next to `vrcompositor.exe` in `SteamVR\bin\win64`. It hooks D3D11 and replaces each eye texture the compositor samples with an upscaled "proxy". There are three modes: Temporal (TAAU with motion estimated from colour alone; the game supplies no motion vectors), FSR 1 and bilinear.
- **`vrupscale.exe`:** the control app. It installs the DLL, changes settings live over shared memory, sets VRChat's SteamVR resolution and updates itself from GitHub releases. It also translates text in view (see "Open: Translation"), from pictures the DLL hands it, and captions what people say in VRChat (see "Open: speech captions").

The README covers user-facing behaviour, every setting and the build. This file holds what the README doesn't: the working rules, the build on Windows, the code map, and the work in progress.

The owner's repository is `Zakhazerd/vrupscale` on GitHub. Their setup, as their own logs of 2026-12-01 show it (`vrupscale.log`, SteamVR's `vrcompositor.txt`):
- RTX 3090, Bigscreen Beyond 2e with eye tracking at 75 Hz (5088×2544), VRChat. SteamVR's 100% is 3560×3560 per eye.
- VRChat renders 2740×2740 per eye and the DLL makes 3562×3562 of it (1.3×). In the same session 1.5× (2372²), 2× (1780²) and 1× were tried too.
- 45 new frames a second is typical (medians 44.7 and 46.2 over two half-hours; SteamVR's own average for VRChat: 21.6 ms of GPU a frame), 22 the worst, 60 the best. So a frame is shown once or twice, and 65% of SteamVR's presents were reprojected ones.
- Temporal area 0.6 (0.7 while following the gaze, which is on), Moving objects (`localTrust`) 0.8, Motion tolerance (`residualTol`) 0.3, Sharp history and Bilinear edges on, FSR 3 optical flow on.
- Sharpness 1.0, Sharpness area 0.6 (all of it while following the gaze).
- The temporal passes take 1.5 ms of GPU per eye and new frame there (accumulate 0.60, output 0.37, FSR 3's search 0.28).

The `u1` variant in `tools/ab/run.sh` is the owner's setup of October (1× on 4572², `residualTol` 0.9), not today's.

## Rules

- **Branches.** Work on `dev`; commit and push to `dev` freely. Merging or pushing to `main` needs the owner's explicit OK every time. Pushing `main` runs `.github/workflows/release.yml`, which publishes a GitHub release whenever `VU_VERSION_STR` (in `src/common.h`) has no release yet, and every installed app then offers that release as an update.
- **Commit messages.** End them with `Co-Authored-By: Claude <model> <noreply@anthropic.com>` only. No `Claude-Session:` trailer and no session links.
- **CHANGELOG.md.** Write only what users notice, concisely. No "X is unchanged" notes, and no UI placement details unless something moved. Add the entry when a change is going into a release, not for every experiment on `dev`.
- **Don't bring back:**
  - Frame generation. It was built and it ran, but the owner rejected it: its picture had far stronger artifacts than early frame-generation products leave (reason given 2026-12-02). The depth warp (`[temporal] depthWarp`, see "Open: depth warp") is a kind of it that the owner asked for the same day: an experiment, off by default, with a switch in the app.
  - Patching SteamVR's own shaders or compositor internals beyond the D3D11 hooks we have. That was ruled out. Reading is allowed: on 2026-12-02 the owner allowed reading the constant buffers the compositor's distortion draw binds (each frame's render pose, and the pose the compositor warps to), with the D3D11 hooks that takes. Nothing may write into SteamVR's buffers, shaders or state.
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
| `selftest.sh <dll> <dir> [deferred]` | The full self-test, the same as the release's `selftest\selftest.cmd`: 228 checks drawing directly, 230 with `deferred` (command lists, like SteamVR). Expect `0 failed`. Its performance section gives real GPU times only on Windows. `VRUPSCALE_TEST_ONLY=capture` (or `gaze`, `switch`, …) in the environment runs one test. |
| `build-at.sh <commit> <out.dll>` | Builds `dxgi.dll` at any commit in a temporary worktree: the "before" side of an A/B. |
| `run.sh <dll> <dir>` | The A/B variants (v1–v14 scaled, u1–u3 at 1×, w1/w3/w8/x1 with `opticalFlow=fsr3`). Writes every frame of both eyes as raw RGBA. Options: `VARIANTS="v1 v3 v8 u1"`, `NOTIME=1`, `STATS=1` (per-pass GPU ms), `TOGA=n TOGB=n` (Ctrl+F10 before frame n), `W H FACTOR FRAMES MOTION`. |
| `cmp.py <dirA>[:tag] <dirB>[:tag] [-v]` | Compares two runs per variant: IDENTICAL, or the differing values and PSNR. Exits 0 only if everything is identical. On Windows run it as `python tools/ab/cmp.py`. |
| `quality.sh <dll> <dir> ["extra settings"]` | The quality table: FSR 1 vs temporal against ground truth per region (background, grating, trail, object, whole, steadiness), plus flow error against the true motion. `MOTION=40` is fast and `100` very fast and jerky. `W=1000 H=1100 FACTOR=1.0 FRAMES=16` is closer to a headset. `FULL=1` adds all the quality checks. |
| `depth.sh <dll> <dir> ["extra settings"]` | The depth-from-alpha table (see "Open: depth from alpha"): a depth scene (panels at four distances in front of the world, the head moving sideways as well as turning, 8-bit inverse depth in alpha) through FSR 1, temporal, and temporal with `depth=alpha`, per region (far, near, edges, revealed, object, steadiness), plus each layer's per-cell motion error and confidence. `PARALLAX=1` (sideways movement; 0 none), `MOTION`, `W H FACTOR FRAMES`. |
| `pose.sh <dll> <dir> ["A settings"] ["B settings"]` | The pose scene (see "Open: the head model"): a room in 3D through a Beyond 2e's projection, the head turning, tilting and moving, depth in alpha; FSR 1, temporal with A's settings and with B's (B's own win), per region (room, panels, edges, revealed, object, steadiness), plus the motion per cell. `TURN` (degrees a frame), `PARALLAX` (cm a frame), `STICK`, `MEASURE` (centred part measured), `POSES=1` (head poses to the DLL as the app sends them), `POSE_LAG=1`, `POSE_RACE=p` (each frame's a frame late with the chance p), `CB=map\|update\|offset\|copy\|ring\|hidden` (SteamVR's distortion shader's constant buffers with the true poses, for `poseSource`; `hidden`: cb2 copied from a buffer written past the DLL's detours, for the GPU readback; `CB_FALLBACK=1`, `CB_TRANSPOSE=1`, `WINDOW=1`: see "Open: the compositor's poses"), `NODEPTH=all\|edge\|toggle` (alpha 255, no depth: in every frame, in a band round the picture as the lens mask leaves, in frames 8 to 15), `W H FACTOR FRAMES` (640×640 at 1.3). About 15 s. `"none"` as B's settings: B is A. It also prints the two eyes' agreement ("two eyes") and, with `frames`, what the DLL counted (frames kept, drops, the poses' timing). More in the environment (the header of `test/pose_test.inc` lists them all): `VRUPSCALE_TEST_SEED` (the head's path: the noise floor is the spread over seeds; one seed repeats exactly), `_TREMOR`, `_SHARPNESS`, `_IPD`, `_OBJV` (the object's speed), `_ANIM` (a video on a wall), `_WALK` (walking with the stick), `_JITTER` with `_JITTER_N` and `_JITTER_MODE=rot\|proj\|cam`, `_DUMP=n` (raw frames for other measures), `_IDEAL=8:0.3,16:0.3` (the reference: the last N frames put together with the true geometry, nothing resampled twice; `:d` from 8-bit depth and poses, `:x` / `:s` the other eye's frames too), `_EXPORT` / `_EVAL` / `_NORUN` (the sequence out to files, another upscaler's outputs back in: how DLSS was measured). |
| `warp.sh <dll> <dir> ["A settings"] ["B settings"]` | The warp scene (see "Open: depth warp"): the pose scene's room at every refresh of a 75 Hz display with a game at `FPS` (45), SteamVR's turn (or `CB_PLANE`'s plane) applied on the CPU to what each eye draw sampled, against the truth at each refresh's display pose. Per region at the refreshes that show a frame again and at first showings, steadiness, the worst 1% of the pixels, and what the DLL's warp did (warped with the true movement, another, copied, not planned). A defaults to `depth=alpha\|headModel=pose\|sharpHistory=1`, B to `depthWarp=1`. `MOVE="x y z"` (cm/s), `SWAY` (cm), `TURN`, `STICK` (deg/s), `WALK`, `OBJV` (cm/s), all as on a 2740 px headset; `REFRESHES` (60), `DEPTH_BITS`, `CB=none` (no poses), `NODEPTH=all\|edge\|toggle` (alpha 255: no depth). About 30 s. `VRUPSCALE_TEST_WARP_STATS=1` writes the DLL's stats lines; `VRUPSCALE_TEST_OVERRIDES` gives B shader variants (`WARP_MASK`, `WARP_FILL`, `WARP_SAMPLE`, `WARP_OWN`, `WARP_VOTE`). |
| `oracle.sh <dll> <dir> <bits> ["settings"]` | The pose scene with the scene's truth in place of parts of the pipeline, to see what each part costs: B runs REFINE and ACCUM compiled with `ORACLE=<bits>` (1 true motion, 3 and whether each point was seen last frame, 11 and no colour clip; 7 / 15 with a known camera jitter) and gets the truth per output pixel through the DLL's test hooks. The pose scene's textures are raw: the `_X0` shaders. |
| `variant.sh <out dir> NAME[+DEF=VALUE;...] ...` | Compiles permutations of `src/permutations.h` with more defines into `<out dir>/NAME.cso` (`tools/compile_variant.cpp`); with `VRUPSCALE_TEST_OVERRIDES=<out dir>` the pose scene's B run uses them in place of the DLL's own (`VRUPSCALE_TEST_OVERRIDES_A`: A's). For trying a shader constant without a build: `sh tools/ab/variant.sh build/v "T_ACCUMF_X0+FR_CLAMP=-1"`. |
| `translate.sh <dll> <dir>` | Translation end to end, Windows only (it needs Windows' English OCR): the harness shows signs with text in stereo, `build/vrupscale.exe` reads them against the OpenVR stub and `test/fake_deepl.py`, and `translate_check.py` checks what was sent, drawn and placed: 28 checks. `VRUPSCALE_TEST_TEXT_SCENE=unsteady` in the environment shows the unsteady scene instead (four signs read differently, or not at all, from one capture to the next; each text must reach DeepL once and its label must stay): 21 checks. Options: `FACTOR=1.3`, `HEAD="x y z yaw"`, `VRUPSCALE_TEST_DEFERRED=1`. Needs `CC` for the stub and `python3`. Put `<dir>` on C: (the scratchpad): on F: the logs' writes stall for up to 1.5 s now and then, which fails its timing checks. It refuses to start (exit 2) while any vrupscale.exe is open: the app runs as one instance, so the test's copy would quit at once. If its copy doesn't close when asked, it kills that one by its Windows process id. (Until 2026-11-19 it ran anyway and killed every vrupscale.exe, which closed the owner's open app once.) `VRUPSCALE_TEST_TEXT_SCENE=turning` shows two signs that stand still while the head swings (`SWING="degrees ms"`, a game frame every `FRAME_MS` in two textures per eye): the labels must stand still too, placed with the pose each captured frame was rendered with: 14 checks. Every scene has the compositor's own record of each frame in its distortion shader's constant buffers at the eye draws (`CB=map`, the default; `update`, `offset`, `copy`, `ring`: how they are written, as in `pose.sh`), which the DLL reads at each capture and the app places the texts with. `CB=0` leaves the buffers out: the app then finds each frame's pose among SteamVR's frame records (the turning scene: 16 checks), where `RECORDS=late` has the stub hand out each frame's record a frame late. `CB_LATE=1` makes the buffers a frame off, which the app must find out (the turning scene: 17 checks). `RAW="x y z yaw"` gives the stub a raw tracking space of its own and puts the buffers' poses in it (one check more). `POSE=guess` (or `counted`, `after`, `before`, `compositor`) forces one kind of pose, to compare. `ALPHA=1` puts depth into the steady scene's alpha and makes the right eye's picture mislead: the distances must come from the alpha (28 checks). `SET="section.key=value;..."` adds settings to the run; `VRUPSCALE_TEST_TEXT_VRVIEW=0` leaves the VR View's draws out. |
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
- **Checks that depend on real-time pacing fail now and then when the PC is busy** (2026-12-02, Unity open): of five full self-test runs, three failed one check each, a different one each time: "a larger picture: FSR 1 at most until each texture had a frame of it", "FSR 1 costs about the picture's size, not the texture's", and "replayed from command lists = issued one by one, every draw identical" (two real-time runs compared: the newest texture's draws were the same in every frame, an older texture's draw differed). The last one alone (`VRUPSCALE_TEST_ONLY=cl`) failed in 2 of 6 runs with that day's DLL and in 1 of 6 with the DLL of 12ad61a, so it was not the change under test. Run the self-test again before looking for a cause; why an older texture's draw can come out differently was not looked into.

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
  - Hotkeys: `ApplyHotkey`. Ctrl+F1–F12 are on/off, mode, debug tint, sharpness, preset, sharp history, bilinear edges, calibrate, FXAA, the optical-flow experiment, Translation, and the depth warp. No F-key is left.
  - `OnBeforeDraw` calls `CaptureAtDraw` (capture.cpp) for every draw that samples an upscaled eye texture, once that draw's upscale work is issued or queued.
  - Config apply and reload (`ApplyConfig`, `ApplyFileConfig`), stats, and the debug exports the harness uses (`VrUpscaleDebug*`).
  - Two of those are test hooks for experiments with the scene's truth: `VrUpscaleDebugShader` puts bytecode the harness compiled in place of a compute shader, `VrUpscaleDebugExtra` (in `temporal.cpp`) binds one more view at t7 for REFINE and ACCUM. Each makes the command lists record again (`g_debugGen`). Nothing calls them in normal operation.
- `temporal.cpp`:
  - Per-eye streams (history, pyramid, flow) and the eye pools: one history per eye across its swapchain textures and size changes.
  - Content rectangles (the game rendering into part of larger textures) and region planning (`PlanRegion`, `PlaceRegion`).
  - `IssueStream`, the pass sequence below.
  - `[temporal] depthWarp` (see "Open: depth warp"): `StreamWarpPlan` (a refresh's plan, at its first draw in the headset), `WarpInputs` (the movement from the compositor's poses), `EnsureWarp` (`warp`, `wargs`, `wmax`, `warpTex`), WMAX beside LUMA, WMASK after REFINE, WPLAN and WARP at the end of `IssueStream`; `TParams.warpStep` (each frame's eye movement for WMASK, in `PrepareStream`); the log line, `VrUpscaleDebugWarp`. `WarpBind` in `upscaler.cpp`'s `OnBeforeDraw` makes the draws in the headset sample the warped picture.
  - `[temporal] frames` (see "Open: frames"): the ring of the last input frames (`ring`), their eye poses and the counts for the log (`cams`, `kCamsStride`), the per-cell slide (`slide`); the passes RINGCHK, RINGCELL, RING and the `F` variants of GLOBAL, REFINE and ACCUM. `VrUpscaleDebugFrames` reads the counts for the harness.
- `internal.h`: types shared by the two paths. `common.h`: `Config` and version. `config.cpp`: ini parsing.
- `compositor.cpp`: `[temporal] poseSource` (see "Open: the compositor's poses"): at each eye draw the constant buffers SteamVR's distortion shader reads, decoded and checked (`CompositorPoseAtDraw`), from copies of what is written into them (`OnCbMapped`, `OnCbUnmap`, `OnCbUpdate`: the `Map` / `Unmap` / `UpdateSubresource(1)` detours in `hooks.cpp`) and of what is copied into them on the GPU from buffers the CPU writes (`CbNoteCopy`: the copy detours); `StreamNoteCompPose` and `StreamCompWaits` in `temporal.cpp`. With `depthWarp` it reads cb1 too (`g_matInvFoveProj`: the plane SteamVR's warp puts every point at).
- `control.cpp`, `control_shared.h`: the app channel. Plain C layout; bump `kVuLayout` on any change (7 since a capture carries its frame's pose). Beside it, the head poses' mapping (`VuPoseShare`, the channel's name + `.poses`) and `ControlPoseTurn` (see "Open: the head model"); `ControlPoseFrame` gives the eye's whole pose for `frames`.
- `gaze.cpp`: Beyond 2e gaze from Bigscreen's `VRCFTMemmapData` shared memory (or the one `VRUPSCALE_GAZE_MAP` names, which the harness sets), placed in each eye's picture through its projection (`Proj`, raw "bottom" at the top edge). `log.cpp`: the log.
- `capture.cpp`: Translation's pictures. While `[translate] enabled`, `captureHz` times a second, one `CopySubresourceRegion` per eye from the proxy into a shared texture of ours (`captureSize` px around the gaze, or straight ahead), published as `VuCapture` with an event. A capture starts with the eye the compositor draws first, so both eyes are of one frame. Nothing is read back. With no app acknowledging (`captureAck`), one capture every two seconds. Each eye's picture carries the pose its frame was rendered with, read from the compositor's own record at the draw it is taken at (`CompositorPoseAtDraw`; `VuCaptureEye::pose`, `poseFrame`, `poseValid`); `compositor.cpp` watches the buffers for that while Translation is on (`g_watch`), whatever the head model. It also counts each eye's game frames by the changes of the texture drawn for it; a capture carries the count and the frame's age (`VuCaptureEye::shown`, `VuCapture::shownUs`), by which the app finds SteamVR's record of that frame where the compositor's can't be read.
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
- `vroverlay.cpp`: the page as a SteamVR dashboard overlay (IVROverlay_028 by function-table slot, a D3D11 texture on the headset's adapter). `main.cpp` draws it apart from the window at 96 dpi (1120×930 since the Depth warp switch, under the DLL's 1000 px eye-texture minimum, so the compositor never upscales it) and feeds the laser into the same pointer handlers as the mouse.
- Translation (see "Open: Translation" for how it works):
  - `translate.cpp`: the worker thread (captures → OCR → blocks → distances → labels → overlays) and the DeepL thread. Its overlays are plain IVROverlay_028 overlays in the standing space, one per label (`zakhazerd.vrupscale.label.N`, at most 24), by function-table slot like `vroverlay.cpp`. It reads the shared textures on a D3D11 device of its own, on whichever adapter opens them.
  - `ocr.cpp`: Windows.Media.Ocr by vtable slot (MinGW-w64 has no header for it; the IDs and method orders come from Windows' metadata). One language per engine. An `Ocr` belongs to its thread.
  - `trcore.cpp`: the plain computation, all covered by `--test-translate`: words into blocks, what is worth translating, which readings are one text (`ReadingSimilarity`, `CarryNumbers`, `CutAtEdge`), pixel ↔ ray, distance from the two eyes (`StereoDepth`) and from depth in the alpha (`AlphaDepth`), which pose a capture's texts are placed with (`FramePoses`: the compositor's own record of the frame, else SteamVR's frame record of it, which it finds), a label's place and colours, its picture (GDI+).
  - `deepl.cpp`: DeepL's `/v2/translate` and `/v2/usage` over WinHTTP. `VRUPSCALE_DEEPL_URL` replaces the server, with one on 127.0.0.1 or localhost only.
  - `main.cpp`: the Translation card (`IDC_TRANSLATE`, `IDC_TRKEY`, `IDC_TRCOPY`, and `IDC_SPEECH` for speech captions, whose switch is `[speech] enabled` and not part of the settings the DLL shares), `SyncTranslate` (the switch from the page, Ctrl+F11 mirrored from the DLL, Restore defaults), and `g_linkTr`, which keeps the lasting connection open while it is on.
- Speech captions (see "Open: speech captions" for how they work):
  - `sound.cpp`: one program's sound by Windows' process loopback, on a thread of its own. Its COM interfaces are declared in the file (an older MinGW-w64 has no header for them); `VuActivateOp` must stay outside the unnamed namespace, or GCC at -O2 drops the calls through it (the app crashed at the first capture until it was moved; -O1 hid it).
  - `spcore.cpp`: the plain parts, all covered by `--test-speech`: the runtime's events, utterances into sentences (`SpeechText`), the bar's picture and place, 48 to 16 kHz.
  - `speech.cpp`: the worker (the helper process, its socket over WinHTTP, the sound fed to it, sentences, the bar's overlay) and a DeepL thread of its own. `VRUPSCALE_SPEECH_URL` (a `ws://127.0.0.1:` address only) replaces the helper, `VRUPSCALE_SPEECH_WAV` the game's sound, `VRUPSCALE_SPEECH_LOG` names the log (the helper's own messages, `speech-runtime.log`, then go next to it).
- Testing it without SteamVR: build `test/stub/openvr_stub.c` (its header has the command), then run `vrupscale.exe --settings <test ini> --channel <name> --from-steamvr` with `VRUPSCALE_TEST_OPENVR` (the stub), `VRUPSCALE_TEST_STEAMVR_FLAG` (an existing file), `STUB_LOG`, `STUB_OVERLAY_EVENTS` (a laser script) and `STUB_DUMP_DIR` (the pictures sent) set. `Save()` rewrites the ini key by key on the window's thread: with a test ini on F: that took about 1.1 s, during which the page doesn't respond.

`test/`:
- `fake_compositor.cpp` and `temporal_tests.inc`: the harness. `DrawWindow` is a pass like SteamVR's VR View: an eye's texture over a window's whole target.
- `stub/openvr_stub.c`: stands in for `openvr_api.dll`, including Translation's label overlays, the speech captions' bar, the eyes (64 mm apart), a head pose (`STUB_HEAD`) that can swing by the clock (`STUB_SWING`), SteamVR's frame records per game frame (`STUB_FRAME_MS`, `STUB_RECORDS_LATE`) and a raw tracking space of its own (`STUB_RAW`). `stub/playwav.c`: plays a sound file, as the program whose sound the app captures in a test by hand. `stub/fakegaze.c`: stands in for Bigscreen's eye tracking client.
- `capture_test.inc`: the DLL's captures (23 checks, in the self-test). `pose_test.inc`: the pose scene (`pose.sh`). `depth_test.inc`: the depth scene (`depth.sh`). `text_scene.inc`: signs with text in stereo for `translate.sh` (`VRUPSCALE_TEST_SERVE_TEXT=1`), its unsteady and turning scenes (`VRUPSCALE_TEST_TEXT_SCENE=unsteady`, `turning`), and the compositor's record of each frame at the eye draws (`VRUPSCALE_TEST_TEXT_CB`). `fake_deepl.py`: DeepL's stand-in. `fake_speech.py`: the speech runtime's (its realtime socket, a script of what it "hears").

`tools/`:
- `shaders.sh` and `compile_shaders.cpp`: build `shaders.bin`. `compile_variant.cpp` (`ab/variant.sh`): shader variants for the harness, never in `shaders.bin`. `package.sh`: the release zip. `release_notes.py`: the release notes. `fonts.py`, `icon.py`: app assets.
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
| (RINGCHK, RINGCELL, RING) | 1 group/eye, L3 cells, input | Only with `frames` (see "Open: frames"), round GLOBAL: is the oldest kept frame still where the poses put it, over the picture and per cell; then this frame into the ring. |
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

## Open: what limits the picture (2026-12-02: FSR 4, jitter, exact motion, depth reprojection, the other eye)

The question was which of four things would most improve the picture: FSR 4 on the owner's NVIDIA card (a DX12 conversion accepted), jitter through a SteamVR driver that turns the headset (another VRChat user does that, writes depth into alpha and feeds DLSS), exact motion from depth and SteamVR's poses (and depth reprojection at every refresh), and cross-eye checks. Each was measured in the harness before anything was built. The work log with every number is `build\deep-2026-12-02\LOG.md` (ignored by git, on the owner's PC only).

**How it was measured.** The pose scene (640×640 → 832×832 at 1.3, 0.5° of turn and 0.3 cm of sideways movement a frame, which in pixels is 5°/s and 3 cm/s in the owner's headset at 45 fps; default settings, sharpness 0.5), PSNR against the true picture per region.
- The scene's truth in place of parts of the pipeline, through the real DLL (`oracle.sh`); a reference that puts the last N frames together with the true geometry and resamples nothing twice (`_IDEAL`); other upscalers on the same frames (`_EXPORT` / `_EVAL`). DLSS ran in a program of its own (`build\deep-2026-12-02\dlss`, with the SDK in `build\vendor\dlss`), never part of the repository.
- Noise floor: one head path repeats exactly. Over five paths (`VRUPSCALE_TEST_SEED`) the paired differences between two upscalers vary by 0.01 to 0.08 dB on the whole frame and up to 0.2 dB per region.
- FLIP (NVIDIA's perceptual measure, `NVlabs/flip`, BSD-3; lower is better) gives the same order: FSR 1 0.0483, ours 0.0535, ours with the truth 0.0416, DLSS K 0.0480, DLSS M 0.0407.

**The ladder** (dB; in brackets the difference to today's default and its spread over five head paths):

| | whole frame | room |
|---|---|---|
| FSR 1 | 32.73 (+0.24 ± 0.02) | |
| Temporal, default (affine) | 32.49 | 33.27 |
| `headModel=pose` | 33.09 (+0.60 ± 0.04) | +0.89 |
| `depth=alpha` + `headModel=pose` | 33.39 (+0.90 ± 0.01) | +1.18 |
| the true motion, and the truth about what was seen last frame | 33.73 (+1.24 ± 0.02) | +1.62 |
| and no colour clip, Lanczos-3 history | 34.50 (+2.01 ± 0.03) | +2.53 |
| reference, 8 frames | 35.53 (+3.04 ± 0.08) | +3.96 |
| reference, 16 frames | 36.24 (+3.75) | +5.02 |

- Exact motion is worth 0.3 dB over what `depth=alpha` + `headModel=pose` estimate already. The 2 dB left to the reference are the accumulator's: the history is resampled every frame, which blurs it, so only a short memory pays. With the true motion, `maxWeight` 1 / 2 / 4 / 8 gives 33.73 / 33.10 / 32.29 / 31.75.
- The reference places 8 frames by 8-bit inverse depth and the poses as well as by the true geometry (room and panels the same to 0.02 dB). That is what `frames` does (next section).

**B. Jitter: no as things are, a small yes once `frames` works.**
- A worn head jitters by itself. From about 2500 s of headset poses in the openhouse recordings (`build\deep-2026-12-02\headmotion.py`): it never turned slower than 0.3°/s. At the owner's 1187 px per tangent and 45 fps the last 8 frames cover the sub-pixel positions as 8 random offsets would (mean distance to the nearest sample 0.167 px in the middle; random 0.169, an 8-phase Halton pattern 0.142, one frame 0.382), and worse than 0.25 px in 0.05% of the time. Not in those recordings: a head resting on something.
- In the harness (whole frame dB, without → with an 8-phase jitter of the game's camera, for an accumulator that is told the jitter, and for the reference): camera perfectly still 33.30 → 35.93, reference 29.88 → 38.01; head held still (its tremor moves the picture 0.15 px a frame) 34.38 → 34.95, reference 34.99 → 36.02; slow turn 34.44 → 34.45, reference 35.57 → 35.59. Through today's DLL, which is not told: nothing in PSNR, and 1.5 to 2.5 dB of steadiness lost while the head is still.
- So jitter adds up to 1 dB in the stillest 3% of worn time and nothing otherwise. DLSS gains nothing from it under motion either (preset M at 2×: 31.57 without, 31.53 with).
- The mechanism is sound: SteamVR's compositor warps every frame from the pose and the projection that frame was rendered with to the newest pose (its distortion shader's constants `g_SceneTextureData[].matRendered*` and `matProj`), so a jitter in the frame's own recorded pose is undone at display, if the pose it warps to doesn't carry it too. A rotation is a poor jitter on a wide picture, though: it moves a point at tangent u by 1 + u² times what it moves the centre (2.1 times at the edge of a 0.7 area on a Beyond 2e, 3 times at the picture's edge) and up or down as well, so 8 phases fall on 4 places where the factor is 2. A shifted projection would be uniform.
- No driver was built or changed.

**A. FSR 4, DLSS: no.**
- FSR 4 doesn't run on an RTX 3090 from AMD's own distribution: FidelityFX SDK 2.4.0 has FSR 4.1.2 as signed DLLs for DX12 and Vulkan that need a Radeon RX 9000, 7000 or 6000 and fall back to FSR 3.1.6 elsewhere. Of the source that was public for a few hours in August 2025, AMD said it was posted "in error". Nothing was downloaded from anywhere but the vendors' own repositories. FSR 3.1.6's upscaler (MIT) was not run: it is FSR 2's design, whose accumulation lost 1.5 dB to ours here (`fsr2-experiments`).
- DLSS needs no DX12: it runs on D3D11 (NGX with a project ID; 310.9.16 from `NVIDIA/DLSS`). Fed with the true motion and depth, slow turn, no jitter, whole frame dB: preset K 32.14, M 34.76, E 31.51, against ours with the same truth 34.44 and FSR 1 32.71. Camera still with jitter: M 35.75, ours with the truth 35.93. At 2×: M 31.57, ours with the truth 29.47; M at 2× is 1.5 to 2.9 dB under ours at 1.3×.
- GPU time per eye at 2740² → 3562² on the RTX 3090: K 2.7 ms, M 10.7 to 11.1, E 1.45; ours takes 1.5 in the headset log. For both eyes of a game frame: ours 3.0, K 5.4, M 21 to 22 ms, of the 22 ms a frame has at 45 fps.
- So the best model equals our accumulator given the same motion and depth, at 7 times the GPU time, and would still need the motion and depth made for it. `frames` reaches more.
- Licence: the DLSS SDK (NVIDIA RTX SDKs License) lets an app ship its DLL, with attribution, for NVIDIA cards only, and forbids any use that would put the SDK under an open-source licence. Nothing of it is in the repository.

**C1. Exact motion from depth and poses: mostly there.** `depth=alpha` + `headModel=pose` hold 0.9 of the 1.24 dB that the true motion gives today's accumulator. What exact geometry is worth shows only without the recursive history: `frames`.

**C2. Depth reprojection at every refresh: built as an experiment, off by default (`depthWarp`, see "Open: depth warp").**
- SteamVR's compositor has one: `vrcompositor.exe` 2.19.6 holds a depth reprojection ("frame hallucination": a mesh moved by the game's depth and motion vectors; settings `depthReprojection*`, shaders `frame_hallucination_depth_vs`, `mv_depth_consistency_cs`). Valve's notes of 2.17.7 listed it and then took it out ("This feature has not shipped"). It needs depth that the game submits; VRChat submits colour only (no depth-format texture all session in the headset log), and an avatar shader can't change what VRChat submits.
- What SteamVR does at every refresh is the rotation-only warp above. So turning the head is already smooth between game frames. What judders at 45 fps is the head's own movement (parallax: under a pixel for a head swaying in front of something 2 m away, several px a frame for leaning past something near), moving things, and walking with the stick.
- A depth warp in the DLL would run at every refresh (75 Hz, both eyes; about 0.3 to 0.5 ms an eye by OUT's cost, it was thought: 0.5 at 2756² and area 0.6 in the harness since, see "Open: depth warp") from the avatar shader's depth, and correct the head's movement only. It is a kind of frame generation, which predates 0.6.0 (the ini still has `frameGeneration=0`) and was rejected for its artifacts, though it ran (see Rules). A depth warp's artifacts would be of the same kind (at the edges of near things, where it reveals what was hidden, on moving things), so it stayed unbuilt until the owner asked for it on 2026-12-02, behind a setting that is off by default (`[temporal] depthWarp`; see "Open: depth warp" for what it does and what it costs).

**D. The other eye: no, with 8-bit depth.**
- With the eyes as far apart in pixels as the owner's headset has them (`VRUPSCALE_TEST_IPD=0.274` at this scene's size), the reference with the other eye's frame of the same moment gains 1.2 dB over one frame alone with the true geometry, and 0.0 with 8-bit depth. Added to 8 frames of this eye: +0.2 (true), -0.2 (8-bit). The other eye's 8 frames too: +0.6 (true), -1.3 (8-bit).
- One step of 8-bit inverse depth moves a point further between the eyes (64 mm apart) than between frames (a head moves millimetres), so depth that places this eye's past frames exactly is too coarse for the other eye's.
- How alike the two eyes' errors are is the "two eyes" row of `pose.sh`. `frames` improves it by 2.2 dB without any cross-eye work.

## Open: frames (`[temporal] frames=N`, an experiment, harness only)

What the measurements above asked for: an accumulator that resamples nothing twice. With `depth=alpha` and `headModel=pose`, the DLL keeps the last N input frames of each eye (2 to 16) and their eye poses, and puts every output pixel that belongs to the still world together from those frames' own pixels: the pixel's point by its depth, that point's place in each kept frame by SteamVR's poses. The history stays for everything else (moving things, edges between depths, what the kept frames don't show, movement the poses don't hold), and the result goes into the history too. Off (the default, `frames=0`), no pass and no texture of it exists.

Settings (file only): `frames` (how many frames; 8 is what was measured most), `depthScale` (what the alpha means: alpha = depthScale / distance in metres; 0.25), `framesFit` (how far a kept frame's picture may lie from where the poses put it, input px; 0.25).

How it works (`IssueStream`, in this order after LK):
- **RINGCHK** (one group, 1024 points over the work area): each point of this frame, taken by its depth and the poses to the oldest kept frame; where that frame's depth there agrees, one Lucas-Kanade step over all points says how far that frame's picture lies from where the poses put it. For the whole work area and for each quarter of it (walking forward slides the quarters apart and the whole not at all); the largest counts.
- **RINGCELL** (per 8×8 input px, an L3 cell): the same question cell by cell, on L1 luma (Pack1) over 16×16 px against the oldest kept frame filtered as L1 is. A running mean over the frames (one frame's answer is noisy: every frame is aliased its own way), and each frame looks first where the mean says, so a slide that builds up is followed however far it goes. Into `slide` (R32_UINT, two half floats).
- **GLOBAL** (`T_GLOBAL_DF`): the fit, on top of the poses' whole motion (turn, and movement by each cell's depth: `PoseR*.w`). Then `RingAdvance`: the frame gets the next slot and its eye pose (`Cams`). All kept frames are dropped when the poses are missing, when the fit added more than 1 px to the poses' motion, or when RINGCHK's slide is over `framesFit`. It also counts for the log (below).
- **RING**: the frame (colour as the passes read it, the alpha as it is) into its slot of `ring` (R8G8B8A8, the work area).
- **REFINE** (`T_REFINE_DF`): how far a cell is for the frames goes into `flow2.w` (1 all, 0.75 nothing; anything above 0.5 still follows the head for the history). Nothing where the cell's own motion (LK) is more than 0.5 px from the model's or from the poses' alone; less where the fit adds to the poses' motion there (full to 0.1 px, nothing from 0.2: a cell too fine or too plain to show its own motion moves as the fit learnt from the others); less where RINGCELL's slide, the cell's or a neighbour's, is over `framesFit` (nothing from twice that).
- **ACCUM** (`T_ACCUMF_*`, `T_ACCUML3F_*`): where the 3×3 input pixels round the output pixel are at one depth and the cell counts: the 2×2 pixels round the point's place in every kept frame that shows it (its depth there agrees), weighted by a Gaussian (0.3 output px) of their distance to the point; clamped to this frame's 3×3 colours widened by half their range (something that changes where nothing moves); blended over the history's result by how many frames show the point (3 of them: a little; all: no history at all) and by the cell's weight.

**No depth: alpha 255** (301a7e6). The avatar shader writes at most 254; 255 is VRChat's own alpha (opaque things write 1): no depth texture that frame, the lens mask (which the shader leaves alone), the shader toggled off, a VRChat camera or mirror. With `depth=alpha` such a pixel has no depth:
- The fit counts it at inverse depth 0; REFINE and ACCUM give it no motion by depth and drop no history for it by depth (the depth history holds -1 there); the kept frames give it nothing; RINGCHK and RINGCELL leave it out.
- A frame with depth at under 5% of the fit's points (`DEPTH_MIN`) is taken as without depth everywhere (`Model` + 56 tells the later passes, + 52 holds the share). With `frames` it drops the kept frames and is counted.
- Measured with `pose.sh NODEPTH=all|edge|toggle` (the pose scene as below, the compositor's buffers, B with `frames=8`, whole frame): 255 in every frame, A and B 33.33 dB, nothing kept and nothing dropped by the fit (before: 33.23, the kept frames dropped at 31 of 31 new frames; `depth=alpha` off: 33.20, though the panels' motion error is smaller there, 0.64 px against 0.85; not looked into); a 12% band of 255 round the picture, as the lens mask leaves: B 33.29 → 34.03, 5.9 frames kept, none dropped (before: dropped at 21 and 28 of 31); 255 in frames 8 to 15 (the shader toggled off and on): B 34.09, 3.2 kept, none dropped.
- The log says per stream "depth in the alpha (depth=alpha works)" or "no depth in the alpha (...)" whenever that changes, and every `statsIntervalSec` "stats:   depth (stream #N): X% of the area had depth (the fit's points); F frames with depth, G without; there: median M m, the nearest tenth under P m". With no depth at all it prints the distances as 0.00 m.
- The self-test's performance section draws alpha 255 everywhere, so since then it times `depth=alpha` without depth: the GPU times below were measured before that.

The log (every `statsIntervalSec`, per stream that keeps frames): how many frames were kept beside each new one, how often they were dropped and why, and the poses' timing. Nothing tells the DLL which frame a pose belongs to, so `RingAdvance` compares the poses' motion at the picture's centre with the picture's own three ways: as they come, as if a frame late, as if a frame early. In the harness: 0.06 px a frame as they come against 0.62 and 0.62 (poses on time), and with `POSE_LAG=1` 0.63 to 0.65 as they come against 0.07 to 0.10 a frame late and 0.87 to 0.89 a frame early. The smallest names the timing; all three are small when the head is still.

Measured (RTX 3090, 2026-12-02; pose scene 640×640 → 832×832, 32 frames, poses on; A = `depth=alpha` + `headModel=pose` + Sharp history, B = A + `frames`; dB):

| Case | | room | panels | edges | revealed | whole | steadiness | two eyes |
|---|---|---|---|---|---|---|---|---|
| Slow turn (0.5°) | FSR 1 | 33.42 | 36.57 | 26.28 | 33.24 | 32.71 | 34.34 | 34.25 |
| | A | 34.57 | 37.14 | 25.95 | 34.48 | 33.48 | 36.26 | 35.67 |
| | `frames=4` | 35.62 | 37.82 | 26.01 | 34.74 | 34.09 | 36.54 | 36.17 |
| | `frames=8` | 37.21 | 38.71 | 26.03 | 34.81 | 34.87 | 38.33 | 37.84 |
| | `frames=16` | 37.77 | 39.03 | 26.02 | 34.66 | 35.11 | 39.26 | 38.62 |
| Head held still | A | 35.21 | 36.91 | 25.75 | 30.99 | 33.68 | 37.68 | 36.81 |
| | `frames=8` | 37.16 | 38.56 | 25.84 | 31.03 | 34.75 | 38.74 | 37.82 |
| Fast turn (2°) | A | 33.88 | 36.12 | 26.03 | 37.08 | 33.26 | 35.44 | 34.59 |
| | `frames=8` | 36.80 | 37.56 | 26.11 | 37.39 | 34.90 | 37.85 | 36.83 |
| Area 0.6, slow turn | A | 32.60 | 35.24 | 25.48 | 29.86 | 31.23 | 33.45 | 33.28 |
| | `frames=8` | 35.67 | 37.39 | 25.58 | 29.90 | 32.62 | 36.22 | 36.02 |

- The moving object is the history's in every case (21.58 both ways in the slow turn).
- Over five head paths (slow turn, `frames=8` against A): whole +1.33 ± 0.04, room +2.52 ± 0.08, panels +1.49 ± 0.05, steadiness +2.14 ± 0.05, two eyes +2.16 ± 0.06. No kept frames were dropped in any of them.
- FLIP: FSR 1 0.0483, A 0.0444, `frames=8` 0.0386. DLSS preset M, given the true motion and depth of the same frames: 0.0407, whole frame 34.76 dB, at 10.7 to 11.1 ms an eye.
- The reference with 8 frames and the true geometry: room 37.25, panels 39.80. The guards cost the panels a decibel (their texture is the finest; without the per-cell slide check 39.0, and the first prototype without any guard had 39.77).
- Through command lists: the same numbers as drawing directly.
- Sharpness. With the owner's settings (FSR 3 optical flow, Moving objects 0.8) at their sharpness 1.0: A 30.98, `frames=8` 31.42 (steadiness 33.44 → 35.11, two eyes 32.81 → 34.59). RCAS at 1.0 costs A 2.4 and B 3.2 dB against 0.75 here: at 0 / 0.25 / 0.5 / 0.75 the same settings give A 32.72 / 33.29 / 33.49 / 33.42 and `frames=8` 33.92 / 34.67 / 34.88 / 34.64. A picture that is already sharp wants less of it.
- What the guards do (slow turn, `frames=8`, B against A; "as A" means within 0.05 dB in every region):

| What happens | Before the guard that answers it | Now |
|---|---|---|
| Turning with the stick, 0.05 / 0.15 / 0.5 px a frame (the poses don't show it) | room 25.8 at 0.15 (A 34.5) | room +0.2 / as A / as A |
| Walking forward with the stick, 0.001 / 0.004 / 0.012 m a frame | panels 33.6, room 33.7 at 0.004 (A 37.3, 34.5) | as A |
| The object at 0.11 to 0.66 px a frame (below 0.25, one frame's motion estimate doesn't show it) | object 16.97 at 0.22 (A 21.14) | the object as A, whole +1.3 to +1.45 |
| A video on a wall, 0.1 / 0.5 px a frame | panels 33.42 at 0.5 (A 36.78) | panels 38.12 / 36.90 (A 37.09 / 36.78) |
| Poses a frame late, or no poses | | as A |

- GPU time per eye (self-test performance section with a static scene and pose, so that every kept frame counts for every pixel; area 0.6; two runs each):

| Input per eye | default | `depth=alpha` + `headModel=pose` | and `frames=8` | and `frames=16` |
|---|---|---|---|---|
| 1561×1735 → 2014×2238 | 0.29–0.30 | 0.45–0.66 | 0.79–0.81 | 0.83–0.86 |
| 2756×2756 → 3555×3555 | 0.67–0.74 | 1.06–1.22 | 1.58–1.81 | 2.14–2.31 |

  At 2756²: accumulate 0.23–0.29 (default), 0.69–0.77 with 8 frames, 1.14 with 16; the group round the global fit (with RINGCHK, RINGCELL and RING) 0.04, 0.31–0.51 with depth, 0.48–0.57 with 8 frames. So 8 frames add about 0.5 ms an eye to `depth=alpha` + `headModel=pose`, and those add 0.4 to 0.5 to the default (mostly the fit with depth, one group per eye). In the headset log the default path takes twice what this section measures (a larger area, FSR 3's search, VRChat on the same GPU): about 2 ms more per eye with 8 frames would be a fair guess, 4 ms of each game frame. Not measured.
- Memory: the ring is N frames of the eye's input at 4 bytes a pixel: 243 MB per eye for 8 frames at 2756² (the stream's line in the log gives the total). `shaders.bin` grew by 0.8 MB.
- Off (the default): A/B v1 v3 v7 v8 v9 u1 w1 x1 IDENTICAL to 12ad61a; self-test 224 and 226 passed, 0 failed (see Testing for the checks that fail now and then on a busy PC); `dxgi.dll` imports only KERNEL32 and msvcrt.

The avatar shader (not in this repository: the owner's Unity project, `Assets/vrupscale/VrupscaleDepthAlpha.shader`, on its `main` since ed11dc7; the first draft is `build\deep-2026-12-02\unity\VrupscaleDepthAlpha.shader`): it writes alpha = `_DepthScale` / distance along the view axis, at most 254/255, and nothing else (ColorMask A, queue 5000, the camera's depth texture), for the player's own VR eyes only (`USING_STEREO_MATRICES`, `_VRChatCameraMode`, `_VRChatMirrorMode`). Where the depth texture holds the near plane (the lens mask) it leaves the alpha alone. In Unity 2022.3.22f1 (built-in pipeline) it compiles (single camera, `STEREO_INSTANCING_ON`, `UNITY_SINGLE_PASS_STEREO`), and with a single camera in the editor (its test toggle) it wrote 32 for a cube 2 m away, 13 for a wall at 5 m, 1 at the far plane, and left the colour alone.
- On the owner's avatar (the "Mature (Misaki head test)" prefab): a quad under the hips, for the wearer only, switched by Lighting Controls/vrupscale Depth in the menu (on by default), with `_DepthScale` 0.25. The owner's ini has `depthScale=0.25` to match since 2026-12-02. It has to match: the depth warp's harness (`experiment/depth-warp`) lost 4.4 dB at 0.30.
- The depth texture comes from the avatar's own depth light ("DepthGet": a realtime directional light with shadows on, black, intensity 0.01), which the owner's avatars always carry for SSAO, so the shader assumes it (the owner's decision). Without one, Unity binds a small grey default that reads as about 0.23 m everywhere.
- Without the shader the alpha is 255: no depth (above).

Not verified, in the order it matters (only SteamVR and the headset can show):
- **The poses' timing: measured in the headset, and out of step.**
  - The session of 2026-12-02, 11:53 to 11:57: VRChat 2740² → 3562², `depthScale=1000` without the shader, `frames=8`.
  - The poses arrived at every frame, but no fixed timing fits. In px a frame, as they come / a frame late / a frame early:
    - 1.51 / 1.08 / 1.78 at 4.40 px moving;
    - 2.07 / 1.69 / 2.27 at 4.70;
    - 1.92 / 1.81 / 1.98 at 6.66;
    - all three 3.4 to 3.9 from 15 px moving, at the 4 px cap.
  - The kept frames were dropped at 97 to 100% of new frames, 80 to 95% of them by the fit.
  - Two explanations fit these sums, and they can't tell which:
    - a race: the newest frame's `GetFrameTiming` record is there about half the time when the compositor first shows the frame;
    - a pose per refresh rather than per game frame.
  - Either way, the app's poses can't give `frames`, or a depth warp, each frame's own pose.
- **The way on, allowed by the owner the same day:** read the compositor's own constants (`[temporal] poseSource`, see "Open: the compositor's poses"). In its first headset session (18:13 to 18:36) it read nothing, because SteamVR fills the buffers by GPU copies, and frames dropped its kept frames at 95 to 100% of new frames as before. It follows such copies since 26006d2.
  - Its distortion vertex shader has, for the very texture a draw samples, the pose and projection the frame was rendered with and its frame id: `SceneTextureIndexConstantBuffer_t` at cb2, 2800 bytes, with `g_nSceneTextureIndex` and `g_SceneTextureData[3]`, each holding `nFrameId` and, per eye, `matProj` and `matRendered0/1`.
  - It also has the pose the compositor warps to: `CompositorFrameInfoConstantBuffer_t` at cb3, `g_matCurrent0`.
  - Layouts are in `build\deep-2026-12-02\steamvr-shaders`.
  - How SteamVR writes these buffers: at least one by a GPU copy (the first headset session); from what, and how that is written, is the next session's log.
- **The shader in VRChat**: that the alpha reaches the eye texture (with MSAA, in worlds with post-processing, which may overwrite it), and what the depth texture costs in heavy worlds. Signs in the log: "depth in the alpha (depth=alpha works)" for the eye streams, the `depth` stats line's share of the area with depth and its distances, and, with the player standing in a quiet world, 6 to 7 of 7 frames kept.
- **The cost in VR with frames kept** (above: a guess), and the ring's memory next to VRChat's. With nothing kept (the session above) the temporal passes took 1.84 to 1.96 ms per eye and new frame. That is the global fit with RINGCHK, RINGCELL and RING 0.38 to 0.41, and accumulate 0.61 to 0.65. The log of 2026-12-01, without depth, pose or frames, had 1.5.
- **What the scene didn't have**: see-through things (their depth is that of what is behind them), mirrors (a reflection moves like something twice as far away), lights and shaders that change (only the colour clamp answers them), a head-locked menu over the world. The guards look at motion: what moves differently from its depth is caught where it has texture the half-resolution luma can see.
- **SteamVR's conventions** as `ControlPoseFrame` reads them: the eyes' poses in the head (sent on each new connection: an IPD change in between is not seen), canted displays, the standing space.
- A source that isn't 8-bit (HDR): the ring holds 8 bits.

Follow-ups noticed, not done:
- With `frames` working, jitter would be worth up to 1 dB while the head is still (see "what limits the picture"); it has to be known to the DLL.
- The ring only over the temporal area (half the memory at area 0.7), fewer taps where a frame's sample is far from the pixel.
- Edges between depths stay the history's (the nearest input pixel's depth is not the output pixel's there): 26 dB against FSR 1's 26.3 and DLSS M's 28.2. A dilated depth as FSR 2 has, or the depth of each kept frame's own pixel, might bring them in.
- The fit with depth runs as one group per eye and takes 0.3 to 0.5 ms at 2756².

## Open: the compositor's poses (`[temporal] poseSource`, an experiment, harness only)

The headset test of `frames` on 2026-12-02 showed that the app's records of SteamVR's frame timing reach the DLL on time or a frame late at random (see "Open: frames"), so they can't give each frame its own pose. The compositor's distortion vertex shader has, at every draw of an eye, the very frame it shows: its id, the pose and projection the game rendered it with, and the pose it warps it to. The owner allowed reading that on 2026-12-02; nothing may be written into SteamVR's buffers, shaders or state.

How it reads them (`compositor.cpp`):
- At an eye draw (the viewport one eye's half of the target): the vertex shader's constant buffers 0 to 3, by `VSGetConstantBuffers1` (a getter, no hook).
- What SteamVR writes into those buffers: detours on `Map`, `Unmap`, `UpdateSubresource` and `UpdateSubresource1`, on every method body as the other context hooks. They pass every call on unchanged; while the reader is on they copy what is written into the buffers found at the eye draws and those copied into them (16 at most): Map's pointer at Unmap, UpdateSubresource's source. Off (the default: `headModel` other than `pose`, or `poseSource=app`; and Translation off, whose captures read the same record, see "Open: Translation"), no buffer is watched and the detours only load a flag.
- What SteamVR copies into them on the GPU (since 26006d2; in the first headset session at least one was filled so, and nothing was read): the copy detours (`CopyResource`, `CopySubresourceRegion(1)`) tell the reader of a copy into a watched buffer (`CbNoteCopy`), and the buffer it comes from is watched too from then on (a feeder).
  - At a feeder's writes the reader copies the bytes its copies have taken: from the lowest any took to the highest, at most 16 KB, so that a buffer written in turns is read wherever its next copy takes from. More is not read, and the log says so.
  - Each copy then carries those bytes over into the watched buffer's copy.
  - Every copy keeps which of its 16-byte constants hold what was last written: a write marks what it wrote, a write to a feeder forgets the rest of it, and a copy from bytes not known marks what it covers unknown. A draw decodes only known bytes. The first draws after a feeder is found have nothing of it yet.
- The layout (`distort_vs_reproject_fv.asm` in `build\deep-2026-12-02\steamvr-shaders`): cb2 `SceneTextureIndexConstantBuffer_t` (2800 B): `g_nSceneTextureIndex`, and per entry `nFrameId`, per eye `matProj`, `matRendered0`, `matInvRendered0`; cb3 `CompositorFrameInfoConstantBuffer_t`: `g_matCurrent0`, `g_nSceneTextureIndexFallback`, `g_nTargetVsyncId`, `g_flReprojectNDCZ`; cb0: `g_nEye`, `g_bSceneRotationOnlyReprojection`. The entry is the shader's: the index, or the fallback when the entry's `nPredictedVsyncId` isn't the target. A matrix's registers are its rows in v' = v M.
- Checked before use: sizes; index, fallback and eye in range; the shader's eye is the draw's; `matRendered0` and `g_matCurrent0` rigid (orthonormal, det 1, reg0..2.w 0, reg3.w 1); `matRendered0` × `matInvRendered0` = I; `matProj` an OpenVR projection whose tangents are the app's projection's within 1% of the span; `g_matCurrent0`'s eye within 25 cm of `matRendered0`'s. Anything off: the app's poses (auto), and the log says why, once per reason.
- `[temporal] poseSource=auto` (the default) `| compositor | app`, file only. Each stream keeps the last two frames each eye's draws showed (`StreamNoteCompPose`); a run takes the turn and movement from the one before to the one on show. A change of source drops the kept frames once. A run at a draw that doesn't tell the eye (SteamVR's VR View) waits for the eye's own draw while that eye's draws are read (`StreamCompWaits`); the VR View then shows the proxy as it was.
- The log: once per buffer its description, how it is written and on which context, the binding windows, and for one filled by copies the copy's kind and context, the buffer it comes from and how that is written; writes on the immediate context after draws reading the buffer were recorded on a deferred context (late latching); whether SteamVR warps turning only or at one plane; a failure once it has lasted 150 draws without a good read, with how each buffer not read is filled; and a stats line (eye draws read, right, failed; new frames; runs posed from the compositor, from the app, without poses; source changes; runs left to the eye's own draw; GPU copies into its buffers and those that carried bytes over).

The harness (`pose.sh`): `CB=map|update|offset|copy|ring` writes the shader's buffers with the scene's true eye poses and binds them at the eye draws (`CompBind` in `temporal_tests.inc`: Map(WRITE_DISCARD) on the context the draws are recorded on, UpdateSubresource, one buffer bound with `VSSetConstantBuffers1` windows, default buffers filled by CopyResource from dynamic buffers of their size written by Map(WRITE_DISCARD), or by CopySubresourceRegion from one 12 KB dynamic buffer holding all three at the next of three places with every draw); `CB_FALLBACK=1` makes the table's index stale with the fallback right; `CB_TRANSPOSE=1` writes the matrices in the other convention; `POSE_RACE=p` sends each frame's app pose a frame late with the chance p; `WINDOW=1` draws both eyes over a window before the eye draws, as the VR View can.

Measured (RTX 3090, 2026-12-02; pose scene 640×640 → 832×832, 32 frames, slow turn; A = `depth=alpha` + `headModel=pose` + Sharp history, B = A + `frames=8`; dB; kept: frames kept beside each new one; timing: px a frame as the poses come / a frame late / a frame early):

| Case | B room | B panels | B whole | kept | timing |
|---|---|---|---|---|---|
| app poses on time, `poseSource=app` (the numbers of "Open: frames") | 37.21 | 38.71 | 34.87 | 6.3 | 0.059 / 0.621 / 0.622 |
| `CB=map`, `poseSource=compositor` | 37.20 | 38.72 | 34.87 | 6.1 | 0.059 / 0.621 / 0.622 |
| the same with `update`, `offset`, command lists with `map` and `update`, the fallback entry, and with the VR View first (also through command lists) | 37.20 | 38.72 | 34.87 | 6.1 | 0.059 / 0.621 / 0.622 |
| app poses raced (`POSE_RACE=0.5`), `poseSource=app` | 34.58 | 37.16 | 33.49 (A 33.48) | 0.3 | 0.467 / 0.268 / 0.818 |
| raced app poses, `CB=map`, `poseSource=compositor` | 37.20 | 38.72 | 34.87 | 6.1 | 0.059 / 0.621 / 0.622 |
| raced app poses, `CB=map`, `auto` (with and without the VR View first) | 37.22 | 38.73 | 34.88 | 5.9 | 0.060 / 0.637 / 0.636 |
| raced app poses, `CB=copy` and `CB=ring`, `auto` (also through command lists, and `copy` with the fallback entry; 26006d2) | 37.22 | 38.73 | 34.88 | 5.9 | 0.060 / 0.637 / 0.636 |
| no buffers, `auto` | 37.21 | 38.71 | 34.87 | 6.3 | as the app's |
| `CB_TRANSPOSE=1`, `auto` / `compositor` | 37.21 / 34.58 | 38.71 / 37.13 | 34.87 / 33.48 | 6.3 / 0 | |

- The raced app poses give the pattern of the headset session (a frame late smallest but never small, the kept frames dropped): the race explains it.
- 6.1 kept instead of 6.3: the first draw of a stream has no frame before it to pair with, so the ring starts a frame later. In `auto` the switch from the app's poses to the compositor's costs one run without poses (5.9).
- The reader's log in the harness: cb0 304 B, cb2 2800 B, cb3 400 B, how they were written as set up, "SteamVR warps turning only"; the transposed case says "matRendered0 is not a rigid transform as read (off by 0.032 ...)" once and stays on the app's poses (auto) or on none (compositor).
- Default settings: A/B v1 v3 v7 v8 v9 u1 w1 x1 IDENTICAL to 05ef6de; self-test 224 and 226 passed, 0 failed (the first runs, with Unity open and other sessions busy, failed the capture test's pacing and three timing checks once each; they passed when run again, and the capture test passed 3 of 3 with either DLL); `dxgi.dll` imports only KERNEL32 and msvcrt. The hooks' time in the stats line with the reader off: 05ef6de 1.28 and 1.19 ms/s, this build 1.24 and 1.19 (the harness serving two eyes at about 50 fps, 25 s, two runs each).

- With copies followed (26006d2): `CB=copy` with `CB_TRANSPOSE=1` is refused as before (the app's poses, 34.87). A first version kept only a feeder's last 8 copies; `ring` (3 buffers from 3 places) then read nothing at most draws (0 kept, 21 runs without poses). `translate.sh` turning 14 of 14 with `map`, `copy` and `ring`, also through command lists. The hooks' time in its stats lines: turning 13 to 19 ms/s whichever way the buffers are written, 20 to 26 through command lists; steady with `copy` 2.4 to 3.3. Default settings: A/B IDENTICAL to d6ab834; self-test on a quiet GPU 228 of 228 through command lists and 225 of 226 drawing directly (the "FSR 1 costs about the picture's size" timing check).

**The first headset session with the reader** (2026-12-02, 18:13 to 18:36, the build of 49eee40, `headModel=pose`, `frames=8`, the avatar's depth working):
- The vertex shader's cb0, cb2 and cb3 were at the eye draws with the expected sizes (304, 2800 and 400 B).
- "no write seen yet into ... cb0 (304 B), cb2 (2800 B) or cb3 (400 B)", then "a constant buffer of the eye draws is filled by a GPU copy". Not one of about 150 eye draws a second was read.
- So the app's poses stayed in use: frames kept 0.0 to 0.2 of 7, dropped at 95 to 100% of new frames, the poses' timing three ways about equal (2.96 / 2.93 / 2.96 px a frame at 10.7 px moving), as in the session before. Translation used SteamVR's frame records.
- The reader then knew nothing of which buffer was copied, from what. Since 26006d2 it follows copies from buffers the CPU writes, and the log names the copy and its source either way.

**The second headset session with the reader** (2026-12-03, 07:06 to 07:14, the build of fd02810, copies followed; `headModel=pose`, `frames=8`, the depth warp switched on from the app at 07:09:40):
- Copies are followed: three GPU copies into the eye draws' buffers per refresh (about 2250 in 10 s), two of three carrying bytes from a CPU write (1498 of 2247). cb0 and cb3 are read.
- cb2 (2800 B, default) is filled at every refresh by CopySubresourceRegion on a deferred context from another 2800 B default constant buffer, the same one all session, and nothing was seen writing that one: no Map, no UpdateSubresource(1), no copy into it, through any hooked body. The compositor drew with one device (…4ed960, not created through the two exports the DLL watches), its deferred context and its immediate context, whose UpdateSubresource(1) bodies were found and hooked at the first shared-texture open; no SetMultithreadProtected was seen. So no eye draw was read ("in 150 draws nothing readable came through them"), and everything fell back as before: frames kept 0.0 of 7, dropped at about 100% of new frames, the three timings about equal (3.3 / 3.2 / 3.4 px a frame at 14.6 px moving); the warp's pictures were made, but it planned nothing without the compositor's poses (no depthWarp stats line).
- What writes that buffer is not known. Candidates: initial data at its creation and nothing after (then the table would never change, which the shader's use of it contradicts); or a write past the hooked D3D11 calls (a driver-level late latch, CopyStructureCount, tiled-resource updates, a context made by CreateDeferredContext2 or 3, which aren't hooked). A GPU copy of it into a buffer of the DLL's own, read back a frame or two later, would show whether it holds the frames' poses and whether they change: built as a diagnostic the same day, with the owner's OK (next paragraph).
- Also in that session: depth from the avatar over 97 to 100% of the area, medians 0.9 to 2.1 m; VRChat at 3560² (1×) and 2372² (1.5×), switched back and forth; temporal passes 1.5 to 2.1 ms per eye and new frame; the hooks' CPU time 5 to 6 ms/s (16 once, while streams were made anew).

**The GPU readback of cb2's source (a diagnostic, 2026-12-03):**
- Once the reader has failed for want of cb2 (said after 150 draws) and cb2 is fed by a copy from a 2800 B buffer, for a minute: around each command list the compositor executes on its immediate context (at most one every 4 ms), the DLL copies that buffer into a staging buffer of its own before the list and after it, and cb2 after it, and reads them back once the GPU is done (Map with DO_NOT_WAIT: never waiting; `CompositorReadback`, called from the ExecuteCommandList detour). Our copies read SteamVR's buffers; nothing of SteamVR's is written.
- The log: the first table in full ("read back first: index ...; [k] frame, vsync, predicted, rigid or not, eye 0 at ..., it starts ..."), then once a second how many were read back and how long after the copies, how often the source changed between read backs and while a list ran, whether cb2 after the list matched it, the entry shown (frame, vsync, predicted) and how often a new frame came, how many were rigid with their inverses, and eye 0's position.
- The harness: `pose.sh CB=hidden` writes cb2's source, a default buffer, past the DLL's detours (`VrUpscaleDebugHidden`, a test hook that makes the harness's own calls pass as the DLL's), then copies it into cb2, as the headset showed. Through command lists (`VRUPSCALE_TEST_DEFERRED=1`; drawing directly there is no ExecuteCommandList, so no readback) the reader fails as in VR, and the readback decodes the table: rigid poses in all three entries, the frame shown rising with the game's frames (13 to 17 a second there), the source changing between read backs and while the list runs (the harness writes it inside the list), cb2 matching it every time; 25 to 35 read backs a second, 29 to 40 ms after the copies at the harness's frame rate.

**The third headset session: the readback** (2026-12-03, 07:51 to 07:55, the build of 2cfb81f; VRChat at 3560² (1×), `headModel=pose`, `frames=8`, `depthWarp=1`; the log in `build\deep-2026-12-02\logs\vr-2026-12-03-0756`):
- cb2's source holds the frames' render poses. Over the readback's minute (07:53:55 to 07:54:55) it was read back 4449 times, about once per refresh at 75 Hz, and every table was valid: the index in range, both eyes' `matRendered0` rigid with `matInvRendered0` their inverses.
- The entry shown changes with the game's frames: 24.6, 25.2 and 24.6 new frames a second over the same 10 s windows in which the DLL counted 23.9, 24.2 and 24.7. VRChat ran at about 25 frames a second for most of the session, and the shown frame's id stepped by 3 (the ids count refreshes); while it loaded a world, nothing changed for 12 s.
- It changes between the compositor's command lists and never while one runs (0 of 4449), and cb2 after every list was equal to it (4449 of 4449): it is the table the eye draws use, complete before the list that uses it starts.
- A read back came 13.3 ms after its copy on average (a refresh: it is polled at the next ExecuteCommandList), at most 41 ms; 4 seconds of 59 had one over 15 ms.
- Eye 0's position held to about a centimetre while the head was still. It lies about 14.5 m from the origin of the space these poses are in, which is `g_matCurrent0`'s too (the shader composes them). SteamVR's shader takes the world into the rendered eye with `matInvRendered0` (`distort_vs_reproject_fv.asm`: an eye block's registers 19 to 22), so `matRendered0` is the eye's pose, as the reader takes it.
- The reader itself still read nothing (frames kept 0.0 of 7, the warp planned nothing): the readback only looks. Read on the CPU, a table arrives a refresh after the refresh that uses it. That is too late for `frames` and the head model, which need a frame's pose when it is first shown, and for the warp, which has to know which frame a refresh shows. The way on: copy that buffer on the GPU, inside the compositor's command list, into a buffer of the DLL's own before its passes, and take the poses from there; a readback a refresh late for the log and Translation. Not built.
- Also in that session: depth over 77 to 100% of the area, medians 1.2 to 2.5 m; temporal passes 1.6 to 1.8 ms per eye and new frame; the hooks' CPU time 6.6 to 7.0 ms/s during the readback and 5.8 to 6.0 after it.

Not verified (only SteamVR can show; the log says within the first second of a session with `headModel=pose`):
- **What SteamVR's copies are**: from which buffer (its size, usage), written how (Map, UpdateSubresource, on which context), copied whole or in parts. If it is a buffer the CPU writes, within 16 KB of what its copies take, the reader follows it ("compositor poses:   cbN is filled by ... from ..."); if the copies come from something the GPU writes, or spread wider, the log says that once it has failed for 150 draws.
- **The layout and the convention.** That SteamVR 2.19.x binds these buffers at those slots with this layout, and its matrices as rows. If not, the log names the check that failed, and the app's poses stay in use. cb2's are confirmed by the readback of 2026-12-03 (every table rigid with its inverses, the frame ids in sequence); cb0 and cb3 have not been decoded together with it yet.
- **How SteamVR writes them**: Map or UpdateSubresource, on which context, and whether cb3 is written after the draws are recorded (late latching: logged). The reader decodes at the draw's recording; a late-latched `g_matCurrent0` would be older than the one shown (it matters for a depth warp, not for `frames`, which uses `matRendered0`).
- **That `matRendered0` is the render pose of exactly the frame in the texture the draw samples** (the shader samples that texture with it, so it should be).
- **The cost with the reader on**: one getter per eye draw, a copy of each write into the buffers, and of the bytes a feeder's copies take at each of its writes (counted in the stats line's time in hooks; the bytes may be in write-combined memory, slow to read).

## Open: depth warp (`[temporal] depthWarp`, an experiment, harness only)

The owner asked on 2026-12-02 for the depth reprojection at every refresh that "what limits the picture" (C2) left unbuilt: SteamVR shows a game frame at every refresh until the next one comes (at 45 fps on 75 Hz, twice, twice, once) and turns it from the pose it was rendered with to the head's pose at that refresh; the turn is all it corrects, so near things jump back by the head's movement at every refresh that shows a frame again. The warp moves the frame by the eye's movement since it was rendered, each pixel by its depth in alpha, before the compositor's draw samples it. It can't fix what moves on its own, walking or turning with the stick (the poses don't show it), or anything without depth.

How it works (the `depthWarp` section of `temporal.hlsl`, `StreamWarpPlan` and `WarpInputs` in `temporal.cpp`, `WarpBind` in `upscaler.cpp`):
- **The poses**: SteamVR's own for the draw, from the compositor reader (see "Open: the compositor's poses"): `matRendered0` of the entry the draw shows (the frame's render pose) and `g_matCurrent0` (the pose SteamVR turns it to), exact at every refresh. The movement in the frame's eye space, R^T (current − render), goes to `TParams.warpDelta`. With depthWarp on, the reader also reads cb1 (`g_matInvFoveProj`): the depth of the plane SteamVR's warp puts every point at (far when turning only; otherwise the warp moves points by their inverse depth beyond the plane's, `warpDelta.w`).
- **The plan** (CPU, once per refresh at its first draw in the headset): one eye per texture, the draw's frame the stream's newest, the plane known, the eye moved at most 5 cm since the frame, and the correction at the nearest depth WPLAN last found between `warpMin` and twice `warpMax` (until WPLAN has looked, from `warpMin` up). Then the draws in the headset sample the stream's warped picture (`warpTex`, the proxy's size) instead of the proxy; the VR View and any other draw sample the proxy.
- **WMAX** (new frames, with LUMA's groups): the nearest depth per 16 × 16 input px.
- **WMASK** (new frames, after REFINE, per REFINE cell): whether the warp moves the cell. Of the cell's motion from the last frame (f), SteamVR takes care of the head's turn (r, from the poses) and the warp of the parallax of the eye's movement at the cell's depth (t, from the poses: `TParams.warpStep`); the rest, o = f − r − t, is the cell's own (a thing moving by itself, the stick). Shown again later, the cell is off by o if warped and by f − r if not, so it is warped where |o| ≤ |f − r| + 0.5 input px (`WARP_OWN`), and left alone only if the frame before said so too (`WARP_KEEP`: aliasing makes a fine texture's motion look off in one frame and not the next). Something that moves along with the head (the user's hands, someone walking alongside) has f − r about 0 and is left as SteamVR shows it; the world while the stick turns the picture against the parallax is warped only where that is the nearer.
- **WPLAN** (one group per eye): the proxy shows the stream's newest frame, and that frame has depth (GLOBAL's `Model` + 56); the largest correction in the area between `warpMin` and `warpMax` (output px); else copy.
- **WARP** (16 × 16 proxy px a group, the whole proxy): per output pixel the frame's point the moved eye sees there, by fixed-point iteration from two seeds (the nearest depth around, the pixel's own), nearest wins, Catmull-Rom of the proxy there. Where no seed converges the moved eye sees what the frame doesn't show (just uncovered beside something nearer): the frame's background just beyond the nearer thing's edge is stretched over the gap. Points in WMASK's cells move; the rest stay. Alpha 255 is no depth: it doesn't move. Outside the area, and in tiles whose correction is under `warpMin`, the proxy is copied.
- Settings: `depthWarp=1`, the app's **Depth warp** switch in the Temporal card (greyed out outside Temporal mode) or Ctrl+F12 in VR. It needs `depth=alpha`, `headModel=pose` and `poseSource` auto or compositor, which stay file only; without them the switch does nothing. The switch shares it with the DLL like FSR 3 optical flow: `VuSettings.depthWarp` took a reserved slot (0 from an older app is off; the layout stays 7) and is in the file-merge table. File only: `depthScale` (as for `frames`; it must be the avatar shader's `_DepthScale`), `warpMin` 0.25 and `warpMax` 24 output px.
- The switch made the page 30 px taller (1120×930): the Temporal card grew by a row, the SteamVR card moved down, the Recent events card took 30 px (its log two lines more) and the Eye tracking card 30 px (its rows spaced out). Checked (2026-12-02): the self-test's two checks for it (Ctrl+F12 on and off with the status following, the app's switch through the channel); A/B v1 v3 v8 v9 u1 w1 IDENTICAL to the merge 992933e; through the OpenVR stand-in the page came out 1120×930 and a laser click on the switch saved `depthWarp=1`.
- The log: per stream every `statsIntervalSec`, the refreshes planned warped and why not the others, what the GPU warped and copied and why (a frame without depth among the reasons), the corrections, and the eye's movement since the frame at first showings and at refreshes that show a frame again (at a first showing it is SteamVR's re-prediction, about 0; about 32 mm would mean `g_matCurrent0` is the head, not the eye); the GPU time per warped refresh and eye.

The harness: the warp scene (`tools/ab/warp.sh`, `test/warp_test.inc`): the pose scene's room at every refresh of a 75 Hz display, a game at 45 fps (`FPS`), each frame rendered with the head's pose at its first refresh. SteamVR's turn (or its plane, `CB_PLANE`) is applied on the CPU to what each eye draw sampled, and that is measured against the truth rendered at the refresh's display pose, per region, at refreshes that show a frame again and at first showings; steadiness (the error's change from refresh to refresh); the worst 1% of the pixels' errors; and what the DLL did (warped with the true movement, another, copied, not planned). Movement in cm and degrees a second as on the owner's headset: the scene's 640 px pictures move by as many px as its 2740 px ones (every movement scaled by 4.28). `NODEPTH=all|edge|toggle` puts alpha 255 into every frame, a band round the picture or game frames 8 to 15.

Measured (RTX 3090, 2026-12-02; the warp scene at 640×640 → 832×832 (1.3), 60 refreshes at 75 Hz measured from the 15th, a game at 45 fps; A = `depth=alpha` + `headModel=pose` + Sharp history, B = A + `depthWarp=1`; whole-picture PSNR in dB at the refreshes that show a frame again, where the warp works; at first showings A and B are the same, about 34 dB, as there is nothing to correct):

| Case (as on the owner's headset) | A | B | room | steadiness | what B did |
|---|---|---|---|---|---|
| Head held still (tremor) | 31.95 | 32.56 | 33.48 → 33.86 | 38.52 → 40.18 | warped 34 of 36 |
| Swaying 3 cm at 0.5 Hz | 27.65 | 32.26 | 29.34 → 33.92 | 32.24 → 39.26 | warped 36 |
| Leaning 25 cm/s | 18.40 | 31.93 | 18.16 → 33.65 | 20.95 → 38.18 | warped 36 |
| Leaning 50 cm/s | 18.67 | 30.98 | 18.36 → 31.84 | 23.18 → 35.71 | warped 36 |
| Forward 25 cm/s | 19.89 | 24.73 | 25.03 → 31.47 | 25.46 → 30.25 | 7 of 36 copied: over `warpMax` at the picture's edges |
| Turning 60°/s | 30.95 | 31.48 | 31.96 → 32.33 | 35.11 → 35.85 | the eyes move as the head turns; SteamVR's turn doesn't correct that |
| Turning with the stick 30°/s | 18.13 | 18.16 | | | the poses don't show it |
| Walking with the stick 1 m/s | 19.75 | 19.75 | | | the poses don't show it |
| Leaning, the stick turning against it | 20.96 | 20.96 | 21.17 → 20.73 | 23.14 → 23.15 | WMASK leaves what the warp would make worse |
| Leaning, the stick turning with it | 17.56 | 18.17 | 17.18 → 17.83 | 20.20 → 21.28 | |
| Leaning, a thing moving along with the head | 18.84 | 29.60 | 18.18 → 33.54 | 21.00 → 37.89 | the thing 15.49 → 14.24 |
| Leaning, a thing moving against it | 18.71 | 28.76 | 18.16 → 33.64 | | the thing 8.90 → 7.98 (0.4% of the picture, far off its true place either way) |
| Leaning, a game at 22 / 60 fps | 18.63 / 18.38 | 31.10 / 31.47 | | | |
| Leaning, SteamVR's warp at a plane 2 m away | 22.44 | 31.39 | | | |
| Leaning, 6-bit depth | 18.41 | 31.11 | | | |
| Leaning, `depthScale` 0.30 where the shader's is 0.25 | 18.40 | 27.60 | | | every correction 20% too large |
| Leaning, `depthScale` 1000; no poses; no depth (alpha 255) | 18.40 | = A | | | nothing warped (no depth: copied, as the log says) |
| Leaning, alpha 255 in game frames 8 to 15 | 18.41 | 23.30 | | | 26 warped, 10 copied |
| Leaning, through command lists; with `frames=8` | | 31.93; 32.12 | | | |

- Over six head paths (`VRUPSCALE_TEST_SEED`): leaning, B − A +13.41 ± 0.16 dB (B 31.80 ± 0.12), steadiness +17.04 ± 0.22; swaying +4.99 ± 0.29 (B 32.16 ± 0.15), steadiness +7.51 ± 0.44.
- The worst 1% of the pixels (mean error, 8-bit levels), leaning: the room 130 → 31, edges 144 → 89, uncovered 151 → 96; the corrections 7.8 px on average, 8.6 at most (output px, as on the owner's headset). With the thing moving along with the head, its worst 1% goes 112 → 146 (its rim: cells that hold both it and the background).
- Which cells move (leaning; the thing moving along with the head; the stick against the lean; whole dB): all of them (`WARP_MASK 0`) 32.07; 25.59, the thing 7.97; 19.20. REFINE's own choice (`WARP_MASK 1`) 27.18 when leaning. WMASK's rule without `WARP_KEEP` 31.22; 29.33, the thing 14.55; 21.05; with it (the default) 31.93; 29.60, the thing 14.24; 20.96. Without `WARP_KEEP`, `WARP_OWN` 1 px and `WARP_VOTE` 4 of 9 gained up to 0.4 dB when leaning (31.62 with both); with it they added under 0.1 and cost the stick case 0.26; `WARP_OWN` 2 px let the thing move (12.21).
- What the gap shows (leaning, before WMASK): the background beyond the nearer thing's edge against the unwarped pixel, whole +1.5 dB, uncovered +9 dB. Lanczos-3 resampling (`WARP_SAMPLE 2`): +0.2 dB at seven times the loads of Catmull-Rom.
- The lens band (alpha 255 in 12% of the picture at each edge): that part has no depth and stays as SteamVR shows it (whole 18.45 → 19.94, panels 23.78 → 28.78); in VRChat it is the lens mask, never seen.
- Off (the default): A/B v1 v3 v7 v8 v9 u1 w1 x1 IDENTICAL to 8071f3e (dev a2d5933 merged in; and to 4e493aa before that merge); the pose and depth scenes identical; self-test 226 of 226, and through command lists 228 of 228 (one run 227: "replayed from command lists = issued one by one", which fails now and then; alone it failed 2 of 3 times with 8071f3e's DLL and 1 of 3 with this one); `dxgi.dll` imports only KERNEL32 and msvcrt. The poses read through GPU copies (`CB=copy`, `ring`, also through command lists) give the same numbers as `CB=map`.
- GPU time per eye (self-test performance section: a new frame at every draw, shown 2 mm from where it was rendered, depth in the alpha (a wall at 4 m, panels at 0.8 m), so the warp runs at every frame; with depthWarp against without, two runs): 1561×1735 → 2014×2238 at area 0.6 0.18 ms (the whole picture 0.39); 2756×2756 → 3555×3555 at area 0.6 0.48 and 0.50 ms (the whole picture 1.04 and 1.05). That holds WMAX and WMASK (each new frame) and WPLAN and WARP (each warped refresh); outside the area WARP only copies. In VR the warp runs at every warped refresh of both eyes: at the owner's 2740² → 3562² and area 0.7, about 0.6 ms an eye would be up to 1.2 ms of each 13.3 ms refresh (worked out from these, not measured in VR; the log's "GPU ms per warped refresh and eye" will say). Memory: one picture of the proxy's size per eye (51 MB at 3562²).

Not verified (only SteamVR and the headset can show):
- **The compositor's poses in VR.** The warp needs them at every draw (without them it plans nothing: "no poses read" in its log line). In the first headset session the reader read nothing, because SteamVR fills its buffers by GPU copies; it follows such copies since 26006d2 (see "Open: the compositor's poses" and "The first headset session with the reader" there). cb1, which the warp reads too, is followed the same way; while SteamVR turns only, the warp doesn't need it.
- **The avatar shader in VRChat**: on the owner's avatar it works (that session); without it VRChat's alpha is 255 on opaque things, which is no depth: nothing is warped (the log: copied, a frame without depth). `depthScale` must be the shader's `_DepthScale` (0.25 in the owner's ini): 0.30 instead lost 4.3 dB when leaning.
- **How SteamVR writes `g_matCurrent0`**: if it is written after the draws are recorded (late latching, which the reader logs), the warp goes by the pose of the recording, not the one shown.
- **That `g_matCurrent0` is the eye's pose, not the head's**: the log's movement at first showings should be about 0 (SteamVR's re-prediction); about 32 mm would say the head's.
- **SteamVR's own warp in the owner's SteamVR**: turning only is expected (the reader logs it); the plane's depth from cb1 is untried outside the harness.
- **What has no depth of its own in the depth texture** (see-through things, particles, VRChat's UI drawn into the eye texture): it gets the depth of what is behind it. Where it moves along with the head and has texture enough to show it (a menu fixed in view), WMASK leaves it alone; elsewhere it moves with what is behind it.
- **Fast leans**: a refresh that would need more than `warpMax` anywhere in the area is not warped at all.
- **WMASK in real scenes**: its threshold and `WARP_KEEP` were chosen on this scene's textures; what VRChat's finest textures, avatars' hands and moving people do to it is the headset's to show. A thing moving along with the head that the rule misses jumps by the head's parallax (as everything did before WMASK).
- **The cost in VR** (the harness's: above), and whether the stretched background beside near edges shows at 75 Hz.

Checklist for the headset (`[temporal] depth=alpha`, `headModel=pose`, `depthWarp=1`, `depthScale=0.25`, poseSource auto; the avatar with the depth shader on; `statsIntervalSec` as usual):
- The log within the first seconds: "compositor poses: reading them ..." (else the copy lines, see "Open: the compositor's poses"), and "for depthWarp, SteamVR's warp puts every point far (turning only)" (or "at one depth" and the depth).
- Per stream every stats line: "stats:   depthWarp (stream #N): R refreshes; planned warped P ..." with P near the refreshes that show a frame again; "The GPU warped G (mean c px ...)"; "The eye's movement since the frame: x mm at first showings" with x about 0 to 1 (about 32 would mean `g_matCurrent0` is the head's pose, not the eye's); "GPU ms per warped refresh and eye".
- In the headset: lean slowly sideways in front of something near (0.5 to 1 m: a pillar, a table's edge) at 45 fps: near things should stop stepping back and forth against the background; the thin band of stretched background on the side a lean uncovers; the user's own hands and avatars walking alongside (they should not jump with the head); turning with the stick while leaning. Ctrl+F12 or the Depth warp switch (in the dashboard too) toggles it at once, for comparing.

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
- **The poses' timing.** Whether `GetFrameTiming`'s newest entry already holds the pose of the frame the compositor is about to show, or only of the one before. The harness shows a frame's lag costs nothing measurable (the fit takes it up), but not what SteamVR does. Also whether the owner's SteamVR offers `IVRCompositor_029` (if not: no poses, the fit alone), and that `m_HmdPose` is the game's render pose (its header says "pose used by app to render this frame"). For `frames` a late pose is not harmless (the kept frames are dropped every frame), and with `frames` set the DLL's log says which timing fits the picture: see "Open: frames".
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
- Anything in VRChat: the shader (depth only into the VR eye cameras, not mirrors or VRChat's cameras, local only; alpha 255 marks no depth since 301a7e6), what a depth texture costs VRChat in heavy worlds (usually a depth light: the scene drawn once more), and whether the alpha survives worlds with post-processing. VRChat's eye textures are R8G8B8A8_UNORM_SRGB (the headset log), so 8 bits of alpha; 1/distance spends them where parallax is. The shader is on the owner's avatar since 2026-12-02 (see "Open: frames": it compiles in Unity and writes the right alpha for a single camera in the editor; not yet tried in VRChat).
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
   - The head's pose: the pose the captured frame was rendered with. The capture carries it where the DLL can read the compositor's own record of the frame (see "The compositor's own record"); else it is SteamVR's frame record of it, once the app knows which record that is (see "The captured frame's own pose"); until then, and whenever neither can be used, a guess: `IVRSystem::GetDeviceToAbsoluteTrackingPose` (standing), asked for half a game frame back (`poseMs`), as soon as the event wakes it.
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
- `--test-translate`: 25 checks then (39 now), all pass, including turned text (Windows reports the angle clockwise, and its boxes are in the upright picture).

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

**The captured frame's own pose (2026-12-02, at the owner's request, after the head-pose work).** A capture's texts were placed with a guess at the pose its frame was rendered with: the head half a game frame before the capture is noticed. While the head turns that is off by the turn of up to half a frame and more (at 22 fps and 60°/s about 1.5°, and a label is re-placed with every capture, 3 a second). SteamVR records the pose each game frame was rendered with (`IVRCompositor_029::GetFrameTiming`, `m_HmdPose`, as `app/poses.cpp` reads it); the app now places with that record, once it knows which record is a capture's. Three things about the records are written down nowhere, can't be seen without SteamVR, and are found out while it runs (`FramePoses` in `trcore.cpp`), with the guess in use until they are:
- **Which record.** The DLL counts each eye's game frames by the changes of the texture the compositor draws for it (a game hands over another texture with every frame: VRChat's three in turn), and a capture carries the count and how long that frame had been on show (`capture.cpp`; `VuCaptureEye::shown` and `VuCapture::shownUs`). The app numbers SteamVR's records as they come (read newest first over Translation's own connection at each capture, until a known one). Count and number run in step, so their difference is the same at every capture but for one taken just as a frame changes; the difference that six of ten of the last 15 captures agree on gives each capture its "counted" record. Without a count (one texture per eye, an older DLL): the newest record when the capture was noticed.
- **Whether that record is the frame's, or the one after it, or the one before.** SteamVR may hand out a frame's record before the frame is shown, while, or after. Decided by what the poses are for: a text read at two captures running, placed with each kind of pose (and with the guess), stays where it was in the world with the right one and jumps with a wrong one whenever the head's turn changed between the two captures. Only such readings count (the kinds 0.23° or more apart, one of them keeping the text within about 0.12°), at one distance both times, of texts whose distance is known, not while the world moves under the head's pose. A kind is taken once the readings make sure it keeps texts still in 8 of 10 (17 of 17 do), and dropped again under 6 of 10; a kind that is right only most of the time (the newest record, without the count, when records come while their frame is shown) is never taken.
- **Which tracking space.** The record's pose is compared with the head's pose at the same moment in the standing, the raw and the seated space; the space in which the records lie nearest counts (the standing one unless another is clearly nearer), and its poses are brought to the standing space by those two head poses.
A record far from where the head is (3° and 5 cm, plus a quarter second of the head's turn and movement) is not used. A wanted record that is not there yet is waited for (up to 80 ms; 25 ms while nothing is decided, for the record after). `[translate] poseFrame=guess|counted|after|before` forces one kind; `poseMs` still shifts the guess. `translate.log` (`[translate] log=1`) has, per capture, the DLL's count and the frame's age, SteamVR's newest records when the capture was noticed and at placing (frame index x times shown, and the vsync counter), the kind used and how far each kind's pose lies from the guess, a `label N read again` line per reading with how far each kind put the text from its last place, and a `poses:` line whenever the readings' verdict changes.

Measured (RTX 3090, 2026-12-02; `translate.sh` with the turning scene: two signs at 2 m and 4 m standing still, the head swinging 8° to each side in 2.5 s, up to 20°/s, a game frame every 45 ms in two textures per eye; a pixel is a tenth of a degree there):
- With the guess the labels are put up to 4.6 to 8.2 pixels (0.5° to 0.8°) from their middle place. With the frame's own pose every placing is within 0.7 to 0.8 pixels of one place. From one reading to the next a text is off by 0.33° with the guess, 0.07° with its frame's record and 0.52° with the record before or after (158 readings).
- Which record: found after 4.9 to 6.6 s of swinging (the stand-in hands out a frame's record as the frame starts: "the frame counted"); with the stand-in handing it out a frame late (`RECORDS=late`): "the frame after", after 4.9 s, the labels as still. By the count: 76 or 77 of 80 or 81 captures (the first five are not).
- Runs: turning 16 of 16, also with late records, through command lists, and at factor 1.3 with the head elsewhere; the steady scene 27 of 27 (one check more: no distance from an alpha that holds none) also at 1.3 with the head moved, the unsteady scene 20 of 20.
- `--test-translate`: 39 checks (8 new). The seven for the poses run `FramePoses` against a simulated head and game (frames of 3 or 4 refreshes at 75 Hz, a capture 3 times a second, a text 3 m away, records handed out a millisecond before a frame is shown, when the next frame is, a frame early, or 9 ms into the frame): the right kind is found in each case (after 20 captures) and the text is then placed within 0.04°; with records that come 9 ms into their frame the count gives every capture its own record, and without the count nothing is decided (the best kind keeps the text still in 78% of the readings) and the guess stays; records in a raw space turned and shifted against the standing one are found to be; a still head decides nothing.
- Two things about the turning scene, found on the way. (1) The upscaler takes the part of a texture that changes for the picture a game renders into a larger texture (`detectContent`): a corner changing at the top left together with the moving signs made it 904×910 of the 1400² texture, the capture's picture size went with it, and the two eyes no longer agreed on any distance. The scene changes two opposite corners with every game frame. (2) With the VR View's draws (`DrawWindow`: both eyes into one window) and two textures per eye in turn, the upscaler creates streams without end (about 500 in 36 s; "texture #3 continues stream #1: same eye (next texture of a rotating pool)", "the textures drawn into the eye viewport are on different histories; FSR 1 for all of them") and one eye ends up spatial: what the headset log of 2026-11-19 showed with SteamVR's VR View open, now in the harness. `VRUPSCALE_TEST_TEXT_VRVIEW=0` leaves those draws out (then 2 streams; the labels as still either way). (3) About one capture in 250 of this scene shows a picture some 0.4 s old: both labels 3° to 5° off for that one capture with every kind of pose alike, and in place again at the next (seen twice in about 20 runs, once through command lists; the check allows one). All three are the upscaler's side, not looked into here.
- With Translation off: A/B v1 v3 v8 u1 IDENTICAL to 05ef6de; self-test 226 passed through command lists; drawing directly all but one timing check of the performance section (twice "FSR 1 in the area only is cheaper"), and those checks fail at random with 05ef6de's DLL as well (its performance section alone: 17 passed once, 16 once; this DLL: 17 once, 15 once).

What the headset log says about the records (2026-12-02 11:55, `frames=8`, `depthScale=1000`, `headModel=pose`, about 40 new frames a second): the DLL's own comparison of the poses with the picture's motion fits none of its three timings (moving 32 px a frame: as they come 3.69, a frame late 3.62, a frame early 3.70 px; moving 4.7 px: 2.07, 1.69, 2.27), "a frame late" the smallest in each of 30 lines, and every kept frame was dropped. That fits a record that is there only about half the time when the compositor first shows its frame, and it fits a pose per refresh rather than per game frame (the head-pose session's reading). Against the first there is the DLL's count; with the second the readings decide nothing and the guess stays.

**The compositor's own record (2026-12-02, once the reader was on `dev`).** SteamVR's distortion shader has, at each eye draw, the pose the frame it shows was rendered with (see "Open: the compositor's poses"). `CaptureAtDraw` reads it at the very draw an eye's picture is taken at (`CompositorPoseAtDraw`), and the picture carries it: `VuCaptureEye::pose` (the eye's pose: the compositor's tracking space from the eye), `poseFrame` and `poseValid`; the channel's layout went to 7 for it. No record has to be matched to a capture this way: it is that frame's by how it is read.
- **The DLL.** The buffers are watched while Translation is on, whatever `headModel` is (`g_watch` in `compositor.cpp`; `CompositorReaderWanted`, which the upscaler's own use goes by, is as it was). They are read at the captures' draws only, 6 times a second. A draw's buffers are known from the first read on, so the first eye of the first capture has no pose. Only a draw that shows the eye (its viewport says which) gives one: a texture holding both eyes, taken by its slices where no draw has told the eye for a second, carries none. With `headModel=pose` the stats line's "eye draws read" counts these reads too.
- **The app** (`CapturePoses`). The pose of the eye the texts are read in, times the inverse of that eye's pose in the head, is the head's pose. Its tracking space is found as the records' is (the one in which it lies nearest the head's pose now, kept track of apart from the records') and it is brought to the standing space; a pose far from where the head is is not used. It is one more kind of pose for `FramePoses` (`kComp`) and the one used first (`Use`), with no record waited for.
- **Judged like the others.** A text read at two captures running stays put with the right pose. The compositor's record is left aside only while the readings make sure that it does not keep texts still (5 or more of them, leaving no more than 8 in 10 likely: 2 of 5, 5 of 10), as a record read a frame off would not. SteamVR's frame records are then used as above, or the guess.
- `[translate] poseFrame=compositor` forces it. In `translate.log`: `the compositor's record: frame N` in the `frames:` line; `placed with the compositor's record` and its space in the `pose:` line; its own figure in the `label N read again` lines; a `poses:` line when it is first used and when it is left aside. In `vrupscale.log`: "translate: the pictures carry the pose their frame was rendered with", or, after 12 captures without one, that they don't.

Measured (RTX 3090, 2026-12-02; the turning scene as above, the buffers holding each frame's pose):
- Every capture from the second on is placed with the compositor's record (79 of 79), and every placing of the two labels is within 0.6 to 0.8 pixels of one place from the first capture on. With SteamVR's frame records alone (`CB=0`) that took 5 to 7 s of swinging first (16 of 16 there, as before).
- 14 of 14 with the buffers written by Map, and by UpdateSubresource through command lists; 15 of 15 as one buffer bound in windows (`offset`) at factor 1.3 with the head elsewhere and a raw tracking space (`RAW`), the records found to be in it in 78 of 78 captures.
- A record a frame off (`CB_LATE=1`): left aside 2.2 s after the signs came up (still in 0 of 6 readings), then SteamVR's frame record is used: 17 of 17, also with late frame records.
- Steady 28 of 28 (also through command lists, 29 of 29 at 1.3 with the head moved and a raw space, 27 of 27 with `CB=0`), unsteady 21 of 21, `ALPHA=1` 28 of 28. `--test-translate` 43 (4 new: the record used from the first capture; in the raw space; a frame off and left aside for the frame record; a frame off with nothing to fall back on, the guess). The capture test: 2 checks more (no pose where the draws bind no record; each eye's picture carries its frame's pose from the second capture on).
- The hooks' time in the stats line is the same with and without the buffers: the steady scene 2.4 to 3.7 ms/s both ways, the turning scene 16 to 21 both ways (the VR View's stream churn, below).
- Translation off: A/B v1 v3 v8 u1 IDENTICAL to 30ac1c5; the pose scene with `CB=map`, raced app poses and `poseSource=compositor` gives the same numbers as at 30ac1c5 (whole 34.68 with `frames=8`); self-test 226 and 228 passed, 0 failed; `dxgi.dll` imports only KERNEL32 and msvcrt.
- Seen on the way, not this change's (each run passed when run again): with Unity busy the scene's game skipped frames, and in the fallback the frame count's vote lagged the records for up to 9 captures; a stale picture twice in one run of the turning scene (both labels 6.5 degrees off for one capture each, every kind of pose alike; the check allows one). The capture test run alone (`VRUPSCALE_TEST_ONLY=capture`) fails two pacing checks of its first case at 30ac1c5 too (3 of 3 runs); in the full self-test it passes.

Not verified (only SteamVR can show; all of "Open: the compositor's poses" applies):
- **That the DLL reads SteamVR's buffers at all.** If not, `vrupscale.log` names the check that failed ("compositor poses: ..."), no capture carries a pose and the labels go by the frame records or the guess, as before. In the first headset session with it (2026-12-02 18:13 to 18:36) it read nothing, the buffers being filled by GPU copies, and the labels went by SteamVR's frame records ("the compositor's record of the frames isn't read"). Copies are followed since 26006d2 (see "Open: the compositor's poses").
- **A buffer SteamVR never writes again.** The DLL sees what is written into a buffer from the first draw it finds it at. A buffer written before that and not again (the one with `g_nEye`, if SteamVR keeps one per eye) stays unknown: "no write seen yet into the vertex shader's cb0" would then be the log's last word on it. Reading such a buffer back once (a copy to a staging buffer) would mend that; not built.
- **The tracking space of `matRendered0`.** Found while it runs (the `pose:` line names it); with a space that is none of the three the pose lies far from the head and is not used.
- **Draws recorded on a deferred context and buffers written later on the immediate one** (late latching): the read at the recording could be a frame off. The readings would show it (the compositor's record left aside, in the `poses:` line).

Not verified (only SteamVR and the headset can show):
- **Everything about SteamVR's records**: that `m_HmdPose` is the pose the game rendered with, one record per game frame, when a record comes, how far back `GetFrameTiming` reaches (the app needs the records since the last capture, 8 to 25 of them), that the count of texture changes is VRChat's frames (three textures in turn in the headset log), and the tracking space. Where any of it is otherwise the readings decide nothing and the labels stay with the guess, as before; the log shows which.
- **How long it takes to decide** with real text: it needs a text read at captures running while the head's turn changes, about 20 such readings. Windows' recogniser's own jitter in VRChat's picture was not measured; if it is over about 0.12° nothing is decided (the `poses:` line gives each kind's share and its off-by).
- **The cost** of the calls to SteamVR (about 4 to 30 `GetFrameTiming` and 3 pose calls per capture, 3 captures a second).
- The decision lasts for the app's run. Once a headset log has it, the kind found could be the start value.

Checklist for the headset (Translation on, `[translate] log=1`, a world with Japanese text, the new DLL and app installed): look at a text, turn the head to and fro for 20 s, then send `translate.log` and `vrupscale.log`. In them:
- `vrupscale.log`: the "compositor poses:" lines (what the reader found) and "translate: the pictures carry the pose their frame was rendered with".
- `translate.log`: "placed with the compositor's record" in the `pose:` lines and the space named there; in the `label N read again` lines, how far each kind of pose puts a text from its last place; a `poses:` line saying the compositor's record is used, or left aside.
- Without the compositor's record: a `poses:` line ending in "is the captured frame's" (which kind) and "frame found by counting" in the `pose:` lines.
- And whether the labels hold still on their texts while the head turns.

**Distance from depth in the alpha (2026-12-02, same request).** With `[temporal] depth=alpha` the app also reads the left picture's alpha (`AlphaDepth`: alpha = `depthScale` / metres, the middle value under the block's inner part). The proxy keeps the source's alpha through every path (OUT writes the source's alpha, OUTER and FSR 1 the spatial one), and the run with `ALPHA=1` shows it does with Temporal and `depth=alpha` on. In 8 bits with the scale 0.25 one step is 3% of the distance at 2 m and 6% at 4 m, where the two eyes tell it to under 1% (0.4 to 0.75% in the steady scene); and under see-through writing (text that writes no depth) the alpha holds the depth of what is behind. So the two eyes come first, and the alpha serves where they tell nothing (no match, one eye captured) and where they put a text farther away than the picture shows there, which can't be (a wrong match; then the log says so). No alpha counts as depth at 0 (nothing drew there), at 255 (what opaque things have without the shader) or for a distance outside 0.3 to 100 m, so a picture without the shader, or the test setting `depthScale=1000`, gives none. `translate.sh` with `ALPHA=1` (depth in the scene's alpha, the first sign missing from the right eye's picture, the others placed in it as if twice as far): 27 of 27, the signs at 1.99 m and 3.98 m for 2 m and 4 m, and "8.74 m by the two eyes" refused. Not verified: anything with the avatar shader in VRChat.

Not verified, in the order it matters:
- **The fixes in the headset**, and how the labels sit, hold still and read there. Whether SteamVR 2.19.3 treats 24 small overlays fine.
- **How well text in VRChat worlds is read**, and how its readings differ there: the measurement above shifts clean writing; shimmer, distance and slanted walls are not in it. DeepL itself is only reached from the owner's runs; the tests use the stand-in.
- **The head pose's timing.** Where a capture carries no pose from the compositor and the app has not found which of SteamVR's records is its frame (above), the labels go by the guess: the pose half a game frame back (from the status's new-frames rate), which assumes SteamVR extrapolates backwards for a negative time. If labels trail or lead while the head turns and the log's `poses:` line never decides, `[translate] poseMs` shifts the guess.
- **SteamVR's projection convention.** `trcore.cpp` takes raw "bottom" (the positive value) as the tangent at the picture's top edge, as SteamVR's own projection matrix does, and so do `capture.cpp` and (since the fix below) `gaze.cpp`. Evidence on the owner's Beyond 2e: its raw values are -1.317 and 0.958, and its gaze calibration offset was -0.4755, about what the opposite reading in the old `gaze.cpp` had to be corrected by (predicted -0.36 to -0.42). If labels sit a constant 10°+ too high or low, this is the place, and the gaze ring and cross would then be off the same way.
- **Wine:** `capture_test.inc` skips its pixel checks if the shared texture can't be opened from a second device (4 fewer checks). Not run under Wine.

Follow-ups noticed, not done:
- **The VR View and Temporal mode** (the upscaler's side, not Translation's; not looked into): in the log of the second try, "the textures drawn into the eye viewport (0,0 2560x1336) are on different histories; FSR 1 for all of them until they share one" comes 23 times between 08:11 and 08:23: the VR View's pass, both eyes into one viewport, seems to put the eyes on FSR 1 now and then. In the same log the stream numbers go from #14153 to #15190 between 08:23 and 08:26; VRChat changes its render size there ("now renders 2372x2372"), which starts new streams too, so the VR View's part in that is not known.
- **Walking or turning with the stick: what the upscaler's fit could do for the labels (asked 2026-12-02, not built).** Every game frame the DLL's global fit measures how the picture moves; with `headModel=pose` it is fitted on top of the poses' turn, so what it holds is what the poses don't: the stick (and the head's own movement where no depth is known). It lives in a GPU buffer (`Model`) that nothing reads back. Reading it back is cheap and has a precedent (the counters and the cameras for the log: a small copy and a `Map` that doesn't wait, a frame or two late). Two uses, both needing Temporal mode (FSR 1 has no fit), the fit's own area, and files that are the depth-warp branch's for now (`temporal.cpp`, `control.cpp`, `control_shared.h`):
  - *Hide sooner.* The DLL publishes how far the fit moves the picture's centre beyond the poses (px a frame) in a small mapping beside the channel, like the pose share. When that stays over a pixel or so for two or three frames the world is moving: the app hides the labels at once and has them placed anew at the next capture, instead of leaving them hanging for a third of a second and more. About 80 lines in the DLL and 60 in the app, no GPU time to speak of.
  - *Follow.* The whole model goes out, and the app moves each label every game frame by the model's motion at the label's place (at the label's own depth where the fit has depth, `depth=alpha`). Turning with the stick is the same at every depth and would follow well; walking only with depth, or for labels near the depth the fit settled on. It costs a `SetOverlayTransformAbsolute` per label and frame while moving (24 labels at 45 fps: about 1000 calls a second to SteamVR, their cost not measured) and a thread at the game's rate; the fit's error adds up only until the next capture. What pulls the fit pulls the labels: something large that moves in view.
  - Hide sooner first; follow only if that is not enough. Without `headModel=pose` the app would have to take the head's own turn out of the fit, which it can do now that it has the frames' poses.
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
- No shortcut in VR (the DLL's Ctrl+F keys are all taken, F12 by the depth warp since 2026-12-02; one more needs another key, the DLL and the channel). The switch is on the page, in the dashboard too.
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
