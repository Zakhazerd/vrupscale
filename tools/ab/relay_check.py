# tools/ab/relay_check.py <dir> <app> <stub dll>: the VRCFaceTracking relay end to end (run by tools/ab/relay.sh).
# Starts the real vrupscale.exe as SteamVR starts it (--from-steamvr) against the OpenVR stand-in, with [eyes] relay=1:
# VRCFaceTracking's OSC, sent here to the relay's port, must reach "VRChat" (a socket here) as it was sent, and the
# eyes must reach the DLL's mapping for the relayed gaze, which this script makes as the DLL makes it. Loopback only.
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

# the DLL's mapping for the relay (control_shared.h's VuGazeShare: magic, size, seq, reserved, then the 64-byte sample)
share = mmap.mmap(-1, 4096, tagname=channel + ".gaze")
share[0:8] = struct.pack("<II", 0x5A475556, 80)

vrchat = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
vrchat.bind(("127.0.0.1", to))
vrchat.settimeout(0.3)
vrcft = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

env = dict(os.environ)
env.update(VRUPSCALE_TEST_OPENVR=stub, VRUPSCALE_TEST_STEAMVR_FLAG=os.path.join(d, "steamvr.flag"),
           STUB_LOG=os.path.join(d, "stub.log"), STUB_QUIT_FILE=quit_file, STUB_OVERLAY_HIDDEN="1")
proc = subprocess.Popen([app, "--settings", ini, "--channel", channel, "--from-steamvr"], env=env)
failed = 0


def check(ok, what):
    global failed
    print("  %s %s" % ("ok  " if ok else "FAIL", what))
    failed += 0 if ok else 1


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
    k32 = ctypes.windll.kernel32
    k32.GetTickCount64.restype = ctypes.c_ulonglong
    age = k32.GetTickCount64() - ts
    samples = (seq - seq0) // 2   # (a write makes the sequence odd, then even)
    check(samples == 100 and abs(lx / lz - 0.49) < 1e-4 and abs(ly / lz - 0.1) < 1e-4 and abs(rx / rz - 0.44) < 1e-4 and cz == 0 and valid == 1 and 0 <= age < 3000,
          "the eyes in the DLL's mapping: %d samples (one a packet with eyes), left %.3f %.3f, right %.3f, no combined, %d ms old"
          % (samples, lx / lz if lz else 0, ly / lz if lz else 0, rx / rz if rz else 0, age))
finally:
    open(quit_file, "w").close()   # the stand-in's VREvent_Quit: the app closes as when SteamVR quits
    try:
        code = proc.wait(timeout=15)
        check(True, "the app closed when the stand-in for SteamVR quit (exit %d)" % code)
    except subprocess.TimeoutExpired:
        proc.kill()   # (only this process: the one this script started)
        check(False, "the app didn't close when the stand-in for SteamVR quit: killed")
    share.close()
print("RESULT: %d passed, %d failed" % (4 - failed, failed))
sys.exit(1 if failed else 0)
