#!/usr/bin/env python3
# tools/ab/speech_check.py --make <dir>: writes the sound file and the stand-in runtime's script for
# tools/ab/speech.sh. tools/ab/speech_check.py <dir> <key>: what that run left behind, against the script.
# Prints ok / FAIL lines and "RESULT: N passed, M failed"; exits 1 on a failure.
import json
import math
import os
import re
import struct
import sys
import wave

# ---- the test's sound (seconds): a tone, silence long enough for the app to stop listening, a tone again
TONE1, QUIET, TONE2, END = (0.5, 8.5), (8.5, 17.5), (17.5, 21.0), 26.0
# ---- what the stand-in "hears", by seconds of sound it has been sent. The app sends no sound while it is
# quiet (from 4 s into the silence until the second tone, less the 0.3 s it sends from before it), so the
# second tone's start (17.5) is at about 12.8 for the stand-in.
HELLO, JOINED, WELCOME, EXIT, KONNICHIWA = 'Hello, is anyone here?', 'I just joined.', 'Welcome.', 'The exit is behind you', 'こんにちは。'
SCRIPT = [
    {'at': 1.0, 'delta': 'Hello'}, {'at': 1.2, 'delta': ', is'}, {'at': 1.4, 'delta': ' anyone'}, {'at': 1.6, 'delta': ' here'}, {'at': 1.8, 'delta': '?'},
    {'at': 2.2, 'delta': ' I just'}, {'at': 2.5, 'delta': ' joined.'},
    {'at': 3.3, 'final': HELLO + ' ' + JOINED, 'speaker': 1},
    {'at': 4.5, 'delta': 'Welcome.'}, {'at': 4.8, 'delta': ' The exit'}, {'at': 5.1, 'delta': ' is behind you'},
    {'at': 6.0, 'final': WELCOME + ' ' + EXIT, 'speaker': 2},
    {'at': 7.0, 'delta': HELLO},   # said again: translated before, so DeepL is not asked again
    {'at': 7.8, 'final': HELLO, 'speaker': 1},
    {'at': 14.0, 'delta': KONNICHIWA[:-1]}, {'at': 14.3, 'delta': KONNICHIWA[-1]},
    {'at': 15.0, 'final': KONNICHIWA, 'speaker': 3},
]
COLOURS = {1: 0x6cc4ff, 2: 0xffc857, 3: 0x7be0a0}   # spcore.cpp: SpeakerColour


def make(d):
    rate = 16000
    samples = bytearray()
    for i in range(int(END * rate)):
        t = i / rate
        on = TONE1[0] <= t < TONE1[1] or TONE2[0] <= t < TONE2[1]
        samples += struct.pack('<h', int(3000 * math.sin(2 * math.pi * 300 * t)) if on else 0)
    with wave.open(os.path.join(d, 'sound.wav'), 'wb') as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(bytes(samples))
    json.dump(SCRIPT, open(os.path.join(d, 'script.json'), 'w', encoding='utf-8'), ensure_ascii=False)


if sys.argv[1] == '--make':
    make(sys.argv[2])
    sys.exit(0)

D, KEY = sys.argv[1], sys.argv[2]
passed = failed = 0
try:   # (a console that can't show Japanese shows "?" instead of stopping the check)
    sys.stdout.reconfigure(errors='replace')
except AttributeError:
    pass


def check(ok, what):
    global passed, failed
    if ok:
        passed += 1
    else:
        failed += 1
    print('  %s %s' % ('ok  ' if ok else 'FAIL', what))


def lines(name):
    p = os.path.join(D, name)
    return open(p, encoding='utf-8', errors='replace').read().splitlines() if os.path.exists(p) else []


def jsonl(name):
    out = []
    for l in lines(name):
        try:
            out.append(json.loads(l))
        except ValueError:
            pass
    return out


def clock(l):   # "HH:MM:SS.mmm ..." -> seconds
    m = re.match(r'(\d+):(\d+):(\d+)\.(\d+) ', l)
    return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + int(m.group(3)) + int(m.group(4)) / 1000.0 if m else None


# ---- the runtime's stand-in: who connected, with what settings, and the sound it got
srv = jsonl('speech_server.log')
connects = [e for e in srv if e.get('event') == 'connect']
check(len(connects) == 1 and connects[0].get('path') == '/v1/audio/transcriptions/realtime' and connects[0].get('auth') == 'Bearer test' and
      (connects[0].get('upgrade') or '').lower() == 'websocket',
      'the app connects once to the runtime\'s realtime socket, with its key (%s)' % [(c.get('path'), c.get('auth')) for c in connects])
updates = [e['message'] for e in srv if e.get('event') == 'text']
ses = updates[0].get('session', {}) if updates else {}
check(len(updates) == 1 and updates[0].get('type') == 'session.update' and ses.get('sample_rate') == 16000 and ses.get('language') == 'en-US' and
      ses.get('speaker_diarization') is True and ses.get('endpointing_ms') == 600 and ses.get('automatic_punctuation') is True,
      'it asks for 16 kHz sound, the language spoken, speakers told apart and a 0.6 s pause (%s)' % json.dumps(ses))
sound = [e for e in srv if e.get('event') in ('sound', 'closed')]
last = sound[-1] if sound else {}
quiet_len = QUIET[1] - QUIET[0]
# sent: everything but the silence from 4 s in, plus 0.3 s from before the second tone; then up to 4 s more
# of nothing after the second tone until it stops listening again (the app left before the file's end or not)
expect_lo, expect_hi = TONE2[1] - (quiet_len - 4) + 0.3 + 3.0, END - (quiet_len - 4) + 0.3 + 1.0
check(bool(sound) and expect_lo <= last.get('seconds', 0) <= expect_hi, 'the sound arrives, less the silence it doesn\'t listen to: %.1f s of the %.0f s played (%.1f to %.1f expected)'
      % (last.get('seconds', 0), END, expect_lo, expect_hi))
loud_len = TONE1[1] - TONE1[0] + TONE2[1] - TONE2[0]
check(bool(sound) and abs(last.get('loud', 0) - loud_len) < 0.5 and 2900 <= last.get('peak', 0) <= 3000,
      'none of the tone is lost: %.1f s of %.1f s, as loud as played (%s)' % (last.get('loud', 0), loud_len, last.get('peak')))
check(bool(sound) and last.get('largest', 0) == 1280 and last.get('smallest', 0) == 1280,
      'in messages of one length, 40 ms each: the runtime drops the connection over unequal ones (%s to %s bytes)' % (last.get('smallest'), last.get('largest')))
sent = [e for e in srv if e.get('event') == 'sent']
check(len(sent) == len(SCRIPT), 'the stand-in said all of its script (%d of %d events)' % (len(sent), len(SCRIPT)))

# ---- DeepL's stand-in: each sentence once, with what was said before it
deepl = [e for e in jsonl('deepl.log') if e.get('path') == '/v2/translate']
asked = [t for e in deepl for t in e['body'].get('text', [])]
check(sorted(asked) == sorted([HELLO, JOINED, WELCOME, EXIT, KONNICHIWA]), 'DeepL is asked for each sentence once, the one said twice too (%s)' % asked)
check(bool(deepl) and all(e.get('auth') == 'DeepL-Auth-Key ' + KEY for e in deepl) and all(e['body'].get('source_lang') == 'EN' and e['body'].get('target_lang') == 'JA' for e in deepl),
      'with the key and the languages of Translation')
ctx = {}
for e in deepl:
    for t in e['body'].get('text', []):
        ctx[t] = e['body'].get('context', '')
check('context' not in (deepl[0]['body'] if deepl else {'context': 1}) and ctx.get(JOINED) == HELLO and HELLO in ctx.get(WELCOME, '') and JOINED in ctx.get(WELCOME, ''),
      'what was said before a sentence goes along as its context (%s)' % json.dumps(ctx, ensure_ascii=False))

# ---- the app's own log: what it heard and showed, and when it stopped listening
log = lines('speech.log')
heard = [l for l in log if ' heard ' in l]
shown = [l for l in log if ' shown ' in l]
delays = [int(m.group(1)) for m in (re.search(r'(\d+) ms after it was heard', l) for l in shown) if m]
check(len(heard) == 6 and sum('translated before' in l for l in heard) == 1 and len(shown) == 5,
      'six sentences heard, five translated now and one taken from before (%d, %d)' % (len(heard), len(shown)))
check(bool(delays) and max(delays) < 1500, 'a translation shows within 1.5 s of its sentence (%s ms)' % delays)
quiet = [clock(l) for l in log if 'sound: quiet' in l]
again = [clock(l) for l in log if 'sound: listening again' in l]
connected = [clock(l) for l in log if 'runtime: connected' in l]
t0 = connected[0] if connected else None   # the sound starts about here
check(bool(quiet) and bool(again) and t0 is not None and abs(quiet[0] - t0 - (QUIET[0] + 4)) < 1.5 and abs(again[0] - t0 - TONE2[0]) < 1.0,
      'it stops listening 4 s into the silence and listens again with the sound (%s, %s)'
      % (['%.1f' % (q - t0) for q in quiet] if t0 else quiet, ['%.1f' % (a - t0) for a in again] if t0 else again))

# ---- SteamVR's stand-in: the caption bar
stub = lines('stub.log')
cap = [l for l in stub if ' captions' in l or 'key=zakhazerd.vrupscale.captions' in l]
check(sum('CreateOverlay key=zakhazerd.vrupscale.captions' in l for l in cap) == 1, 'the bar is one overlay of its own')
place = [re.search(r'TrackedDeviceRelative captions device (\d+) pos (\S+) (\S+) (\S+) right (\S+) (\S+) (\S+) up (\S+) (\S+) (\S+) back (\S+) (\S+) (\S+)', l) for l in cap]
place = [[float(v) for v in m.groups()] for m in place if m]
width = [float(m.group(1)) for m in (re.search(r'SetOverlayWidthInMeters captions (\S+)', l) for l in cap) if m]
ok = bool(place) and bool(width)
if ok:
    dev, x, y, z = place[0][0:4]
    back = place[0][10:13]
    down = math.degrees(math.atan2(-y, -z))
    # 16 degrees under straight ahead at 1.2 m, moved up along itself by half its height; facing the eyes
    ok = dev == 0 and abs(x) < 1e-3 and 9 < down < 16.5 and 1.1 < math.hypot(y, z) < 1.25 and abs(width[0] - 2 * 1.2 * math.tan(math.radians(20))) < 0.002 and \
        abs(back[1] - math.sin(math.radians(16))) < 0.002 and abs(back[2] - math.cos(math.radians(16))) < 0.002
check(ok, 'it follows the head: 40 degrees wide, low in the view, facing the eyes (%s, %s)' % (place[:1], width[:1]))
tex = [re.search(r'SetOverlayTexture captions (\d+)x(\d+) format (\d+)', l) for l in cap]
tex = [(int(m.group(1)), int(m.group(2)), int(m.group(3))) for m in tex if m]
check(len(tex) >= 6 and all(w == 960 and 40 < h < 1000 and f == 87 for w, h, f in tex), 'its pictures are 960 wide, under 1000 a side (%d pictures, heights %s)'
      % (len(tex), sorted(set(h for _, h, _ in tex))))
shows = [int(l.split(' ')[0]) for l in cap if 'ShowOverlay captions' in l]
hides = [int(l.split(' ')[0]) for l in cap if 'HideOverlay captions' in l]
check(len(shows) == 2 and len(hides) == 2 and shows[0] < hides[0] < shows[1] < hides[1] and 10000 < hides[0] - shows[0] < 14000 and 4000 < hides[1] - shows[1] < 8500,
      'it shows while something is said or read and hides after (%s ms shown)' % [h - s for s, h in zip(shows, hides)])


def picture(name):
    raw = open(os.path.join(D, 'pics', name), 'rb').read()
    off = struct.unpack_from('<I', raw, 10)[0]
    w, h = struct.unpack_from('<ii', raw, 18)
    h = abs(h)
    return w, h, struct.unpack_from('<%dI' % (w * h), raw, off)


pics = sorted(f for f in os.listdir(os.path.join(D, 'pics')) if f.startswith('captions_')) if os.path.isdir(os.path.join(D, 'pics')) else []
both = None
for name in pics:   # a picture with lines of both speakers of the first conversation
    w, h, px = picture(name)
    marks = {s: sum(1 for p in px if p == (0xff000000 | c)) for s, c in COLOURS.items()}
    if marks[1] > 40 and marks[2] > 40:
        both = (name, w, h, px, marks)
if both:
    name, w, h, px, marks = both
    white = sum(1 for p in px if p == 0xffffffff)
    corner = px[0] >> 24
    middle = px[(h // 2) * w + w - 6]
    check(white > 500 and corner == 0 and (middle >> 24) > 150 and (middle & 0xffffff) < 0x202020,
          'a picture with both speakers (%s, %dx%d): white text on a dark panel with clear corners, a mark in each one\'s colour (%d white, marks %s)'
          % (name, w, h, white, marks))
else:
    check(False, 'a picture shows both speakers, each with a mark in their colour (%d pictures)' % len(pics))
lastpic = picture(pics[-1]) if pics else None
check(bool(lastpic) and sum(1 for p in lastpic[2] if p == (0xff000000 | COLOURS[3])) > 40, 'the last picture has the third speaker\'s mark')

out = lines('out.txt')
check(any(l.strip() == 'app exit 0' for l in out), 'the app closes when SteamVR asks (%s)' % out[-1:])

print('RESULT: %d passed, %d failed' % (passed, failed))
sys.exit(1 if failed else 0)
