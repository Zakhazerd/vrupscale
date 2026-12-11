#!/usr/bin/env python3
"""build.py <dump dir> [<out dir>]: the page text editor (an artifact) from vrupscale.exe --dump-ui.

    build/vrupscale.exe --settings <a test ini> --dump-ui <dump dir>
    python tools/gui_editor/build.py <dump dir>            # -> build/gui_editor

The dump holds every text the app's page draws (font, place, colour, the control it belongs to), every
control's tip, and per state of the page a picture of it without its words. This adds the message boxes,
read from the app's source (they are never on the page), the build it came from, the fonts and the
editor page (page.html), and writes the folder to publish: index.html, data.json, img/, fonts/.
"""
import datetime
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HERE = os.path.dirname(os.path.abspath(__file__))

LITERAL = re.compile(r'L?"((?:[^"\\]|\\.)*)"')


def unescape(s):
    def one(m):
        e = m.group(1)
        if e[0] in 'xu' and len(e) > 1:
            return chr(int(e[1:], 16))
        return {'n': '\n', 't': '\t', 'r': '\r', '0': '\0'}.get(e, e)
    return re.sub(r'\\(x[0-9a-fA-F]+|u[0-9a-fA-F]{4}|.)', one, s)


def calls(src, name):
    """(line, argument text) of every call of name in src."""
    out, i = [], 0
    while True:
        i = src.find(name + '(', i)
        if i < 0:
            return out
        j = k = i + len(name) + 1
        depth, quote = 1, None
        while depth and k < len(src):
            c = src[k]
            if quote:
                if c == '\\':
                    k += 2
                    continue
                if c == quote:
                    quote = None
            elif c in '"\'':
                quote = c
            elif c == '(':
                depth += 1
            elif c == ')':
                depth -= 1
            k += 1
        out.append((src.count('\n', 0, i) + 1, src[j:k - 1]))
        i = k


def split_args(s):
    parts, cur, depth, quote, i = [], '', 0, None, 0
    while i < len(s):
        c = s[i]
        if quote:
            cur += c
            if c == '\\':
                cur += s[i + 1]
                i += 2
                continue
            if c == quote:
                quote = None
        elif c == ',' and depth == 0:
            parts.append(cur.strip())
            cur = ''
        else:
            if c in '"\'':
                quote = c
            elif c in '([{':
                depth += 1
            elif c in ')]}':
                depth -= 1
            cur += c
        i += 1
    parts.append(cur.strip())
    return parts


def readable(expr):
    """A C++ string expression as text: its literals, and {what} for the parts the app fills in."""
    out, pos = [], 0
    for m in LITERAL.finditer(expr):
        rest = re.sub(r'\.c_str\(\)|std::wstring|[()+]', ' ', expr[pos:m.start()]).split()
        if rest:
            out.append('{' + ' '.join(rest) + '}')
        out.append(unescape(m.group(1)))
        pos = m.end()
    rest = re.sub(r'\.c_str\(\)|std::wstring|[()+]', ' ', expr[pos:]).split()
    if rest:
        out.append('{' + ' '.join(rest) + '}')
    return ''.join(out)


def messages():
    found = []
    app = os.path.join(ROOT, 'app')
    for name in sorted(os.listdir(app)):
        if not name.endswith('.cpp'):
            continue
        src = open(os.path.join(app, name), encoding='utf-8').read()
        for line, argtext in calls(src, 'MessageBoxW'):
            a = split_args(argtext)
            if len(a) < 4:
                continue
            flags = a[3]
            if not re.sub(r'\{[^}]*\}', '', readable(a[1])).strip():
                continue   # (all of it from elsewhere: nothing of its own to edit)
            found.append({
                'file': 'app/' + name, 'line': line, 'text': readable(a[1]), 'caption': readable(a[2]),
                'buttons': ['OK', 'Cancel'] if 'MB_OKCANCEL' in flags else ['Yes', 'No'] if 'MB_YESNO' in flags else ['OK'],
                'icon': 'question' if 'QUESTION' in flags else 'warning' if 'WARNING' in flags or 'EXCLAMATION' in flags
                        else 'error' if 'ERROR' in flags else 'info',
            })
    return found


def commit():
    try:
        h = subprocess.run(['git', '-C', ROOT, 'rev-parse', '--short', 'HEAD'], capture_output=True, text=True, check=True).stdout.strip()
        dirty = subprocess.run(['git', '-C', ROOT, 'status', '--porcelain', '--', 'app', 'src'], capture_output=True, text=True).stdout.strip()
        return h + (' with changes' if dirty else '')
    except (OSError, subprocess.CalledProcessError):
        return 'unknown'


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    dump = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, 'build', 'gui_editor')
    data = json.load(open(os.path.join(dump, 'ui.json'), encoding='utf-8'))
    data['messages'] = messages()
    data['commit'] = commit()
    data['built'] = datetime.date.today().isoformat()
    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(os.path.join(out, 'img'))
    os.makedirs(os.path.join(out, 'fonts'))
    for st in data['states']:
        shutil.copyfile(os.path.join(dump, st['key'] + '.png'), os.path.join(out, 'img', st['key'] + '.png'))
    for w in (400, 500, 700, 800):
        shutil.copyfile(os.path.join(ROOT, 'app', 'fonts', 'rubik-%d.ttf' % w), os.path.join(out, 'fonts', 'rubik-%d.ttf' % w))
    shutil.copyfile(os.path.join(ROOT, 'third_party', 'rubik', 'OFL.txt'), os.path.join(out, 'fonts', 'OFL.txt'))
    shutil.copyfile(os.path.join(HERE, 'page.html'), os.path.join(out, 'index.html'))
    with open(os.path.join(out, 'data.json'), 'w', encoding='utf-8', newline='\n') as f:
        json.dump(data, f, ensure_ascii=False, separators=(',', ':'))
    texts = sum(len(s['texts']) for s in data['states'])
    print('%s: %d states, %d texts drawn, %d message boxes, build %s' % (out, len(data['states']), texts, len(data['messages']), data['commit']))
    return 0


if __name__ == '__main__':
    sys.exit(main())
