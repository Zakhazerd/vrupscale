#!/usr/bin/env python3
# A stand-in for the speech runtime's realtime socket (NVIDIA's nemo-speech serve) on this computer, for the
# end-to-end test of the app's captions for speech (tools/ab/speech.sh; the app is pointed at it with
# VRUPSCALE_SPEECH_URL=ws://127.0.0.1:<port>, and starts no runtime of its own then).
#   fake_speech.py <port> <log file> <script.json>
# It speaks that socket's protocol: "session.created" on connecting, "session.updated" for a "session.update",
# and for the 16-bit sound it is sent, the script's events once that much sound has arrived. The script is a
# list of {"at": seconds of sound, "delta": "text"} and {"at": ..., "final": "text", "speaker": n or [n per word]}.
# Words are the final's space-separated words, or its characters where it has no spaces (as the runtime does
# for Japanese). Every connection, session.update, second of sound and event sent is a JSON line in the log.
import base64
import hashlib
import json
import socket
import struct
import sys
import time

PORT, LOG, SCRIPT = int(sys.argv[1]), sys.argv[2], json.load(open(sys.argv[3], encoding='utf-8'))
T0 = time.time()


def log(**kw):
    kw['t'] = round(time.time() - T0, 3)
    with open(LOG, 'a', encoding='utf-8') as f:
        f.write(json.dumps(kw, ensure_ascii=False) + '\n')


def read_exact(conn, n):
    data = b''
    while len(data) < n:
        part = conn.recv(n - len(data))
        if not part:
            raise ConnectionError('closed')
        data += part
    return data


def read_frame(conn):
    b0, b1 = read_exact(conn, 2)
    n = b1 & 127
    if n == 126:
        n = struct.unpack('>H', read_exact(conn, 2))[0]
    elif n == 127:
        n = struct.unpack('>Q', read_exact(conn, 8))[0]
    mask = read_exact(conn, 4) if b1 & 128 else None
    data = bytearray(read_exact(conn, n))
    if mask:
        for i in range(n):
            data[i] ^= mask[i & 3]
    return b0 & 15, bool(b0 & 128), bytes(data)


def send_frame(conn, opcode, data):
    head = bytes([0x80 | opcode])
    if len(data) < 126:
        head += bytes([len(data)])
    elif len(data) < 65536:
        head += bytes([126]) + struct.pack('>H', len(data))
    else:
        head += bytes([127]) + struct.pack('>Q', len(data))
    conn.sendall(head + data)


def is_letter(c):
    return c.isalnum()


def words_of(text, speaker):
    if ' ' in text.strip():
        words = text.split()
    else:
        words = [c for c in text if is_letter(c)]
    out = []
    for i, w in enumerate(words):
        s = speaker[min(i, len(speaker) - 1)] if isinstance(speaker, list) else speaker
        out.append({'word': w, 'start': 0.0, 'end': 0.0, 'confidence': 1, 'speaker': s})
    return out


def serve(conn):
    request = b''
    while b'\r\n\r\n' not in request:
        part = conn.recv(4096)
        if not part:
            return
        request += part
    lines = request.decode('latin-1').split('\r\n')
    headers = {k.strip().lower(): v.strip() for k, v in (l.split(':', 1) for l in lines[1:] if ':' in l)}
    path = lines[0].split(' ')[1] if ' ' in lines[0] else ''
    log(event='connect', path=path, auth=headers.get('authorization'), upgrade=headers.get('upgrade'))
    if 'sec-websocket-key' not in headers:   # (a plain request, such as /ready)
        conn.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}')
        return
    accept = base64.b64encode(hashlib.sha1((headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest())
    conn.sendall(b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ' + accept + b'\r\n\r\n')

    def event(obj):
        send_frame(conn, 1, json.dumps(obj, ensure_ascii=False).encode('utf-8'))

    event({'type': 'session.created', 'session': {'input_audio_format': 'pcm16', 'model': 'stand-in', 'sample_rate': 16000}})
    rate, samples, peak, loud, logged, largest, smallest, at = 16000, 0, 0, 0, 0, 0, 0, 0
    pending, pending_op = b'', 2
    try:
        while True:
            op, fin, data = read_frame(conn)
            if op == 8:
                break
            if op == 9:
                send_frame(conn, 10, data)
                continue
            if op == 0:   # the next part of a message sent in parts
                data, op = pending + data, pending_op
            if not fin:
                pending, pending_op = data, op
                continue
            pending = b''
            if op == 1:
                msg = json.loads(data.decode('utf-8'))
                log(event='text', message=msg)
                if msg.get('type') == 'session.update':
                    rate = msg.get('session', {}).get('sample_rate', rate)
                    event({'type': 'session.updated', 'session': msg.get('session', {})})
                continue
            # sound: 16-bit samples
            largest = max(largest, len(data))
            smallest = min(smallest or len(data), len(data))
            n = len(data) // 2
            values = struct.unpack('<%dh' % n, data[:n * 2])
            p = max((abs(v) for v in values), default=0)
            peak = max(peak, p)
            samples += n
            loud += n if p >= 60 else 0
            heard = samples / rate
            if int(heard) > logged:
                logged = int(heard)
                log(event='sound', seconds=round(heard, 3), loud=round(loud / rate, 3), peak=peak, largest=largest, smallest=smallest)
            while at < len(SCRIPT) and SCRIPT[at]['at'] <= heard:
                s = SCRIPT[at]
                at += 1
                if 'delta' in s:
                    event({'type': 'conversation.item.input_audio_transcription.delta', 'delta': s['delta'], 'audio_processed': heard})
                else:
                    event({'type': 'conversation.item.input_audio_transcription.completed', 'transcript': s['final'], 'audio_processed': heard,
                           'words': words_of(s['final'], s.get('speaker', 0))})
                log(event='sent', at=round(heard, 3), script=s)
    except (ConnectionError, OSError):
        pass
    log(event='closed', seconds=round(samples / rate, 3), loud=round(loud / rate, 3), peak=peak, largest=largest, smallest=smallest, sent=at)


server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
server.bind(('127.0.0.1', PORT))
server.listen(4)
log(event='listening', port=PORT)
while True:
    c, _ = server.accept()
    try:
        serve(c)
    finally:
        c.close()
