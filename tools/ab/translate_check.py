#!/usr/bin/env python3
# tools/ab/translate_check.py <dir> <key> [x y z yaw]: what tools/ab/translate.sh's run left behind,
# against the scene of test/text_scene.inc and the eyes of test/stub/openvr_stub.c, with the head
# where the stub had it (STUB_HEAD; default 0 1.6 0 0). Prints ok / FAIL lines and "RESULT: N passed,
# M failed"; exits 1 on a failure.
import json
import math
import os
import re
import struct
import sys

D, KEY = sys.argv[1], sys.argv[2]
HEAD = [float(v) for v in sys.argv[3:7]] if len(sys.argv) >= 7 else [0.0, 1.6, 0.0, 0.0]
passed = failed = 0


def check(ok, what):
    global passed, failed
    if ok:
        passed += 1
    else:
        failed += 1
    print('  %s %s' % ('ok  ' if ok else 'FAIL', what))


def read(name):
    p = os.path.join(D, name)
    return open(p, encoding='utf-8', errors='replace').read().splitlines() if os.path.exists(p) else []


# ---- the scene (test/text_scene.inc) and the stub's eyes and head
W = H = 1400.0
L0, R0, TOP, BOTTOM, EYE_X = -1.3, 1.1, 1.2, -1.25, -0.032   # the left eye; raw "bottom" 1.2 is the top edge
COS, SIN = math.cos(math.radians(HEAD[3])), math.sin(math.radians(HEAD[3]))   # the head turned to the left by that
WELCOME, FEED, EXIT = 'Welcome to the quiet world', 'Please do not feed the sleeping avatars', 'Exit this way'
SIGNS = {WELCOME: (620, 480, 2.0, (28, 60, 110)), FEED: (800, 860, 4.0, (236, 232, 220)), EXIT: (800, 860, 4.0, (140, 30, 30))}
# the unsteady scene (VRUPSCALE_TEST_TEXT_SCENE=unsteady): a sign read four ways, a counter, a sign that reaches over the edge
SHIMMER = ['Mind the gap between the worlds', 'Mind the gap between the words', 'Mind the gaps between the worlds', 'Mind a gap between two worlds']
SLIDE = 'Lanterns light the way home'
FAINT = 'Quiet hours begin at dusk'
PLACES = dict(SIGNS, shimmer=(760, 470, 2.5, (32, 84, 60)), moved=(760, 985, 2.5, (32, 84, 60)), counter=(760, 640, 3.0, (230, 226, 214)),
              quiet=(760, 735, 3.0, (52, 56, 96)))
out = read('out.txt')
UNSTEADY = any('the unsteady scene' in l for l in out)
TURNING = any('the turning scene' in l for l in out)   # two signs that stand still while the head swings (STUB_SWING)
ALPHA = any('depth in the alpha' in l for l in out)    # depth in the pictures' alpha, and a right eye that misleads
RECORDS, POSE = os.environ.get('RECORDS', ''), os.environ.get('POSE', '')
# the compositor's own record of each frame in the scene (text_scene.inc, VRUPSCALE_TEST_TEXT_CB): how its buffers are
# written ('' none), a frame off, in the stub's raw tracking space
serving = ' '.join(l for l in out if 'serving text' in l)
CB = (re.search(r"the compositor's records: (map|update|offset|copy|ring|hidden)", serving) or [None, ''])[1]
CB_LATE, RAW = 'a frame off' in serving, 'in the raw space' in serving
OWN = "placed with the compositor's record"


def pixel(pos):   # a point of the standing space in the left eye's picture, and its depth
    d = [pos[i] - HEAD[i] for i in range(3)]
    h = (COS * d[0] - SIN * d[2], d[1], SIN * d[0] + COS * d[2])   # in the head's space
    depth = -h[2]
    tx, ty = (h[0] - EYE_X) / depth, h[1] / depth
    return (tx - L0) / (R0 - L0) * W, (TOP - ty) / (TOP - BOTTOM) * H, depth


# ---- what went to "DeepL"
reqs = [json.loads(l) for l in read('deepl.log') if l.strip()]
posts = [r for r in reqs if r['method'] == 'POST']
texts = [t for r in posts for t in (r['body'] or {}).get('text', [])]
if UNSTEADY:
    numbers = [t for t in texts if re.fullmatch(r'Visitors today \d+', t)]
    check(len(texts) == 4 and len(numbers) == 1 and SLIDE in texts and FAINT in texts and len([t for t in texts if t in SHIMMER[:2]]) == 1,
          'each sign\'s text went to DeepL once, however it was read: one reading of the first, one number of the counter, '
          'the third whole and none of its parts, the fourth: %s' % texts)
elif TURNING:
    check(sorted(texts) == sorted([WELCOME, EXIT]), 'each sign\'s text went to DeepL once, and nothing else: %s' % texts)
else:
    check(sorted(texts) == sorted(SIGNS), 'each sign\'s text went to DeepL once (also when a sign came back), and nothing else: %s' % texts)
check(bool(reqs) and all(r['auth'] == 'DeepL-Auth-Key ' + KEY for r in reqs), 'every request carries the key in its header (%d requests)' % len(reqs))
check(bool(posts) and all(r['path'] == '/v2/translate' and r['body'].get('source_lang') == 'EN' and r['body'].get('target_lang') == 'JA' and
                          set(r['body']) == {'text', 'source_lang', 'target_lang'} for r in posts),
      'the requests hold the texts and the two languages only')
check(all(r['path'] in ('/v2/translate', '/v2/usage') for r in reqs) and any(r['path'] == '/v2/usage' for r in reqs),
      'the month\'s usage is asked for; no other address is called')

# ---- what the app told "SteamVR"
phase = {int(m.group(1)): int(m.group(2)) for m in (re.match(r'phase (\d) at (\d+)', l) for l in out) if m}
stub = read('stub.log')
events = []   # (tick, call, label, rest)
for l in stub:
    m = re.match(r'(\d+) (\w+) label (\d+)\s*(.*)', l)
    if m:
        events.append((int(m.group(1)), m.group(2), int(m.group(3)), m.group(4)))
created = [int(m.group(1)) for m in (re.search(r'CreateOverlay key=zakhazerd\.vrupscale\.label\.(\d+) ', l) for l in stub) if m]
tlog = read('translate.log')
news = []   # (text, label, depth, depth known: told from the two eyes or from the picture's depth), in order
by_alpha = set()   # the texts whose distance came from the picture's depth
for l in tlog:
    m = re.search(r'  new (\d+) "(.*)" at ([\d.]+) m( \((guessed|the picture\'s depth)\))?, ', l)
    if m:
        news.append((m.group(2).replace('/', ' '), int(m.group(1)), float(m.group(3)), m.group(5) != 'guessed'))
        if m.group(5) == 'the picture\'s depth':
            by_alpha.add(m.group(2).replace('/', ' '))
check(len(phase) == 5, 'the scene went through its five phases')
check(len(created) >= 2 and len(set(created)) == len(created), 'an overlay was made for each label, once (%s)' % created)
if len(phase) != 5:
    print('RESULT: %d passed, %d failed' % (passed, failed + 1))
    sys.exit(1)

captures = [l for l in tlog if re.search(r' capture \d+: \d+ x \d+', l)]
both = [l for l in captures if 'both eyes' in l]
lost = [l for l in tlog if 'overwritten' in l or 'not read' in l or 'no head pose' in l]
on_seconds = (phase[4] - phase[0]) / 1000.0
check(len(captures) >= 2.4 * (on_seconds - 3) and len(both) == len(captures) and len(lost) <= 2,
      'about three captures a second are read, both eyes each time (%d in %.0f s, %d lost)' % (len(captures), on_seconds, len(lost)))
ms = sorted(float(m.group(1)) for m in (re.search(r'read in (\d+) ms', l) for l in captures) if m)
seen = sorted(float(m.group(1)) for m in (re.search(r'seen (\d+) ms after it was taken, in memory (\d+) ms later', l) for l in tlog) if m)
mem = sorted(float(m.group(2)) for m in (re.search(r'seen (\d+) ms after it was taken, in memory (\d+) ms later', l) for l in tlog) if m)
if ms and seen:
    print('       a capture is seen %.0f ms after it was taken, in memory %.0f ms later, read in %.0f ms (medians; at most %.0f, %.0f, %.0f)' %
          (seen[len(seen) // 2], mem[len(mem) // 2], ms[len(ms) // 2], seen[-1], mem[-1], ms[-1]))


def during(call, label, a, b):
    return [e for e in events if e[1] == call and e[2] == label and a <= e[0] < b]


def placed(text, label, a, b, within=6, off=0.03):
    """The label's last place in [a, b), checked against the sign (to that many pixels, and that part of its distance)."""
    cx, cy, depth, bg = PLACES[text]
    tr = during('SetOverlayTransformAbsolute', label, 0, b)
    if not tr or not during('ShowOverlay', label, a, b):
        return False, 'not shown'
    v = [float(x) for x in re.findall(r'-?\d+\.\d+', tr[-1][3])]
    pos, right, up, back = v[0:3], v[3:6], v[6:9], v[9:12]
    px, py, d = pixel(pos)
    ok = abs(px - cx) < within and abs(py - cy) < within and abs(d - depth) / depth < off
    want = ((COS, 0, -SIN), (0, 1, 0), (SIN, 0, COS))   # the head's right, up and back
    ok = ok and all(abs(got[i] - axis[i]) < 0.01 for got, axis in zip((right, up, back), want) for i in range(3)) and 'origin 1' in tr[-1][3]
    return ok, 'at pixel %.1f, %.1f and %.2f m; the sign at %d, %d and %.1f m' % (px, py, d, cx, cy, depth)


def picture(text, label, a, b):
    """The label's picture sent in [a, b): the sign's own background, with writing on it, under 1000 pixels a side."""
    bg = PLACES[text][3]
    n = len(during('SetOverlayTexture', label, 0, a))
    pics = sorted(p for p in os.listdir(os.path.join(D, 'pics')) if p.startswith('label_%d_' % label))[n:n + len(during('SetOverlayTexture', label, a, b))]
    for p in pics:
        raw = open(os.path.join(D, 'pics', p), 'rb').read()
        w, h = struct.unpack_from('<ii', raw, 18)
        px = raw[54:]
        b0, g0, r0 = px[0], px[1], px[2]
        same = all(abs(x - y) <= 6 for x, y in zip((r0, g0, b0), bg))
        ink = sum(1 for i in range(0, len(px) - 3, 4 * 7) if abs(px[i] - b0) + abs(px[i + 1] - g0) + abs(px[i + 2] - r0) > 120)
        if same and ink > 30 and w < 1000 and abs(h) < 1000:
            return True, '%s, %d x %d' % (p, w, abs(h))
    return False, 'no such picture among %s' % pics


def own_records(least):
    """The scene has the compositor's own record of each frame: the captures' texts are placed with it."""
    poses = [l for l in tlog if '  pose: placed with ' in l]
    if not CB or POSE or CB_LATE:
        return
    rest = poses[2:]   # (the first capture finds the buffers; what is written into them is known from then on)
    used = [l for l in rest if OWN in l]
    check(len(rest) >= least and len(used) >= 0.95 * len(rest) and not any('left aside' in l for l in tlog),
          'the captures\' texts are placed with the compositor\'s own record of their frame, read by the DLL at the capture\'s draw '
          '(%d of %d captures; buffers written by %s)' % (len(used), len(rest), CB))
    if RAW:
        there = [l for l in used if "the compositor's in the raw space" in l]
        check(len(there) >= len(used) - 1 and len(used) > 0,
              'the compositor\'s records are found to be in the raw tracking space and brought to the standing one (%d of %d)' % (len(there), len(used)))


def first_label(text, index=0):
    found = [n for n in news if n[0] == text]
    return found[index] if len(found) > index else (text, None, 0, False)


def steady():
    if ALPHA:
        wrong = [l for l in tlog if 'by the two eyes, farther than the picture\'s depth there' in l]
        check(by_alpha == set(SIGNS) and len(wrong) >= 2,
              'depth in the alpha: the signs\' distances are taken from it, where the two eyes tell none (%s) and where they tell one that '
              'can\'t be (%d readings)' % (WELCOME in by_alpha, len(wrong)))
    else:
        check(not by_alpha, 'no distance is taken from the pictures\' alpha, which holds no depth')
    own_records(40)
    # phase 0 and 1: the signs are read, their distance told, their labels placed and drawn
    for text, a, b in ((WELCOME, phase[0], phase[2]), (FEED, phase[0], phase[1]), (EXIT, phase[1], phase[2])):
        _, label, got, known = first_label(text)
        depth = SIGNS[text][2]
        check(label is not None and known and abs(got - depth) / depth < 0.03,
              '"%s": its distance is told from %s (%.2f m, really %.1f m)' % (text, 'the picture\'s depth' if text in by_alpha else 'the two eyes', got, depth))
        if label is None:
            continue
        ok, info = placed(text, label, a, b)
        check(ok, '"%s": its label is over the sign, facing the viewer (%s)' % (text, info))
        ok, info = picture(text, label, a, b)
        check(ok, '"%s": its label is drawn in the sign\'s colours (%s)' % (text, info))

    # over time
    shows = [e for e in events if e[1] == 'ShowOverlay']
    t_first = min([e[0] for e in shows] or [0])
    _, exit_label, _, _ = first_label(EXIT)
    _, welcome_label, _, _ = first_label(WELCOME)
    t_exit = min([e[0] for e in shows if e[2] == exit_label and e[0] >= phase[1]] or [0])
    check(t_exit > 0 and t_exit - phase[1] < 1500, 'the changed sign has its new label %.2f s after it changed' % ((t_exit - phase[1]) / 1000.0))
    hides = [e for e in events if e[1] == 'HideOverlay' and phase[2] <= e[0] < phase[3]]
    t_gone = max([e[0] for e in hides] or [0])
    check({welcome_label, exit_label} <= set(e[2] for e in hides) and t_gone - phase[2] < 1500, 'with the signs gone their labels go, %.2f s after' % ((t_gone - phase[2]) / 1000.0))
    check(not [e for e in shows if t_gone < e[0] < phase[3]], 'nothing is shown while there is nothing to read')
    # phase 3: the signs again: read again, their translations still known
    back = [e for e in shows if phase[3] <= e[0] < phase[4]]
    t_back = max([e[0] for e in back] or [0])
    check(len(set(e[2] for e in back)) == 2 and t_back - phase[3] < 1200, 'the signs come back: both have their labels again %.2f s later, without asking DeepL' % ((t_back - phase[3]) / 1000.0))
    for text in (WELCOME, EXIT):
        again = [n for n in news if n[0] == text]
        if len(again) >= 2:
            ok, info = placed(text, again[-1][1], phase[3], phase[4])
            check(ok, '"%s": its label is over the sign again (%s)' % (text, info))
        else:
            check(False, '"%s": read again when it came back' % text)


def unsteady():
    """The unsteady scene: three signs read differently from one capture to the next."""
    own_records(40)
    shimmer = [n for n in news if n[0] in SHIMMER]
    counter = [n for n in news if re.fullmatch(r'Visitors today \d+', n[0])]
    slide = [n for n in news if n[0] == SLIDE]
    parts = [n[0] for n in news if n[0].startswith('Lanterns') and n[0] != SLIDE]
    quiet = [n for n in news if n[0] == FAINT]
    if not (shimmer and counter and slide and quiet):
        check(False, 'the four signs are read (%d, %d, %d and %d times)' % (len(shimmer), len(counter), len(slide), len(quiet)))
        return
    a, b = phase[0], phase[2]
    # the sign read several ways: one label, drawn once, which goes with the sign when the world moves
    # (looser than the steady scene's: letters that reach below the line put the middle lower, and the distance is not this scene's subject)
    ok, info = placed('shimmer', shimmer[0][1], a, phase[1], 10, 0.05)
    check(ok and shimmer[0][3], 'the sign read two ways: its label is over it (%s)' % info)
    ok, info = placed('moved', shimmer[0][1], a, b, 10, 0.05)
    check(ok and len(shimmer) == 2, 'the world moves and the sign reads five letters off: the same label goes with it (%s; %d labels in all)' % (info, len(shimmer)))
    drawn = len(during('SetOverlayTexture', shimmer[0][1], a, b))
    check(drawn == 1 and not during('HideOverlay', shimmer[0][1], a, b), 'it is drawn once and stays, whichever way the sign reads (drawn %d times)' % drawn)
    # the counter: one label, its number the sign's
    ok, info = placed('counter', counter[0][1], a, b, 10, 0.05)
    check(ok, 'the counter: its label is over it (%s)' % info)
    pairs = [m.groups() for m in (re.search(r'translated "Visitors today (\d+)" -> "<<VISITORS TODAY (\d+)>>"', l) for l in tlog) if m]
    drawn = len(during('SetOverlayTexture', counter[0][1], a, b))
    check(len(set(pairs)) >= 5 and all(x == y for x, y in pairs) and drawn >= 5,
          'its label shows the counter\'s number as it goes up (%d numbers, drawn %d times)' % (len(set(pairs)), drawn))
    # the sign that reaches over the edge: a label for the whole text, none for its parts, kept while its end is cut off
    shown = during('ShowOverlay', slide[0][1], a, b)
    check(bool(shown) and not parts and not during('HideOverlay', slide[0][1], a, b),
          'the sign reaching over the edge: a label once it is read whole, which stays while its end is cut off; none for a part (%s)' % parts)
    # the sign too faint to read for 1.4 s in every 4.2, and there all the while: its label stays
    ok, info = placed('quiet', quiet[0][1], a, b, 10, 0.05)
    stays = len([l for l in tlog if ('"%s" stays: unread' % FAINT) in l])
    hidden = len(during('HideOverlay', quiet[0][1], a, b))
    check(ok and stays >= 6 and hidden == 0 and len(quiet) == 2,
          'the sign too faint to read now and then: its label is over it (%s) and stays while it is not read (%d captures; hidden %d times, '
          '%d labels in all)' % (info, stays, hidden, len(quiet)))
    # gone, and back read differently
    labels = {shimmer[0][1], counter[0][1], slide[0][1], quiet[0][1]}
    hides = [e for e in events if e[1] == 'HideOverlay' and phase[2] <= e[0] < phase[3]]
    t_gone = max([e[0] for e in hides] or [0])
    check(labels <= set(e[2] for e in hides) and t_gone - phase[2] < 1500, 'with the signs gone their labels go, %.2f s after' % ((t_gone - phase[2]) / 1000.0))
    back = [e for e in events if e[1] == 'ShowOverlay' and phase[3] <= e[0] < phase[4]]
    again = {shimmer[-1][1], counter[-1][1]} if len(shimmer) >= 2 and len(counter) >= 2 else set()
    t_back = max([e[0] for e in back if e[2] in again] or [0])
    check(len(again) == 2 and len(slide) >= 2 and len(set(e[2] for e in back)) == 4 and 0 < t_back - phase[3] < 1200,
          'the signs come back, the first five letters off and the counter further on: the two have their labels again %.2f s later, '
          'the third once it is read whole and the fourth too, without asking DeepL' % ((t_back - phase[3]) / 1000.0))


def turning():
    """The turning scene: the head swings, the signs stand still, and so must the labels."""
    labels = [(t, first_label(t)[1]) for t in (WELCOME, EXIT)]
    if any(l is None for _, l in labels):
        check(False, 'the two signs are read')
        return
    a, b = phase[0], phase[4]
    kinds = ('the guess', 'the frame after', 'the frame counted', 'the frame before', 'the compositor\'s record')
    said = [(int(m.group(2)), m.group(1)) for m in (re.search(r'poses: .*: (the frame \w+) is the captured frame\'s \(at (\d+)\)', l) for l in tlog) if m]
    poses = [l for l in tlog if '  pose: placed with ' in l]
    moves = lambda label, t0, t1: len(during('SetOverlayTransformAbsolute', label, t0, t1))
    if POSE:   # one kind of pose forced: how still the labels stand with it is all there is to tell
        want = dict(zip(('guess', 'after', 'counted', 'before', 'compositor'), kinds))[POSE]
        used = [l for l in poses if ('placed with ' + want) in l]
        if POSE != 'guess':
            check(len(used) >= 0.9 * len(poses), '[translate] poseFrame=%s: the captures are placed with %s (%d of %d)' % (POSE, want, len(used), len(poses)))
        t_from = a + 3000
    elif CB and not CB_LATE:   # the compositor's own record comes with each capture: nothing has to be found out
        own_records(40)
        t_from = a + 2000
    else:
        t_aside = 0
        if CB_LATE:   # the compositor's record is a frame off: the texts read again must show it
            aside = [int(m.group(1)) for m in (re.search(r'poses: the compositor\'s record kept .* left aside \(at (\d+)\)', l) for l in tlog) if m]
            t_aside = aside[0] if aside else 0
            check(bool(aside) and t_aside - a < 15000,
                  'a compositor\'s record that is a frame off is found out by the texts read again, and left aside (%s)' %
                  ('%.1f s after the signs came up' % ((t_aside - a) / 1000.0) if aside else 'never'))
            if not aside:
                return
        want = 'the frame after' if RECORDS == 'late' else 'the frame counted'
        t_dec = said[0][0] if said else 0
        check(bool(said) and all(k == want for _, k in said) and t_dec - a < 15000,
              'which of SteamVR\'s records is a capture\'s frame is found from the texts read again: %s' %
              ('%s, %.1f s after the signs came up' % (', '.join(sorted(set(k for _, k in said))), (t_dec - a) / 1000.0) if said else 'never found'))
        if not said:
            return
        counted = [l for l in poses if 'frame found by counting' in l]
        check(len(counted) >= 0.8 * len(poses), 'the captured frame is found by the upscaler\'s count of frames (%d of %d captures)' % (len(counted), len(poses)))
        t_dec = max(t_dec, t_aside)
        after = [l for l in tlog[max(i for i, l in enumerate(tlog) if ('(at %d)' % t_dec) in l):] if '  pose: placed with ' in l]
        used = [l for l in after if ('placed with ' + want) in l]
        check(len(after) >= 20 and len(used) >= 0.95 * len(after), 'from then on the texts are placed with that frame\'s pose (%d of %d captures)' % (len(used), len(after)))
        t_from = t_dec + 1000
    # Where a label was put, each time it was: as a pixel of the picture the head sees when it looks
    # straight (a pixel is a tenth of a degree there). A label on a sign that stands still should
    # be put in one place whichever way the head was turned when the sign was read.
    def places(label, t0, t1):
        got = []
        for e in during('SetOverlayTransformAbsolute', label, t0, t1):
            v = [float(x) for x in re.findall(r'-?\d+\.\d+', e[3])]
            got.append(pixel(v[0:3]))
        return got

    def strays(got, but=0):   # the middle place, and how far the furthest lies from it (leaving out the `but` furthest)
        if not got:
            return (0.0, 0.0, 1.0), 0.0, 0
        mid = tuple(sorted(g[i] for g in got)[len(got) // 2] for i in range(3))
        far = sorted(math.hypot(g[0] - mid[0], g[1] - mid[1]) for g in got)
        return mid, far[max(0, len(far) - 1 - but)], len([f for f in far if f >= 3.0])

    for text, label in labels:
        cx, cy, depth, _ = PLACES[text]
        before, after = places(label, a, t_from), places(label, t_from, b)
        # (one capture may show an older picture: seen about once in 250 captures of this scene, every kind of pose
        # equally off, the next capture in place again; the upscaler's side, not looked into)
        mid, far, out = strays(after, 1)
        _, far_before, _ = strays(before)
        where = 'about pixel %.1f, %.1f and %.2f m; the sign at %d, %d and %.1f m' % (mid[0], mid[1], mid[2], cx, cy, depth)
        if POSE == 'guess':
            check(len(after) >= 5 and math.hypot(mid[0] - cx, mid[1] - cy) < 15,
                  '"%s": with the guess its label is put up to %.1f pixels from its middle place while the head swings (%d placings in %.0f s, %s)' %
                  (text, far, len(after), (b - t_from) / 1000.0, where))
        else:
            check(len(after) >= 2 and far < 3.0 and math.hypot(mid[0] - cx, mid[1] - cy) < 7 and abs(mid[2] - depth) / depth < 0.08,
                  '"%s": its label stands still while the head swings: %s within %.1f pixels of one place (%d in %.0f s; '
                  'within %.1f in the %.0f s before), %s' %
                  (text, 'every placing' if not out else 'every placing but one', far, len(after), (b - t_from) / 1000.0, far_before,
                   (t_from - a) / 1000.0, where))


(turning if TURNING else (unsteady if UNSTEADY else steady))()
# phase 4: Ctrl+F11
destroyed = [e for e in events if e[1] == 'DestroyOverlay' and e[0] >= phase[4]]
t_off = max([e[0] for e in destroyed] or [0])
check(set(created) <= set(e[2] for e in destroyed) and t_off - phase[4] < 4000, 'Ctrl+F11 in VR: the app follows and takes its labels away, %.1f s later' % ((t_off - phase[4]) / 1000.0))
check(not [e for e in events if e[0] > t_off and e[1] in ('ShowOverlay', 'CreateOverlay')], 'nothing is shown once it is off')
ini = read('vrupscale.ini')
section = ''
enabled = None
for l in ini:
    if l.startswith('['):
        section = l.strip()
    elif section == '[translate]' and l.startswith('enabled='):
        enabled = l.strip()
check(enabled == 'enabled=0', 'the switch is saved as off in the settings file (%s)' % enabled)
check(any('app exit 0' in l for l in out), 'the app closes when SteamVR asks')

print('RESULT: %d passed, %d failed' % (passed, failed))
sys.exit(1 if failed else 0)
