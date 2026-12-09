"""
ASR replay: feed saved audio through vosk_server and print the result with per-word confidence.

Lets filter, grammar, model and threshold changes be compared on the same recordings without anyone speaking again.
Typical input: the files Communicator keeps when SaveAudio is on (16 kHz mono WAV, exactly what Vosk heard, with a
.json sidecar holding what was recognised live). 48 kHz / 8 kHz mono 16-bit WAVs are accepted too (resampled crudely
to 16 kHz - fine for comparisons, not bit-exact with mod_vosk).

Usage (Python 3, no extra packages):
    python -I asr_replay.py <file.wav|folder> [...] [--port 2700] [--extra "airlock|air lock"] [--no-grammar]
                            [--grammar-file C:\\inetpub\\SIPServer\\conf\\autoload_configs\\vosk.conf.xml]
                            [--min-confidence 0.75] [--csv results.csv]
Examples:
    python -I asr_replay.py D:\\asr-audio                     # every WAV in the folder, live server on 2700
    python -I asr_replay.py D:\\asr-audio --port 2701         # same files against a test server (other model)
The grammar is read from vosk.conf.xml like mod_vosk does; --extra adds words the way Communicator adds the alias
words (ExtraGrammarWords / <ConferenceAliases> phrases) for each live request.
"""
import argparse, array, csv, glob, json, os, re, socket, struct, sys, time, wave

DEFAULT_CONF = r"C:\inetpub\SIPServer\conf\autoload_configs\vosk.conf.xml"


def ws_frame(op, data):
    m = os.urandom(4)
    n = len(data)
    if n < 126:
        h = bytes([0x80 | op, 0x80 | n])
    elif n < 65536:
        h = bytes([0x80 | op, 0xFE]) + struct.pack(">H", n)
    else:
        h = bytes([0x80 | op, 0xFF]) + struct.pack(">Q", n)
    return h + m + bytes(b ^ m[i % 4] for i, b in enumerate(data))


def read_pcm16k(path):
    w = wave.open(path)
    if w.getsampwidth() != 2 or w.getnchannels() != 1:
        raise ValueError("need 16-bit mono WAV")
    rate, a = w.getframerate(), array.array("h", w.readframes(w.getnframes()))
    if rate == 16000:
        return a.tobytes(), len(a) / 16000.0
    if rate % 16000 == 0:
        s = rate // 16000
        a = array.array("h", [int(sum(a[i:i + s]) / s) for i in range(0, len(a) - s + 1, s)])
    elif 16000 % rate == 0:
        s = 16000 // rate
        a = array.array("h", [x for x in a for _ in range(s)])
    else:
        raise ValueError(f"unsupported sample rate {rate}")
    return a.tobytes(), len(a) / 16000.0


def grammar_from_conf(conf, extra):
    words = " ".join(re.search(r"<grammar><!\[CDATA\[(.*?)\]\]>", open(conf, encoding="utf-8").read(), re.S).group(1).split())
    words = words.rstrip(", ")
    for e in [x.strip().lower() for x in (extra or "").split("|") if x.strip()]:
        q = '"%s"' % e
        if q not in words:
            words += ", " + q
    return words


def recognise(pcm, port, grammar, min_conf):
    s = socket.create_connection(("127.0.0.1", port), timeout=15)
    s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
              b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n")
    if b"101" not in s.recv(4096):
        raise RuntimeError("WebSocket upgrade failed")
    cfg = {"sample_rate": 16000, "min_confidence": min_conf, "vad_mode": 3, "speech_complete_timeout": 1500}
    js = json.dumps({"config": cfg})
    if grammar is not None:
        js = js[:-2] + ',"grammar":[%s]}}' % grammar
    s.sendall(ws_frame(1, js.encode()))
    s.settimeout(0.02)
    buf = b""
    for i in range(0, len(pcm), 640):                       # 20 ms frames, as mod_vosk sends them
        s.sendall(ws_frame(2, pcm[i:i + 640]))
        try:
            buf += s.recv(65536)
        except socket.timeout:
            pass
    s.sendall(ws_frame(1, b'{"eof":1}'))
    s.settimeout(3)
    end = time.time() + 3
    while time.time() < end:
        try:
            d = s.recv(65536)
            if not d:
                break
            buf += d
        except socket.timeout:
            break
    try:
        s.sendall(ws_frame(8, b""))
    except OSError:
        pass
    s.close()
    finals = []
    while len(buf) >= 2:                                    # server frames are unmasked
        n, o = buf[1] & 0x7F, 2
        if n == 126:
            n, o = struct.unpack(">H", buf[2:4])[0], 4
        elif n == 127:
            n, o = struct.unpack(">Q", buf[2:10])[0], 10
        if len(buf) < o + n:
            break
        if buf[0] & 0x0F == 1:
            try:
                j = json.loads(buf[o:o + n].decode(errors="replace"))
                if "text" in j and j["text"]:
                    finals.append(j)
            except ValueError:
                pass
        buf = buf[o + n:]
    text = " ".join(f["text"] for f in finals)
    words = [w for f in finals for w in f.get("result", [])]
    return text, words


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="+")
    ap.add_argument("--port", type=int, default=2700)
    ap.add_argument("--grammar-file", default=DEFAULT_CONF)
    ap.add_argument("--extra", default="", help="extra grammar entries, '|' separated (e.g. the alias phrases)")
    ap.add_argument("--no-grammar", action="store_true", help="send no grammar (full vocabulary)")
    ap.add_argument("--min-confidence", type=float, default=0.75)
    ap.add_argument("--csv", help="also write the results to this CSV file")
    a = ap.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")

    files = []
    for p in a.inputs:
        files += sorted(glob.glob(os.path.join(p, "*.wav"))) if os.path.isdir(p) else [p]
    grammar = None if a.no_grammar else grammar_from_conf(a.grammar_file, a.extra)
    rows = []
    for f in files:
        live = ""
        side = os.path.splitext(f)[0] + ".json"
        if os.path.exists(side):
            try:
                live = json.load(open(side, encoding="utf-8")).get("text", "")
            except ValueError:
                pass
        try:
            pcm, dur = read_pcm16k(f)
            text, words = recognise(pcm, a.port, grammar, a.min_confidence)
        except Exception as e:
            print(f"{os.path.basename(f)}: ERROR {e}")
            continue
        confs = [w.get("conf", 0.0) for w in words]
        avg = sum(confs) / len(confs) if confs else 0.0
        detail = " ".join(f"{w.get('word')}({w.get('conf', 0):.2f})" for w in words)
        print(f"{os.path.basename(f)}  {dur:4.1f}s  avg={avg:.2f}  '{text}'" + (f"   [live: '{live}']" if live else ""))
        if detail:
            print(f"    {detail}")
        rows.append([os.path.basename(f), f"{dur:.2f}", text, f"{avg:.3f}", f"{min(confs):.3f}" if confs else "", detail, live])
    if a.csv:
        with open(a.csv, "w", newline="", encoding="utf-8") as fh:
            w = csv.writer(fh)
            w.writerow(["file", "seconds", "text", "avg_conf", "min_conf", "words", "live_text"])
            w.writerows(rows)
        print(f"wrote {a.csv}")


if __name__ == "__main__":
    main()
