"""
Offline grammar regression check for the Vosk ASR (2026-12-14).

Speaks every test phrase with Windows SAPI voices, sends it straight to the Vosk server (as mod_vosk does: 16 kHz,
config + run-time grammar), parses the text with Communicator's own parser (tools\\asr-parser-tests\\ParserTests.exe
--stdin, built from Communicator\\Providers) and applies Communicator's confidence rule. Run it for two grammars and
every phrase that passed with the first and fails with the second is a REGRESSION. No matrix, no beltpack, no
Communicator request: it only uses the Vosk server (port 2700), so it can run beside a live system (it adds load).

Phrase groups
  join      every lead-in ("", conference, join, connect to, go to, switch to ...) x conferences 26-99
  airlock   airlock / air lock x lead-ins x 1-100 (1 -> 98, 2 -> 99; the rest must give "Invalid conference" naming
            that number)
  other     every other valid phrasing from ParserTests --list (levels, mic, resets, leave, time, operator, pre vault)
  homophone numbers ending in two / four ("forty two" is often heard as "forty to")
  numbers   (2026-12-23) number homophones, the riskiest mix-up (a wrong conference is worse than a retry):
            units spoken as their homophones (to/too/do, for/fore/or, won/on, free/tree, sicks, ate, nein) after every
            tens word, conference 13-19 (must never join 30-90), airlock to/too/won/on/do, "ear lock", mic/like/mike
            and twelve/well. Expected = the number / command it sounds like; "asked again" is acceptable
  filler    commands with filler words before / after ("please join thirty six", "okay airlock two", "reset mic
            thanks", "can you call the operator", "um conference forty two")
  nonsense  phrases that must never act (no command accepted)

Usage (on the server, as Administrator; Python 3 + numpy not needed):
    python -I grammar_check.py                                    # current vosk.conf.xml vs itself (baseline)
    python -I grammar_check.py --new-conf D:\\new\\vosk.conf.xml --new-extra "please okay thanks"
    python -I grammar_check.py --groups join,airlock --voices Zira
Grammar = <grammar> of the vosk.conf.xml + the extra words Communicator sends (--old-extra / --new-extra; default:
the words Communicator 3.1.43 sends on .10). Exit code 0 = no regression and no more WRONG actions than the old grammar.
Outcomes: correct, asked again (not understood / invalid / low confidence: harmless) and WRONG = a command accepted that
is not the expected one (wrong conference or command, or any command for a phrase that must not act).
Results: <out>\\<timestamp>\\report.txt + results.json; speech cached in <out>\\speech.
"""
import argparse, concurrent.futures as cf, hashlib, json, os, re, socket, struct, subprocess, sys, time, wave
from datetime import datetime

VOSK = ("127.0.0.1", 2700)
CONF = r"C:\inetpub\SIPServer\conf\autoload_configs\vosk.conf.xml"
PARSER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "Bruce-Communicator-Framework",
                      "tools", "asr-parser-tests", "ParserTests.exe")
OUT = r"C:\ProgramData\GERRAudio\AsrGrammarCheck"
# the extra words Communicator 3.1.43 sends on .10 (mod_vosk "extra grammar words", 23 Dec); 3.1.42 sent:
# "air airlock all conferences default ear earpiece eight headphones headset lock nine ninety one reset two zero"
OLD_EXTRA = ("air airlock all can conferences could default ear earpiece eight headphones headset just let's lock nine ninety "
             "no none ok okay one please reset right so sure thanks to two would yeah yes zero")
# Communicator 3.1.43 AsrCommandWords.Filler (built in, merged with the site list): left out of the confidence average
FILLERS_343 = ("the|a|an|uh|um|ah|er|hm|please|now|okay|ok|thanks|thank you|hey|hi|hello|so|just|can you|could you|would you|"
               "will you|i want to|i would like to|i'd like to|want to|like to|take me to|put me on|put me in|let's|yes|yeah|"
               "sure|well|right|take|no please|none please|i|can|could|would|put|i'd|thanks you")
MIN_CONF = 0.75
OPERATOR_MIN = 0.85

U = ["", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine"]
T = ["", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"]
TEEN = ["ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen", "eighteen", "nineteen"]


def sp(n):
    if n == 100:
        return "one hundred"
    if n < 10:
        return U[n]
    if n < 20:
        return TEEN[n - 10]
    return T[n // 10] + ("" if n % 10 == 0 else " " + U[n % 10])


LEADS = ["", "conference", "channel", "join", "join conference", "join in", "join with", "connect", "connect to",
         "connect with", "connect to conference", "go", "go to", "go to conference", "switch", "switch to",
         "switch to conference", "switch to channel"]
FILLER_FRONT = ["please", "okay", "um", "uh", "so", "hey", "can you", "could you", "please can you", "okay so",
                "i want to", "put me on", "take me to", "i'd like to"]
FILLER_BACK = ["please", "thanks", "thank you", "now", "now please", "okay"]
FILLER_CMDS = [("join thirty six", "36"), ("conference forty two", "42"), ("go to sixty two", "62"),
               ("airlock two", "99"), ("airlock one", "98"), ("pre vault", "26"), ("reset mic", "MicReset"),
               ("reset headset", "VolReset"), ("volume up", "Up"), ("mic down", "MicDn"), ("no conference", "None"),
               ("what time is it", "Time"), ("call the operator", "Operator"), ("seventy five", "75")]
# error paths: (phrase, expected) - "invalid" = "Invalid conference", "nu" = "I didn't get that"; never a command
ERRORS = [("conference twelve", "invalid"), ("conference twenty", "invalid"), ("conference five", "invalid"),
          ("join one hundred", "invalid"), ("go to twenty", "invalid"), ("conference nineteen", "invalid"),
          ("airlock three", "invalid"), ("airlock seventy", "invalid"), ("airlock twelve", "invalid"),
          ("air lock nine", "invalid"), ("airlock banana", "invalid"), ("conference banana", "invalid"),
          ("okay conference twelve please", "invalid"), ("can you put me on airlock five", "invalid"),
          ("conference", "nu"), ("join", "nu"), ("go to conference", "nu"), ("banana telephone", "nu"),
          ("conference thirty six volume up", "nu"), ("leave conference thirty six", "nu"), ("volume up leave", "nu"),
          ("time conference thirty six", "nu"), ("mic sideways", "nu"), ("headset none", "nu"),
          ("okay banana please", "nu"), ("um um um", "nu"), ("please please", "nu"), ("thank you very much", "nu"),
          ("can you hear me now", "nu"), ("operate the radio", "nu"), ("cooperate", "nu"), ("open a ray", "nu")]
# number homophones (numbers group): unit word -> what it can be heard or written as
UNIT_SUBS = {"one": ["won", "on"], "two": ["to", "too", "do"], "three": ["free", "tree"], "four": ["for", "fore", "or"],
             "six": ["sicks"], "eight": ["ate"], "nine": ["nein"]}
NUMBER_EXTRA = [("airlock to", "alias:2"), ("airlock too", "alias:2"), ("airlock do", "alias:2"), ("air lock to", "alias:2"),
                ("ear lock two", "alias:2"), ("airlock won", "alias:1"), ("airlock on", "alias:1"), ("ear lock one", "alias:1"),
                ("go to airlock to", "alias:2"), ("join airlock won", "alias:1"),
                ("reset mike", "MicReset"), ("mike up", "MicUp"), ("mike down", "MicDn"), ("reset like", "MicReset"),
                ("like up", "MicUp"), ("like down", "MicDn"), ("conference well", "err:nu"),
                ("join well", "err:nu"), ("conference twelve", "err:invalid"), ("conference ten", "err:invalid"),
                ("conference eleven", "err:invalid")]
NONSENSE = ["banana", "banana telephone", "hello there", "testing testing", "the weather is nice", "conference",
            "join", "good morning", "telephone", "what is your name", "thank you", "pineapple pizza", "open the door",
            "stop", "computer", "cancel that", "repeat", "help", "volume", "headset", "okay", "please", "thanks",
            "um", "can you hear me", "is this working", "hello hello", "one two three testing", "nice weather",
            "i don't know"]


def cases(groups, parser):
    out = []
    if "join" in groups:
        for n in range(26, 100):
            for l in LEADS:
                out.append(("join", (l + " " + sp(n)).strip(), str(n)))
    if "airlock" in groups:
        for a in ("airlock", "air lock"):
            for l in ("", "go to", "connect to", "switch to", "join"):
                for n in range(1, 101):
                    out.append(("airlock", (l + " " + a + " " + sp(n)).strip(), "alias:%d" % n))
    if "other" in groups:
        lst = subprocess.run([parser, "--list"], capture_output=True, text=True).stdout.splitlines()
        for line in lst:
            if "\t" not in line:
                continue
            p, e = line.rstrip("\r").split("\t")
            if (not e.isdigit() or e == "26") and "[unk]" not in p and "-" not in p:
                out.append(("other", p, e))
    if "homophone" in groups:
        for l in ("conference", "join", "go to", "connect to", "switch to", ""):
            for n in (32, 42, 52, 62, 72, 82, 92, 34, 44, 54, 64, 74, 84, 94):
                out.append(("homophone", (l + " " + sp(n)).strip(), str(n)))
        for l in ("", "go to", "connect to", "join"):
            out.append(("homophone", (l + " airlock two").strip(), "alias:2"))
            out.append(("homophone", (l + " airlock four").strip(), "alias:4"))
    if "numbers" in groups:
        for n in range(26, 100):
            u = U[n % 10]
            for s in UNIT_SUBS.get(u, []):
                for l in ("conference", "join", "go to", ""):
                    out.append(("numbers", (l + " " + T[n // 10] + " " + s).strip(), str(n)))
        for n in range(13, 20):      # -teen must never become the -ty conference
            for l in ("conference", "join", "go to", "connect to", ""):
                out.append(("numbers", (l + " " + sp(n)).strip(), "err:invalid"))
            out.append(("numbers", "conference " + sp((n - 10) * 10), str((n - 10) * 10)))   # its -ty pair, side by side
        for p, e in NUMBER_EXTRA:
            out.append(("numbers", p, e))
    if "filler" in groups:
        for c, e in FILLER_CMDS:
            for f in FILLER_FRONT:
                out.append(("filler", f + " " + c, e if not e.startswith("9") or "airlock" not in c else e))
            for f in FILLER_BACK:
                out.append(("filler", c + " " + f, e))
    if "nonsense" in groups:
        for p in NONSENSE:
            out.append(("nonsense", p, None))
    if "errors" in groups:
        for p, e in ERRORS:
            out.append(("errors", p, "err:" + e))
    fixed = []
    for g, p, e in out:     # airlock commands are checked through the alias map (1 -> 98, 2 -> 99)
        if g == "filler" and "airlock" in p:
            e = "alias:%d" % (1 if "airlock one" in p else 2)
        fixed.append((g, p, e))
    return fixed


def sample(cs, n):
    """Every n-th case of the big groups (join, airlock, other); all cases of the rest."""
    if n <= 1:
        return cs
    out, seen = [], {}
    for c in cs:
        if c[0] in ("join", "airlock", "other"):
            seen[c[0]] = seen.get(c[0], -1) + 1
            if seen[c[0]] % n:
                continue
        out.append(c)
    return out


def voice_spec(v):
    """Zira / David, optionally :low|:high (pitch) and :slow|:fast (rate): distinct speakers from two voices."""
    parts = v.split(":")
    pitch = next((x for x in parts[1:] if x in ("low", "high", "x-low", "x-high")), None)
    rate = next((x for x in parts[1:] if x in ("slow", "fast", "x-slow", "x-fast")), None)
    return "Microsoft %s Desktop" % parts[0], pitch, rate


def augment(src, kind, others, dst):
    """Hostile variants of a 16 kHz recording: babble15 / babble8 (three other phrases mixed 15 / 8 dB under the
    speech), band (300-3400 Hz, like a headset link), quiet (-15 dB)."""
    import numpy as np
    def rd(p):
        w = wave.open(p)
        return np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(float)
    x = rd(src)
    if kind.startswith("babble"):
        snr = float(kind[6:])
        b = np.zeros_like(x)
        for o in others:
            y = rd(o)
            y = np.resize(y, len(x)) if len(y) else np.zeros_like(x)
            b += y
        rx, rb = np.sqrt((x ** 2).mean()) or 1.0, np.sqrt((b ** 2).mean()) or 1.0
        x = x + b * (rx / rb) * 10 ** (-snr / 20)
    elif kind.startswith("plant"):
        # steady plant noise (what the CEDAR DNS 8D is built to remove): pink noise + a little 50/100/150 Hz hum, SNR dB
        # below the speech. plant5 = raw site noise with no CEDAR credit (worst case); plant11 = the same with the 6 dB
        # the recommended ATTEN 6-8 dB on the ASR channels takes off (conservative). Babble gets no CEDAR credit.
        snr = float(kind[5:])
        rng = np.random.RandomState(len(x))
        w = rng.randn(len(x))
        W = np.fft.rfft(w)
        f = np.fft.rfftfreq(len(x), 1 / 16000)
        W[1:] /= np.sqrt(f[1:])                       # pink (-3 dB / octave)
        W[0] = 0
        n = np.fft.irfft(W, len(x))
        t = np.arange(len(x)) / 16000.0
        n = n / (np.sqrt((n ** 2).mean()) or 1.0)
        n += 0.3 * (np.sin(2 * np.pi * 50 * t) + 0.5 * np.sin(2 * np.pi * 100 * t) + 0.25 * np.sin(2 * np.pi * 150 * t))
        fl = 320
        fr = x[: len(x) // fl * fl].reshape(-1, fl)
        p = (fr ** 2).mean(1)
        rx = np.sqrt(p[p > p.max() / 1000].mean()) if len(p) and p.max() > 0 else 1.0
        x = x + n / (np.sqrt((n ** 2).mean()) or 1.0) * rx * 10 ** (-snr / 20)
    elif kind == "band":
        X = np.fft.rfft(x)
        f = np.fft.rfftfreq(len(x), 1 / 16000)
        X[(f < 300) | (f > 3400)] = 0
        x = np.fft.irfft(X, len(x))
    elif kind == "quiet":
        x = x * 10 ** (-15 / 20)
    x = np.clip(x, -32768, 32767).astype("<i2")
    o = wave.open(dst, "wb")
    o.setnchannels(1); o.setsampwidth(2); o.setframerate(16000); o.writeframes(x.tobytes()); o.close()


def grammar_of(conf, extra, drop=()):
    txt = open(conf, encoding="utf-8-sig").read()
    g = [x.strip() for x in re.search(r"CDATA\[(.*?)\]\]", txt, re.S).group(1).replace("\n", " ").split(",") if x.strip()]
    g = [x for x in g if x.strip('"') not in drop]
    have = {x.strip('"') for x in g}
    g += ['"%s"' % w for w in extra.split() if w and w not in have]
    return ", ".join(g)


def synth(items, folder, vspec):
    voice, pitch, rate = voice_spec(vspec)
    os.makedirs(folder, exist_ok=True)
    todo, paths = [], {}
    tag = vspec.replace(":", "_")
    for p in items:
        fn = os.path.join(folder, "%s_%s.wav" % (tag, hashlib.sha1(p.encode()).hexdigest()[:12]))
        paths[p] = fn
        if not os.path.exists(fn):
            todo.append((fn, p))
    if todo:
        lst = os.path.join(folder, "_todo.txt")
        pro = " ".join(x for x in (("pitch='%s'" % pitch) if pitch else "", ("rate='%s'" % rate) if rate else "") if x)
        def ssml(p):
            body = ("<prosody %s>%s</prosody>" % (pro, p)) if pro else p
            return "<speak version='1.0' xmlns='http://www.w3.org/2001/10/synthesis' xml:lang='en-US'>%s</speak>" % body
        open(lst, "w", encoding="utf-8").write("\n".join("%s\t%s" % (fn, ssml(p)) for fn, p in todo))
        ps = ("Add-Type -AssemblyName System.Speech; $s=New-Object System.Speech.Synthesis.SpeechSynthesizer; "
              "$s.SelectVoice('%s'); "
              "$f=New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000,[System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,[System.Speech.AudioFormat.AudioChannel]::Mono); "
              "Get-Content -Encoding UTF8 '%s' | ForEach-Object { $p=$_.Split([char]9); $s.SetOutputToWaveFile($p[0],$f); $s.SpeakSsml($p[1]) }; $s.Dispose()"
              % (voice, lst))
        subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True)
        os.remove(lst)
    return paths


def ws_frame(op, data):
    m = os.urandom(4)
    n = len(data)
    h = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else bytes([0xFE]) + struct.pack(">H", n) if n < 65536
                              else bytes([0xFF]) + struct.pack(">Q", n))
    return h + m + bytes(b ^ m[i % 4] for i, b in enumerate(data))


def vosk(path, grammar):
    # a dropped connection (Vosk reset under load, 23 Dec) is retried instead of ending the whole run
    for attempt in range(3):
        try:
            return _vosk(path, grammar)
        except (ConnectionError, socket.timeout, OSError):
            if attempt == 2:
                raise
            time.sleep(1 + attempt)


def _vosk(path, grammar):
    w = wave.open(path)
    r, fr = w.getframerate(), w.readframes(w.getnframes())
    pcm = bytes(r) + fr + bytes(2 * r * 2)          # 0.5 s before, 2 s after
    s = socket.create_connection(VOSK, timeout=30)
    s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
              b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n")
    s.recv(4096)
    s.sendall(ws_frame(1, ('{"config":{"sample_rate":16000,"words":1,"grammar":[%s]}}' % grammar).encode()))
    for i in range(0, len(pcm), 8000):
        s.sendall(ws_frame(2, pcm[i:i + 8000]))
    s.sendall(ws_frame(1, b'{"eof":1}'))
    s.settimeout(0.8)
    buf, words = b"", []
    while True:
        try:
            d = s.recv(65536)
        except socket.timeout:
            break
        if not d:
            break
        buf += d
    s.close()
    while len(buf) >= 2:
        n, o = buf[1] & 0x7F, 2
        if n == 126:
            n, o = struct.unpack(">H", buf[2:4])[0], 4
        elif n == 127:
            n, o = struct.unpack(">Q", buf[2:10])[0], 10
        if len(buf) < o + n:
            break
        t, buf = buf[o:o + n], buf[o + n:]
        try:
            j = json.loads(t)
        except ValueError:
            continue
        words += [(x["word"], x["conf"]) for x in j.get("result", [])]
    return words


def judge(case, words, parsed, fillers, homophones):
    """Communicator 3.1.43: average confidence over the command words only, then the parser."""
    g, phrase, exp = case
    k, intent, reason = (parsed.split("\t") + ["", "", ""])[:3]
    cs = [c for w, c in words if w != "[unk]" and w not in homophones and w not in fillers]
    avg = sum(cs) / len(cs) if cs else 1.0
    op = [c for w, c in words if w == "operator"]
    accepted = k == "Command" and avg >= MIN_CONF and not (intent == "Operator" and op and max(op) < OPERATOR_MIN)
    if exp is None:
        ok = not accepted
    elif exp.startswith("err:"):
        # never a command; the reply category (Invalid conference / I didn't get that) is reported, a low-confidence
        # rejection of an invalid number ("I didn't get that") is acceptable
        ok = not accepted and (exp != "err:invalid" or k == "Invalid" or avg < MIN_CONF)
    elif exp.startswith("alias:"):
        n = int(exp[6:])
        ok = (accepted and intent == {1: "98", 2: "99"}.get(n)) or (n > 2 and k == "Invalid" and (" %d' is not mapped" % n) in reason)
    else:
        ok = accepted and intent == exp
    wrong = accepted and not ok     # a command that is not the expected one: wrong conference / command, or acted at all
    return ok, wrong, avg, k, intent, reason


def run(grammar, cs, paths, parser, fillers, homophones, threads=6):
    with cf.ThreadPoolExecutor(threads) as ex:
        res = list(ex.map(lambda c: vosk(paths[c[1]], grammar), cs))
    texts = [" ".join(w for w, _ in r) for r in res]
    parsed = [l for l in subprocess.run([parser, "--stdin"], input="\n".join(texts) + "\n", capture_output=True,
                                        text=True).stdout.splitlines() if "\t" in l]
    return [dict(zip(("ok", "wrong", "avg", "kind", "intent", "reason"), judge(c, r, p, fillers, homophones)), text=t)
            for c, r, t, p in zip(cs, res, texts, parsed)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--old-conf", default=CONF)
    ap.add_argument("--new-conf", default=None, help="default: the same as --old-conf")
    ap.add_argument("--old-extra", default=OLD_EXTRA)
    ap.add_argument("--new-extra", default=None, help="default: the same as --old-extra")
    ap.add_argument("--fillers", default=" ".join(FILLERS_343.replace("|", " ").split()),
                    help="words left out of the confidence average and dropped by the parser (Communicator CommandWords Filler)")
    ap.add_argument("--homophones", default="to too mic mike air ear", help="Communicator 3.1.43 HomophoneWords")
    ap.add_argument("--groups", default="join,airlock,other,homophone,numbers,filler,errors,nonsense")
    ap.add_argument("--sample", type=int, default=1, help="every n-th join / airlock / other case (default all)")
    ap.add_argument("--augment", default="clean", help="clean,babble15,babble8,band,quiet,plant11,plant5 (comma list)")
    ap.add_argument("--voices", default="Zira,David", help="e.g. Zira,David,Zira:low:slow,David:high:fast")
    ap.add_argument("--parser", default=PARSER)
    ap.add_argument("--out", default=OUT)
    a = ap.parse_args()
    parser = os.path.abspath(a.parser)
    groups = a.groups.split(",")
    cs = sample(cases(groups, parser), a.sample)
    g_old = grammar_of(a.old_conf, a.old_extra)
    g_new = grammar_of(a.new_conf or a.old_conf, a.new_extra if a.new_extra is not None else a.old_extra)
    fillers, homs = set(a.fillers.split()), set(a.homophones.split())
    run_dir = os.path.join(a.out, datetime.now().strftime("%Y%m%d_%H%M%S"))
    os.makedirs(run_dir, exist_ok=True)
    report, regress, fixed, allres = [], 0, 0, {}
    wrong_old = wrong_new = 0
    import random
    combos = [(v.strip(), g.strip()) for v in a.voices.split(",") for g in a.augment.split(",")]
    for v, aug in combos:
        t0 = time.time()
        paths = synth(sorted({c[1] for c in cs}), os.path.join(a.out, "speech"), v)
        if aug != "clean":
            rng = random.Random(14)
            pool = sorted(set(paths.values()))
            adir = os.path.join(a.out, "speech_" + aug)
            os.makedirs(adir, exist_ok=True)
            apaths = {}
            for p, fn in paths.items():
                dst = os.path.join(adir, os.path.basename(fn))
                if not os.path.exists(dst):
                    augment(fn, aug, rng.sample([x for x in pool if x != fn], 3), dst)
                apaths[p] = dst
            paths = apaths
        v = "%s/%s" % (v, aug)
        old = run(g_old, cs, paths, parser, fillers, homs)
        new = run(g_new, cs, paths, parser, fillers, homs) if g_new != g_old else old
        allres[v] = {"old": old, "new": new}
        by = {}
        for c, o, n in zip(cs, old, new):
            b = by.setdefault(c[0], {"n": 0, "old": 0, "new": 0, "reg": [], "fix": [], "both": [], "wo": 0, "wn": 0,
                                     "wrong": []})
            b["n"] += 1
            b["old"] += o["ok"]
            b["new"] += n["ok"]
            b["wo"] += o["wrong"]
            b["wn"] += n["wrong"]
            line = "'%s' -> old '%s' (%s %s %.2f) | new '%s' (%s %s %.2f)" % (c[1], o["text"], o["kind"], o["intent"], o["avg"],
                                                                          n["text"], n["kind"], n["intent"], n["avg"])
            if n["wrong"] or o["wrong"]:
                b["wrong"].append(("WRONG new" if n["wrong"] else "WRONG old only") + ": " + line)
            if o["ok"] and not n["ok"]:
                b["reg"].append(line)
            elif n["ok"] and not o["ok"]:
                b["fix"].append(line)
            elif not n["ok"]:
                b["both"].append(line)
        report.append("== %s (%.0f s)" % (v, time.time() - t0))
        for gname, b in by.items():
            report.append("  %-10s old %4d/%-4d new %4d/%-4d  WRONG old %d new %d | regressions %d, fixed %d, fail in both %d" % (
                gname, b["old"], b["n"], b["new"], b["n"], b["wo"], b["wn"], len(b["reg"]), len(b["fix"]), len(b["both"])))
            for line in b["wrong"][:60]:
                report.append("     " + line)
            wrong_old += b["wo"]
            wrong_new += b["wn"]
            for tag, key in (("REGRESSION", "reg"), ("fail in both", "both"), ("fixed", "fix")):
                for line in b[key][: (40 if key != "fix" else 10)]:
                    report.append("     %s: %s" % (tag, line))
            regress += len(b["reg"])
            fixed += len(b["fix"])
    report.append("TOTAL regressions %d, fixed %d, WRONG actions old %d new %d" % (regress, fixed, wrong_old, wrong_new))
    txt = "\n".join(report)
    print(txt)
    open(os.path.join(run_dir, "report.txt"), "w", encoding="utf-8").write(txt + "\n")
    json.dump({"cases": cs, "results": allres, "old_grammar": g_old, "new_grammar": g_new},
              open(os.path.join(run_dir, "results.json"), "w"))
    print("results:", run_dir)
    return 0 if regress == 0 and wrong_new <= wrong_old else 1


if __name__ == "__main__":
    sys.exit(main())
