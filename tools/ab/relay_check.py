# tools/ab/relay_check.py <dir> <app> <stub dll>: the gaze the app hands the DLL, end to end (run by tools/ab/relay.sh).
# Starts the real vrupscale.exe as SteamVR starts it (--from-steamvr) against the OpenVR stand-in, with [eyes] relay=1:
# VRCFaceTracking's OSC, sent here to the relay's port, must reach "VRChat" (a socket here) as it was sent, and the
# eyes must reach the DLL's mapping for the app's gaze, which this script makes as the DLL makes it. Then SteamVR's own
# eye tracking (the stand-in's foveation centre, STUB_FOVEATION): in the mapping while the DLL looks for the app's gaze
# (VuGazeShare.wanted, renewed here as the DLL renews it), never while the relay writes, and not asked while the DLL
# doesn't look. Loopback only.
import ctypes, mmap, os, socket, struct, subprocess, sys, time

d, app, stub = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(d, exist_ok=True)


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def ostr(s):
    b = s.encode() + b"\0"
    return b + b"\0" * (-len(b) % 4)


def msg(addr, *floats):
    return ostr(addr) + ostr("," + "f" * len(floats)) + b"".join(struct.pack(">f", f) for f in floats)


def bundle(*parts):
    return ostr("#bundle") + struct.pack(">II", 0, 1) + b"".join(struct.pack(">I", len(p)) + p for p in parts)


port, to = free_port(), free_port()
channel = "vrupscale.relaytest.%d" % os.getpid()
ini = os.path.join(d, "vrupscale.ini")
with open(ini, "w") as f:
    # (withSteamVR stays on: the app then closes with the stand-in's quit; the page goes to its dashboard, no window)
    f.write("[app]\nmanageResolution=0\ncheckUpdates=0\n")
    f.write("[eyes]\nrelay=1\nrelayPort=%d\nrelayTo=%d\n" % (port, to))
open(os.path.join(d, "steamvr.flag"), "w").close()
quit_file = os.path.join(d, "quit")
if os.path.exists(quit_file):
    os.remove(quit_file)

# the DLL's mapping for the app's gaze (control_shared.h's VuGazeShare: magic, size, seq, wanted, then the 64-byte sample,
# whose last 4 bytes are its origin: 0 the relay, 1 SteamVR); wanted 0 to begin with: the DLL has Bigscreen's gaze
share = mmap.mmap(-1, 4096, tagname=channel + ".gaze")
share[0:8] = struct.pack("<II", 0x5A475556, 80)

vrchat = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
vrchat.bind(("127.0.0.1", to))
vrchat.settimeout(0.3)
vrcft = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

env = dict(os.environ)
env.update(VRUPSCALE_TEST_OPENVR=stub, VRUPSCALE_TEST_STEAMVR_FLAG=os.path.join(d, "steamvr.flag"),
           STUB_LOG=os.path.join(d, "stub.log"), STUB_QUIT_FILE=quit_file, STUB_OVERLAY_HIDDEN="1",
           STUB_FOVEATION="0.1 -0.05")   # (each eye's NDC, circling 0.05 round it once in 2 s)
proc = subprocess.Popen([app, "--settings", ini, "--channel", channel, "--from-steamvr"], env=env)
failed = checks = 0
k32 = ctypes.windll.kernel32
k32.GetTickCount64.restype = ctypes.c_ulonglong
k32.GetTickCount.restype = ctypes.c_uint32


def check(ok, what):
    global failed, checks
    print("  %s %s" % ("ok  " if ok else "FAIL", what))
    failed += 0 if ok else 1
    checks += 1


last_seq = [0]


def watch(seconds, looking):
    """Every new sample in the mapping for that long: (time, origin, the sample's bytes). looking: the DLL looks for the
    app's gaze (wanted renewed with GetTickCount() | 1, as the DLL does), else wanted 0."""
    seen, t0 = [], time.time()
    last_seq[0] = struct.unpack_from("<i", share, 8)[0]
    while time.time() - t0 < seconds:
        share[12:16] = struct.pack("<I", (k32.GetTickCount() | 1) if looking else 0)
        a = struct.unpack_from("<i", share, 8)[0]
        if a != last_seq[0] and a % 2 == 0:
            raw = bytes(share[16:80])
            if struct.unpack_from("<i", share, 8)[0] == a:
                last_seq[0] = a
                seen.append((time.time(), struct.unpack_from("<I", raw, 60)[0], raw))
        time.sleep(0.001)
    return seen


def on_circle(raw):
    """How far each eye's direction lies off the stand-in's circle, back in its NDC (the stand-in's projection)."""
    v = struct.unpack_from("<9f", raw, 0)
    worst = 0.0
    for e, (l, r) in enumerate(((-1.3, 1.1), (-1.1, 1.3))):
        x, y, z = v[3 * e: 3 * e + 3]
        if z <= 1e-4:
            return 9.0
        top, bottom = 1.2, -1.25
        nx = (2 * x / z - (r + l)) / (r - l)
        ny = (2 * y / z - (top + bottom)) / (top - bottom)
        worst = max(worst, abs(((nx - 0.1) ** 2 + (ny + 0.05) ** 2) ** 0.5 - 0.05))
    return worst


try:
    # wait until it passes packets on (no eyes in these)
    ready, t0 = False, time.time()
    while not ready and time.time() - t0 < 10:
        vrcft.sendto(msg("/avatar/parameters/v2/JawOpen", 0.1), ("127.0.0.1", port))
        try:
            ready = vrchat.recv(65536) == msg("/avatar/parameters/v2/JawOpen", 0.1)
        except socket.timeout:
            pass
    check(ready, "the app's relay listens on port %d and passes packets on to port %d (%.1f s after the start)" % (port, to, time.time() - t0))
    while True:   # (late copies of the probes)
        try:
            vrchat.recv(65536)
        except socket.timeout:
            break
    seq0 = struct.unpack_from("<i", share, 8)[0]
    sent = []
    for i in range(50):
        # VRCFaceTracking's way: avatar parameters in a bundle, here with a prefix (FT/) as some avatars have them
        sent.append(bundle(msg("/avatar/parameters/v2/MouthOpen", 0.01 * i),
                           msg("/avatar/parameters/FT/v2/EyeLeftX", 0.01 * i), msg("/avatar/parameters/FT/v2/EyeRightX", 0.01 * i - 0.05),
                           msg("/avatar/parameters/FT/v2/EyeY", 0.1)))
        sent.append(msg("/tracking/eye/EyesClosedAmount", 0.0))
    for p in sent:
        vrcft.sendto(p, ("127.0.0.1", port))
        time.sleep(0.003)
    got = []
    while True:
        try:
            got.append(vrchat.recv(65536))
        except socket.timeout:
            break
    check(got == sent, "VRCFaceTracking's packets reach VRChat as they were sent, in order (%d of %d)" % (sum(1 for a, b in zip(got, sent) if a == b), len(sent)))
    seq = struct.unpack_from("<i", share, 8)[0]
    lx, ly, lz, rx, ry, rz, cx, cy, cz, conf, ts, valid, lc, rc = struct.unpack_from("<10fqi2f", share, 16)
    age = k32.GetTickCount64() - ts
    samples = (seq - seq0) // 2   # (a write makes the sequence odd, then even)
    check(samples == 100 and abs(lx / lz - 0.49) < 1e-4 and abs(ly / lz - 0.1) < 1e-4 and abs(rx / rz - 0.44) < 1e-4 and cz == 0 and valid == 1 and 0 <= age < 3000,
          "the eyes in the DLL's mapping: %d samples (one a packet with eyes), left %.3f %.3f, right %.3f, no combined, %d ms old"
          % (samples, lx / lz if lz else 0, ly / lz if lz else 0, rx / rz if rz else 0, age))

    # SteamVR's own eye tracking, while the DLL looks for the app's gaze (from the first, which comes once the app's
    # connection to SteamVR is up and its start's other work done: a second or two after it starts)
    t0 = time.time()
    while time.time() - t0 < 8 and not any(k[1] == 1 for k in watch(0.1, True)):
        pass
    first = time.time() - t0
    watch(1.0, True)
    s1 = watch(1.0, True)
    steam = [k for k in s1 if k[1] == 1]
    worst = max((on_circle(k[2]) for k in steam), default=9.0)
    check(len(steam) >= 20 and len(steam) == len(s1) and worst < 0.003,
          "while the DLL looks: SteamVR's gaze in the DLL's mapping (the first %.1f s after it began to look), %d samples in a "
          "second (%d of another origin), each eye on the stand-in's circle (off by %.4f at most)"
          % (first, len(steam), len(s1) - len(steam), worst))
    # the relay's gaze first: none of SteamVR's while VRCFaceTracking sends eyes, SteamVR's again half a second after
    during, last_sent = [], 0.0
    for i in range(40):
        vrcft.sendto(bundle(msg("/avatar/parameters/v2/EyeLeftX", 0.2), msg("/avatar/parameters/v2/EyeRightX", 0.2),
                            msg("/avatar/parameters/v2/EyeY", -0.1 - 0.001 * i)), ("127.0.0.1", port))
        last_sent = time.time()
        during += watch(0.01, True)
    relayed = [n for n, k in enumerate(during) if k[1] == 0]
    first_relay = relayed[1] if len(relayed) > 1 else None   # (from its second: one of SteamVR's may cross its first)
    steam_during = sum(1 for k in during[first_relay:] if k[1] == 1) if first_relay is not None else -1
    s2 = watch(1.2, True)
    back = next((k[0] - last_sent for k in s2 if k[1] == 1), None)
    check(first_relay is not None and steam_during == 0 and back is not None and 0.42 <= back < 0.9,
          "the relay's gaze comes first: %d of SteamVR's once the relay writes, SteamVR's again %s after the relay's last packet"
          % (steam_during, "%.0f ms" % (1000 * back) if back is not None else "never"))
    while True:   # (the relay's packets, passed on)
        try:
            vrchat.recv(65536)
        except socket.timeout:
            break
    # the DLL has Bigscreen's gaze (wanted 0): SteamVR isn't asked
    watch(0.3, False)
    s3 = watch(0.6, False)
    check(len(s3) == 0, "while the DLL doesn't look: nothing written (%d samples)" % len(s3))
finally:
    open(quit_file, "w").close()   # the stand-in's VREvent_Quit: the app closes as when SteamVR quits
    try:
        code = proc.wait(timeout=15)
        check(True, "the app closed when the stand-in for SteamVR quit (exit %d)" % code)
    except subprocess.TimeoutExpired:
        proc.kill()   # (only this process: the one this script started)
        check(False, "the app didn't close when the stand-in for SteamVR quit: killed")
    share.close()
print("RESULT: %d passed, %d failed" % (checks - failed, failed))
sys.exit(1 if failed else 0)
