"""
ASR pipeline suite: voice commands end to end through the live matrix, with a stand-in beltpack (Phone_16).

Rebuilt 2026-12-13 from DebugLog-2026-11-18.md (the earlier t3141 / t_final scripts were lost). 45 cases:
  V  valid commands (conference numbers, phrasings, aliases, pre vault, time, leave)       14
  L  headset / mic levels and resets                                                     6
  E  error paths (invalid conference, not understood, no number, two commands)           5
  R  retries that recover                                                                3
  P  1 s pause inside a command (needs mod_vosk 2026-12-13 or later)                     5
  B  first word after a retry prompt (needs mod_aes67 2026-12-13b or later)              2
  X  silence and too-many-tries, X07-X11 (restored; were dropped from t3141/t_final)     5
  S  self-test, busy press during a request                                              2
  C  clean-up: reset headset, reset mic, no conference (always run last)                 3
  O  voice "operator" - only with --include-operator: it pages the real operators

How one case runs
  1. POST api/asrtest/injectport?port=Phone_16 (same path as Button A on a beltpack).
  2. Each time SIPServer finishes "Ready" on that request's ASR channel (PLAYBACK_STOP asr_ready.wav, seen on the
     FreeSWITCH event socket), the next scripted phrase is played INTO Phone_16 (originate aes67/endpoints/Phone_16
     &playback(...)): Dante -> matrix -> ASR_Act -> SIPServer -> Vosk -> Communicator. None = stay silent.
  3. Pass/fail from: Communicator's asr_parse / asr_retry / asr_retry_exhausted lines (asr_events.log), the prompt
     files SIPServer played to the stand-in (PLAYBACK_START on the event socket = audio prompt coverage), conference
     membership after joins, and crosspoints back to the starting state (no route left on ASR_Act / ASR_Hold).

Safety (live site)
  - Never joins a conference that has a real member (beltpack, panel port or phone): that case is SKIPPED. A beltpack
    in BP-610's / anybody's conference is read from the Communicator tables before every case (DebugLog rule: no Phone_16
    tests into the user's conference).
  - Stops if Phone_16's own conference gains a real member while the suite runs (test speech would be heard there).
  - Refuses to start while an ASR request, queue entry or operator alert is active.
  - An unexpected operator alert from Phone_16 is cleared at once (alertpress clear) and reported as a FAIL.
  - Ends with reset headset, reset mic and no conference, then clearstandins. Changes no configuration.
  - Run when the intercom is quiet: each case holds an ASR channel for 10-45 s.

Usage (as Administrator on the SIPServer/Communicator server; Python 3, no extra packages):
    python -I asr_pipeline_suite.py                       # whole suite (~25-35 min)
    python -I asr_pipeline_suite.py --only V01,X07-X11    # some cases (clean-up still runs)
    python -I asr_pipeline_suite.py --list                # print the cases
    python -I asr_pipeline_suite.py --voice Zira --out D:\\asr-suite-runs
Exit code: 0 when every case that is not a known failure passes.
Results: <out>\\<timestamp>\\results.json + summary.txt (+ the synthesized phrase WAVs in <out>\\speech).
"""
import argparse, hashlib, json, os, random, re, socket, subprocess, sys, threading, time, urllib.error, urllib.parse, urllib.request
from datetime import datetime, timezone

BASE = "http://localhost"
PORT_NAME = "Phone_16"
STANDIN = "TEST-" + PORT_NAME.upper()
CLI = r"C:\inetpub\SIPServer\EngineCommandLine.exe"
ESL_CONF = r"C:\inetpub\SIPServer\conf\autoload_configs\event_socket.conf.xml"
EVENTS_LOG = r"C:\ProgramData\GERRAudio\Communicator\asr-queue\asr_events.log"
DEFAULT_OUT = r"C:\ProgramData\GERRAudio\AsrSuite"
DIALPLAN_FILES = {"asr_ready.wav", "asr_silence_48k.wav", "asr_10s_silence.wav"}   # played by 00_asr.xml itself
CASE_TIMEOUT_S = 120

# ── human timing model (--timing human, the default) ─────────────────────────────────────────────────────────────────
# The pipeline is timing dependent (endpoint-silence 700 ms, endpoint-incomplete 1800 ms, speech-complete 1500 ms,
# a 10 s listen window). Each spoken attempt gets ordinary human variation, kept inside those windows so the tests
# exercise normal give-and-take without padding every case with long waits:
#   reaction    speech starts 0.4-1.1 s after "Ready" ends (the earlier fixed cadence was ~0.6 s)
#   rate        normal to 15 % slower (users speak deliberately into a headset; SAPI does not speed up in small
#               steps, so only slower rates are used)
#   hesitation  between two words, a 100-300 ms pause about 1 time in 4: well under the 700 ms endpoint, so it
#               stays one command
#   pauses      a scripted "<1000>" pause varies +/-15 % (850-1150 ms: still above the endpoint, as the P cases need)
# Values come from a seeded random generator (--seed): the same seed repeats a run exactly, and every result
# records the timing used. --timing fixed restores the earlier cadence (0.3 s + 300 ms lead-in, default rate,
# no hesitations, exact pauses).
HUMAN_REACTION_S = (0.4, 1.1)
HUMAN_RATE_PCT = (-15, 0)
HUMAN_HESITATION_P = 0.25
HUMAN_HESITATION_MS = (100, 300)
HUMAN_PAUSE_JITTER = 0.15
LEAD_IN_MS = 100              # silence at the start of each synthesized file (counted in the reaction time)

# ── cases ────────────────────────────────────────────────────────────────────────────────────────────────────────────
# attempts: one entry per listen, None = silent; "<1000>" inside a phrase = 1000 ms pause.
# final: parse result of the last asr_parse ('join:N', 'leave', 'time', 'level:Up|Dn|VolReset|MicUp|MicDn|MicReset',
#        'invalid', 'notunderstood', None = not checked). conf: conference the case may join (safety check).
# prompts: prompt files that must play, in this order (others may play in between).
# exhausted: True = retries must run out (asr_retry_exhausted), False = must not, None = not checked.
# known: text of a known open fault (DebugLog TODO) - a FAIL there is reported but does not fail the run.
# (EARLY_TODO, the intermittent early empty listen, was fixed in mod_aes67 2026-12-13b: B01/B02 are ordinary cases now)

def c(id, desc, attempts, final=None, conf=None, prompts=(), exhausted=False, known=None, events=(), kind="voice"):
    return dict(id=id, desc=desc, attempts=list(attempts), final=final, conf=conf, prompts=list(prompts),
                exhausted=exhausted, known=known, events=list(events), kind=kind)

def join(n): return "asr_conf_%d.wav" % n

CASES = [
    c("V01", "conference + number", ["conference thirty six"], "join:36", 36, [join(36)]),
    c("V02", "join in + number", ["join in forty two"], "join:42", 42, [join(42)]),
    c("V03", "go to + number", ["go to fifty"], "join:50", 50, [join(50)]),
    c("V04", "connect with conference", ["connect with conference sixty one"], "join:61", 61, [join(61)]),
    c("V05", "number only", ["seventy five"], "join:75", 75, [join(75)]),
    c("V06", "switch to + number", ["switch to eighty eight"], "join:88", 88, [join(88)]),
    c("V07", "lowest conference number", ["conference twenty seven"], "join:27", 27, [join(27)]),
    c("V08", "round number", ["conference ninety"], "join:90", 90, [join(90)]),
    c("V09", "alias airlock one -> 98", ["airlock one"], "join:98", 98, [join(98)]),
    c("V10", "alias airlock two -> 99", ["airlock two"], "join:99", 99, [join(99)]),
    c("V11", "pre vault", ["pre vault"], "join:26", 26, [join(26)]),
    c("V12", "time", ["what time is it"], "time", None, []),
    c("V13", "no conference", ["no conference"], "leave", None, ["asr_disconnected.wav"]),
    c("V14", "disconnect", ["disconnect"], "leave", None, ["asr_disconnected.wav"]),
    c("L01", "headset up", ["increase"], "level:Up", None, ["asr_volume_up.wav"]),
    c("L02", "headset down", ["lower"], "level:Dn", None, ["asr_volume_dn.wav"]),
    c("L03", "reset headset", ["reset headset"], "level:VolReset", None, ["asr_volume_reset.wav"]),
    c("L04", "mic up", ["mic up"], "level:MicUp", None, ["asr_mic_up.wav"]),
    c("L05", "mic down", ["mic lower"], "level:MicDn", None, ["asr_mic_dn.wav"]),
    c("L06", "reset mic", ["reset mic"], "level:MicReset", None, ["asr_mic_reset.wav"]),
    c("E01", "invalid number, then valid", ["conference twelve", "conference thirty six"], "join:36", 36,
      ["asr_invalid_conference.wav", "asr_please_repeat.wav", join(36)]),
    c("E02", "alias that does not exist", ["airlock three", "conference forty two"], None, 42,
      ["asr_invalid_conference.wav"], exhausted=None),
    c("E03", "not understood, then valid", ["banana telephone", "conference fifty"], "join:50", 50,
      ["asr_not_understood_retry.wav", join(50)]),
    c("E04", "conference without a number", ["conference", "conference fifty"], "join:50", 50,
      ["asr_not_understood_retry.wav", join(50)]),
    c("E05", "two commands in one phrase", ["conference thirty six increase", "no conference"], "leave", None,
      ["asr_disconnected.wav"]),
    c("R01", "silent, then valid", [None, "conference forty two"], "join:42", 42,
      ["asr_please_repeat.wav", join(42)]),
    c("R02", "unknown x2, then valid", ["banana telephone", "banana telephone", "conference sixty one"], "join:61", 61,
      ["asr_not_understood_retry.wav", "asr_please_repeat.wav", join(61)]),
    c("R03", "unknown x3, valid on the 4th listen", ["banana telephone"] * 3 + ["conference seventy five"], "join:75", 75,
      ["asr_not_understood_retry.wav", "asr_please_repeat.wav", join(75)]),
    c("P01", "pause inside number", ["conference thirty <1000> six"], "join:36", 36, [join(36)]),
    c("P02", "pause after verb", ["join <1000> forty two"], "join:42", 42, [join(42)]),
    c("P03", "pause inside alias", ["airlock <1000> two"], "join:99", 99, [join(99)]),
    c("P04", "pause inside pre vault", ["pre <1000> vault"], "join:26", 26, [join(26)]),
    c("P05", "pause inside mic up", ["mic <1000> up"], "level:MicUp", None, ["asr_mic_up.wav"]),
    c("B01", "short word after 'I didn't get that'", ["banana telephone", "increase"], "level:Up", None,
      ["asr_not_understood_retry.wav", "asr_volume_up.wav"]),
    c("B02", "short word after 'Please repeat'", [None, "lower"], "level:Dn", None,
      ["asr_please_repeat.wav", "asr_volume_dn.wav"]),
    c("X07", "silent every listen -> too many tries", [None], None, None,
      ["asr_please_repeat.wav", "asr_too_many_tries.wav"], exhausted=True, events=["reason=no_speech_detected"]),
    # unrecognised words ([unk]) retry without an asr_parse line, so there is no final kind to check: the retry
    # reason and the exhausted line show it
    c("X08", "not understood every listen -> too many tries", ["banana telephone"] * 4, None, None,
      ["asr_not_understood_retry.wav", "asr_please_repeat.wav", "asr_too_many_tries.wav"], exhausted=True,
      events=["reason=unk_in_result"]),
    c("X09", "invalid every listen -> invalid + too many tries", ["conference twelve"] * 4, "invalid", None,
      ["asr_invalid_conference.wav", "asr_please_repeat.wav", "asr_invalid_conference.wav", "asr_too_many_tries.wav"],
      exhausted=True),
    c("X10", "mixed failures -> too many tries", ["banana telephone", None, "conference twelve", None], None, None,
      ["asr_not_understood_retry.wav", "asr_please_repeat.wav", "asr_too_many_tries.wav"], exhausted=True),
    c("X11", "silent x2, valid on the last listen in the budget", [None, None, "conference thirty six"], "join:36", 36,
      ["asr_please_repeat.wav", "asr_please_repeat.wav", join(36)]),
    c("S01", "ASR self-test (tone through the matrix, both channels)", [], kind="selftest"),
    c("S02", "second press while the request runs -> busy tone, request continues", ["conference forty two"],
      "join:42", 42, [join(42)], events=["btn_press_busy"], kind="busy"),
    c("O01", "voice 'operator' (pages the operators; --include-operator)", ["call the operator"], None, None,
      ["theoperatorhasbeencalledbeep48k.wav"], events=["alert_sent"], kind="operator"),
    c("C01", "clean-up: reset headset", ["reset headset"], "level:VolReset", None, ["asr_volume_reset.wav"]),
    c("C02", "clean-up: reset mic", ["reset mic"], "level:MicReset", None, ["asr_mic_reset.wav"]),
    c("C03", "clean-up: no conference", ["no conference"], "leave", None, ["asr_disconnected.wav"]),
]
CLEANUP = ["C01", "C02", "C03"]


# ── helpers ──────────────────────────────────────────────────────────────────────────────────────────────────────────
def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)

def http(method, path, timeout=60):
    req = urllib.request.Request(BASE + path, data=(b"" if method == "POST" else None), method=method)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        body = r.read().decode("utf-8", "replace")
    try:
        return json.loads(body)
    except ValueError:
        return body

def cli(cmd):
    return subprocess.run([CLI, "-x", cmd], capture_output=True, text=True, timeout=60).stdout.strip()

def utc_now():
    return datetime.now(timezone.utc)


# ── FreeSWITCH event socket: prompts played to the stand-in + when each listen starts ───────────────────────────────
class EslWatcher(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.lock = threading.Lock()
        self.uuids = set()          # channels of the stand-in's ASR request (variable_beltpack_name)
        self.records = []           # (time, event, uuid, file)
        self.error = None

    def _conf(self):
        txt = open(ESL_CONF, encoding="utf-8", errors="replace").read()
        get = lambda n, d: (re.search(r'name="%s"\s+value="([^"]*)"' % n, txt) or [None, d])[1]
        ip = get("listen-ip", "127.0.0.1")
        return ("127.0.0.1" if ip in ("::", "0.0.0.0", "") else ip), int(get("listen-port", "8021")), get("password", "")

    def _read_frame(self, f):
        headers = {}
        while True:
            line = f.readline()
            if not line:
                raise ConnectionError("event socket closed")
            line = line.decode("utf-8", "replace").rstrip("\r\n")
            if not line:
                if headers:
                    break
                continue
            k, _, v = line.partition(":")
            headers[k.strip()] = v.strip()
        body = b""
        n = int(headers.get("Content-Length", "0") or 0)
        while len(body) < n:
            chunk = f.read(n - len(body))
            if not chunk:
                raise ConnectionError("event socket closed")
            body += chunk
        return headers, body.decode("utf-8", "replace")

    def run(self):
        try:
            host, port, pw = self._conf()
            s = socket.create_connection((host, port), timeout=10)
            s.settimeout(None)
            f = s.makefile("rb")
            self._read_frame(f)                                    # auth/request
            s.sendall(("auth %s\n\n" % pw).encode())
            h, _ = self._read_frame(f)
            if "+OK" not in h.get("Reply-Text", ""):
                raise ConnectionError("event socket refused the login: " + h.get("Reply-Text", ""))
            s.sendall(b"event plain CHANNEL_CREATE CHANNEL_ANSWER CHANNEL_HANGUP_COMPLETE PLAYBACK_START PLAYBACK_STOP\n\n")
            self._read_frame(f)
            self.ready = True
            while True:
                h, body = self._read_frame(f)
                if h.get("Content-Type") != "text/event-plain":
                    continue
                ev = {}
                for line in body.split("\n"):
                    k, sep, v = line.partition(": ")
                    if sep:
                        ev[k] = urllib.parse.unquote(v.strip())
                self._handle(ev)
        except Exception as e:      # reported by the suite before every case
            self.error = str(e)

    def _handle(self, ev):
        name, uuid = ev.get("Event-Name", ""), ev.get("Unique-ID", "")
        with self.lock:
            if ev.get("variable_beltpack_name", "").upper() == STANDIN:
                self.uuids.add(uuid)
            if uuid not in self.uuids:
                return
            path = ev.get("Playback-File-Path", "")
            files = re.findall(r"([\w.-]+\.wav)", path.replace("\\", "/")) if path else []
            if name in ("PLAYBACK_START", "PLAYBACK_STOP"):
                for fn in files or [path[:60]]:
                    self.records.append((time.time(), name, uuid, fn))
            elif name == "CHANNEL_HANGUP_COMPLETE":
                self.records.append((time.time(), name, uuid, ""))

    def reset(self):
        with self.lock:
            self.uuids.clear()
            self.records.clear()

    def snapshot(self):
        with self.lock:
            return list(self.records)

    def ready_count(self):
        return sum(1 for r in self.snapshot() if r[1] == "PLAYBACK_STOP" and r[3] == "asr_ready.wav")

    def hung_up(self):
        return any(r[1] == "CHANNEL_HANGUP_COMPLETE" for r in self.snapshot())

    def prompts(self):
        return [r[3] for r in self.snapshot() if r[1] == "PLAYBACK_START" and r[3].endswith(".wav")
                and r[3] not in DIALPLAN_FILES]


# ── Communicator state ───────────────────────────────────────────────────────────────────────────────────────────────
def conference_rows():
    """{row name: {table: [non-empty cell indexes]}} from the dashboard tables (beltpacks, ports, phones)."""
    rows = {}
    for table in ("beltpacks", "ports", "phones"):
        data = http("GET", "/api/conferencedata/" + table)
        if isinstance(data, str):
            data = json.loads(data)
        for row in data.get("data", []):
            name = str(row[0]).split("~")[1].strip() if "~" in str(row[0]) else str(row[0])
            cells = [i for i, v in enumerate(row[1:], 1) if str(v).strip()]
            rows.setdefault(name, {})[table] = cells
    return rows

def row_for(conf):
    return "Pre-Vault" if conf == 26 else None

def find_row(rows, conf):
    if conf is None:
        return None
    want = row_for(conf)
    for name in rows:
        if want and name == want:
            return name
        m = re.match(r"Conf (\d+)\b", name)
        if not want and m and int(m.group(1)) == conf:
            return name
    return None

def cells_of(rows, name):
    """{(table, column)} members of one conference row."""
    return {(t, i) for t, cols in rows.get(name, {}).items() for i in cols}

def real_members(rows, name, p16):
    """Members other than Phone_16 (p16 = its (table, column) once learnt from the first join)."""
    return len(cells_of(rows, name) - ({p16} if p16 else set()))

def crosspoints():
    x = http("GET", "/api/asrtest/crosspoints?port=" + PORT_NAME)
    return {p["port"]: sorted(p["talkingIn"]) for p in x.get("ports", [])} if isinstance(x, dict) and x.get("ok") else None

def stand_in_leftovers(xp, state):
    """Routes the request may have left behind: anything new on the stand-in port, or the stand-in on an ASR port."""
    if xp is None:
        return ["crosspoint read-back failed"]
    me = state["port_ref"]
    out = ["%s<-%s" % (me, r) for r in xp.get(me, []) if r not in state["port_rest"]]
    for port, routes in xp.items():
        if port != me:
            out += ["%s<-%s" % (port, r) for r in routes if r.split(":")[0] == me]
    return out

def pool_idle():
    s = http("GET", "/api/asrtest/status")
    return all(p["idle"] for p in s["pool"]) and s["queueDepth"] == 0, s

def read_events(offset):
    with open(EVENTS_LOG, "rb") as f:
        f.seek(offset)
        data = f.read().decode("utf-8", "replace")
    out = []
    for line in data.splitlines():
        try:
            e = json.loads(line)
        except ValueError:
            continue
        if e.get("bp", "").upper() == STANDIN or e.get("evt") in ("asr_selftest",):
            out.append(e)
    return out


# ── speech ───────────────────────────────────────────────────────────────────────────────────────────────────────────
def plan_utterance(phrase, rng, timing):
    """How one scripted phrase is spoken: SSML body plus the reaction time before it (see the timing model)."""
    if timing == "fixed":
        return {"phrase": phrase, "reaction_s": 0.6, "rate_pct": 0, "hesitations_ms": [],
                "lead_ms": 300, "body": re.sub(r"<(\d+)>", r"<break time='\1ms'/>", phrase)}
    out, hes = [], []
    for w in phrase.split():
        m = re.fullmatch(r"<(\d+)>", w)
        if m:
            ms = int(round(int(m.group(1)) * rng.uniform(1 - HUMAN_PAUSE_JITTER, 1 + HUMAN_PAUSE_JITTER)))
            out.append("<break time='%dms'/>" % ms)
            hes.append(ms)
            continue
        if out and not out[-1].startswith("<break") and rng.random() < HUMAN_HESITATION_P:
            ms = rng.randint(*HUMAN_HESITATION_MS)
            out.append("<break time='%dms'/>" % ms)
            hes.append(ms)
        out.append(w)
    rate = rng.randint(*HUMAN_RATE_PCT)
    return {"phrase": phrase, "reaction_s": round(rng.uniform(*HUMAN_REACTION_S), 2), "rate_pct": rate,
            "hesitations_ms": hes, "lead_ms": LEAD_IN_MS,
            "body": "<prosody rate='%+d%%'>%s</prosody>" % (rate, " ".join(out)) if rate else " ".join(out)}

def utterance_ssml(u):
    return ("<speak version='1.0' xmlns='http://www.w3.org/2001/10/synthesis' xml:lang='en-US'>"
            "<break time='%dms'/>%s<break time='300ms'/></speak>" % (u["lead_ms"], u["body"]))

def synthesize(utterances, folder, voice):
    """SAPI (System.Speech) -> 48 kHz 16-bit mono WAV per planned utterance, cached by its exact SSML."""
    os.makedirs(folder, exist_ok=True)
    todo, paths = {}, {}
    for u in utterances:
        ssml = utterance_ssml(u)
        fn = os.path.join(folder, "%s_%s_%s.wav" % (voice, re.sub(r"[^a-z0-9]+", "_", u["phrase"].lower()).strip("_")[:40],
                                                   hashlib.sha1(ssml.encode("utf-8")).hexdigest()[:8]))
        paths[ssml] = fn
        if not os.path.exists(fn) and fn not in todo.values():
            todo[ssml] = fn
    if todo:
        items = [{"ssml": s, "file": fn} for s, fn in todo.items()]
        spec = os.path.join(folder, "_todo.json")
        json.dump(items, open(spec, "w", encoding="utf-8"))
        ps = (
            "Add-Type -AssemblyName System.Speech;"
            "$s=New-Object System.Speech.Synthesis.SpeechSynthesizer;"
            "$v=$s.GetInstalledVoices()|ForEach-Object{$_.VoiceInfo.Name}|Where-Object{$_ -like '*%s*'}|Select-Object -First 1;"
            "if(-not $v){throw 'SAPI voice %s not installed'};$s.SelectVoice($v);"
            "$fmt=New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(48000,[System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,[System.Speech.AudioFormat.AudioChannel]::Mono);"
            "foreach($i in (Get-Content -Raw -LiteralPath '%s' | ConvertFrom-Json)){$s.SetOutputToWaveFile($i.file,$fmt);$s.SpeakSsml($i.ssml)};"
            "$s.SetOutputToNull();$s.Dispose()" % (voice, voice, spec))
        r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True, text=True)
        os.remove(spec)
        missing = [fn for fn in todo.values() if not os.path.exists(fn)]
        if r.returncode or missing:
            raise RuntimeError("speech synthesis failed: " + (r.stderr.strip() or "missing " + ", ".join(missing)))
    return paths

def speak(path):
    cli("bgapi originate aes67/endpoints/%s &playback(%s)" % (PORT_NAME, path.replace("\\", "/")))


# ── one case ─────────────────────────────────────────────────────────────────────────────────────────────────────────
def parse_kind(e):
    d = e.get("d", "")
    m = re.search(r"-> (Command|Invalid|NotUnderstood)\s*([^\s(]*)", d)
    if not m:
        return None
    kind, arg = m.group(1), m.group(2)
    if kind == "Invalid":
        return "invalid"
    if kind == "NotUnderstood":
        return "notunderstood"
    if arg.isdigit():
        return "join:" + arg
    if arg == "None":
        return "leave"
    if arg == "Time":
        return "time"
    if arg == "Operator":
        return "operator"
    return "level:" + arg

def in_order(needed, played):
    i = 0
    for p in played:
        if i < len(needed) and p == needed[i]:
            i += 1
    return i == len(needed)

def run_voice_case(case, esl, speech, state, plan):
    res = {"id": case["id"], "desc": case["desc"], "checks": [], "status": "PASS",
           "timing": [None if u is None else {k: u[k] for k in ("reaction_s", "rate_pct", "hesitations_ms")} for u in plan]}
    def check(ok, what):
        res["checks"].append(("ok " if ok else "BAD ") + what)
        if not ok:
            res["status"] = "FAIL"

    # safety: target conference must have no real member; Phone_16's present conference must still be empty
    rows = conference_rows()
    if state.get("conf_row") and real_members(rows, state["conf_row"], state.get("p16")):
        raise SystemExit("STOP: %s is in '%s' and a real member has joined it - remove Phone_16 from that conference "
                         "in the dashboard, then run again with --only." % (PORT_NAME, state["conf_row"]))
    target = find_row(rows, case["conf"])
    if case["conf"] is not None:
        if target is None:
            res.update(status="SKIP", note="conference %s not in the matrix" % case["conf"])
            return res
        if real_members(rows, target, state.get("p16")) and not (target == state.get("conf_row") and state.get("p16")):
            res.update(status="SKIP", note="'%s' has a real member - not joined" % target)
            return res
    before = cells_of(rows, target) if target else set()

    esl.reset()
    offset = os.path.getsize(EVENTS_LOG)
    t0 = time.time()
    http("POST", "/api/asrtest/injectport?port=" + PORT_NAME)
    spoken = 0
    busy_sent = False
    while time.time() - t0 < CASE_TIMEOUT_S and not esl.hung_up():
        n = esl.ready_count()
        if n > spoken:
            spoken = n
            if n <= len(plan) and plan[n - 1] is not None:
                u = plan[n - 1]
                time.sleep(max(0.0, u["reaction_s"] - u["lead_ms"] / 1000.0))   # the file's lead-in is the rest
                speak(speech[utterance_ssml(u)])
                if case["kind"] == "busy" and not busy_sent:
                    time.sleep(0.6)
                    http("POST", "/api/asrtest/injectport?port=" + PORT_NAME)   # a second press mid-request
                    busy_sent = True
        time.sleep(0.1)
    if not esl.hung_up():
        check(False, "request ended within %d s" % CASE_TIMEOUT_S)
    # let the Communicator finish (confirmation + clears), then read everything back
    for _ in range(40):
        if pool_idle()[0]:
            break
        time.sleep(0.5)
    time.sleep(1.5)
    events = read_events(offset)
    res["seconds"] = round(time.time() - t0, 1)
    res["listens"] = esl.ready_count()
    res["prompts"] = esl.prompts()
    res["parses"] = [e["d"] for e in events if e.get("evt") == "asr_parse"]
    kinds = [parse_kind(e) for e in events if e.get("evt") == "asr_parse"]
    evts = [e.get("evt") + " " + e.get("d", "") for e in events]

    if case["final"]:
        check(bool(kinds) and kinds[-1] == case["final"], "final result %s (got %s)" % (case["final"], kinds[-1] if kinds else "none"))
    if case["prompts"]:
        check(in_order(case["prompts"], res["prompts"]), "prompts %s (played %s)" % (case["prompts"], res["prompts"]))
    if case["final"] == "time":
        check(len(res["prompts"]) > 0 or any("tone_stream" in r[3] for r in esl.snapshot()), "time announced")
    exhausted = any(e.get("evt") == "asr_retry_exhausted" for e in events)
    if case["exhausted"] is not None:
        check(exhausted == case["exhausted"], "retries %s" % ("used up" if case["exhausted"] else "not used up"))
    for want in case["events"]:
        check(any(want in x for x in evts), "event '%s'" % want)
    if "operator" in kinds and case["kind"] != "operator":
        http("POST", "/api/asrtest/alertpress?port=%s&action=clear" % PORT_NAME)
        check(False, "no operator alert (one was raised and cleared at once)")
    if case["kind"] == "operator":
        check(kinds[-1:] == ["operator"], "result operator")
        check(PORT_NAME.upper() in str(http("GET", "/api/asrtest/status").get("alertActive", "")).upper()
              or any(e.get("evt") == "alert_guard_set" for e in events), "alert raised and voice commands locked")
        http("POST", "/api/asrtest/alertpress?port=%s&action=clear" % PORT_NAME)   # as the operator's "cleared"
        time.sleep(1.0)
        check(not http("GET", "/api/asrtest/activealerts"), "alert cleared afterwards")
    for bad in ("asr_system_fault", "originate_failed", "threadpool_slow", "act_clear_failed", "hold_clear_failed"):
        check(not any(e.get("evt") == bad for e in events), "no %s" % bad)

    # no route left between the stand-in and the ASR ports (the Communicator re-checks ASR_Act clears in the
    # background: allow 8 s). ASR_Hold <-> ASR_Act routes are ignored: the periodic self-test makes them.
    leftovers = None
    for _ in range(16):
        leftovers = stand_in_leftovers(crosspoints(), state)
        if not leftovers:
            break
        time.sleep(0.5)
    check(not leftovers, "no route left on %s / ASR ports%s" % (PORT_NAME, "" if not leftovers else " (%s)" % leftovers))

    # conference membership after a join / leave
    final = kinds[-1] if kinds else None
    if final and final.startswith("join:") and target:
        time.sleep(1.0)
        now = cells_of(conference_rows(), target)
        added = sorted(now - before)
        if len(added) == 1 and state.get("p16") is None:
            state["p16"] = added[0]
        if state.get("p16"):
            check(state["p16"] in now, "%s is in '%s'" % (PORT_NAME, target))
        else:
            res["checks"].append("n/a membership: %s not shown in the dashboard tables" % PORT_NAME)
        state["conf_row"] = target
    elif final == "leave":
        state["conf_row"] = None
    if res["status"] == "FAIL" and case["known"]:
        res["status"] = "KNOWN"
        res["note"] = case["known"]
    return res

def run_selftest(case):
    res = {"id": case["id"], "desc": case["desc"], "checks": []}
    # the Communicator runs its own self-test every 30 min: if one is running, wait for it and ask again
    for attempt in range(6):
        r = http("POST", "/api/asrtest/selftest", timeout=120)
        text = r.get("result", "") if isinstance(r, dict) else str(r)
        if "already running" not in text.lower():
            break
        res["checks"].append("info: a self-test was already running (attempt %d) - waiting 10 s and asking again" % (attempt + 1))
        time.sleep(10)
    ok = text.count("PASS") >= 2
    res["checks"].append(("ok " if ok else "BAD ") + text)
    res["status"] = "PASS" if ok else "FAIL"
    return res


# ── main ─────────────────────────────────────────────────────────────────────────────────────────────────────────────
def select(spec, include_operator):
    ids = [c["id"] for c in CASES]
    if not spec:
        chosen = [i for i in ids if i not in CLEANUP and (include_operator or i != "O01")]
    else:
        chosen = []
        for part in spec.split(","):
            part = part.strip().upper()
            if "-" in part:
                a, b = part.split("-")
                chosen += ids[ids.index(a):ids.index(b) + 1]
            elif part:
                chosen.append(part)
        chosen = [i for i in chosen if i not in CLEANUP]
    return chosen + CLEANUP

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--only", help="case ids, e.g. V01,X07-X11 (clean-up always runs)")
    ap.add_argument("--voice", default="David", help="SAPI voice: David or Zira (default David)")
    ap.add_argument("--out", default=DEFAULT_OUT)
    ap.add_argument("--include-operator", action="store_true", help="also run O01 (pages the real operators)")
    ap.add_argument("--timing", choices=("human", "fixed"), default="human",
                    help="human: varied reaction, rate and hesitations (default); fixed: the earlier cadence")
    ap.add_argument("--seed", type=int, default=1213, help="seed for the human timing (default 1213; same seed = same run)")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()

    if a.list:
        for cs in CASES:
            print("%-4s %-60s %s" % (cs["id"], cs["desc"], " | ".join(str(x) for x in cs["attempts"])))
        return 0

    by_id = {cs["id"]: cs for cs in CASES}
    order = select(a.only, a.include_operator)
    unknown = [i for i in order if i not in by_id]
    if unknown:
        print("unknown case ids:", unknown)
        return 2

    run_dir = os.path.join(a.out, datetime.now().strftime("%Y%m%d_%H%M%S"))
    os.makedirs(run_dir, exist_ok=True)

    idle, status = pool_idle()
    alerts = http("GET", "/api/asrtest/activealerts")
    if not idle or status.get("alertActiveCount") or alerts:
        print("Not started: ASR busy or an operator alert is active:", json.dumps(status), alerts)
        return 2
    health = http("GET", "/api/asrtest/health")
    log("health: %s" % (health.get("state") if isinstance(health, dict) else health))

    rng = random.Random(a.seed)
    plans = {i: [None if p is None else plan_utterance(p, rng, a.timing) for p in by_id[i]["attempts"]] for i in order}
    utterances = [u for i in order for u in plans[i] if u]
    log("timing %s (seed %d); synthesizing %d utterances (%s voice)" % (a.timing, a.seed, len(utterances), a.voice))
    speech = synthesize(utterances, os.path.join(a.out, "speech"), a.voice)

    esl = EslWatcher()
    esl.ready = False
    esl.start()
    for _ in range(50):
        if esl.ready or esl.error:
            break
        time.sleep(0.1)
    if not esl.ready:
        print("FreeSWITCH event socket not available:", esl.error)
        return 2

    xp0 = crosspoints()
    port_ref = next(iter(xp0))                    # first entry = the port asked for (Phone_16)
    state = {"port_ref": port_ref, "port_rest": list(xp0[port_ref]), "conf_row": None, "p16": None}
    log("%s = %s, resting routes %s" % (PORT_NAME, port_ref, state["port_rest"]))
    if stand_in_leftovers(xp0, state):
        print("Not started: a route to %s is already on an ASR port: %s" % (PORT_NAME, xp0))
        return 2
    results = []
    try:
        for i in order:
            cs = by_id[i]
            if esl.error:
                raise SystemExit("event socket lost: " + esl.error)
            for _ in range(60):                      # a real user may be using the ASR channels
                if pool_idle()[0]:
                    break
                time.sleep(1)
            log("%s  %s  %s" % (cs["id"], cs["desc"], " | ".join(str(x) for x in cs["attempts"])))
            r = run_selftest(cs) if cs["kind"] == "selftest" else run_voice_case(cs, esl, speech, state, plans[i])
            if r.get("timing") and any(r["timing"]):
                log("     timing: %s" % "; ".join("silent" if x is None else "react %.2fs rate %+d%%%s" % (
                    x["reaction_s"], x["rate_pct"], (" pauses %s ms" % x["hesitations_ms"]) if x["hesitations_ms"] else "")
                    for x in r["timing"]))
            results.append(r)
            log("     %s  %s" % (r["status"], r.get("note", "") or "; ".join(x for x in r["checks"] if x.startswith("BAD"))))
            json.dump(results, open(os.path.join(run_dir, "results.json"), "w"), indent=1)
            time.sleep(2)
    finally:
        try:
            http("POST", "/api/asrtest/clearstandins")
        except Exception as e:
            log("clearstandins failed: %s" % e)

    counts = {}
    for r in results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    lines = ["ASR pipeline suite %s  voice=%s  timing=%s seed=%d  %s" % (datetime.now().strftime("%Y-%m-%d %H:%M"), a.voice, a.timing, a.seed,
             "  ".join("%s=%d" % kv for kv in sorted(counts.items())))]
    for r in results:
        lines.append("%-4s %-5s %-55s %s" % (r["id"], r["status"], r["desc"][:55],
                     r.get("note", "") or "; ".join(x[4:] for x in r["checks"] if x.startswith("BAD"))))
    open(os.path.join(run_dir, "summary.txt"), "w", encoding="utf-8").write("\n".join(lines) + "\n")
    print("\n".join(lines))
    print("results:", run_dir)
    return 0 if not counts.get("FAIL") else 1


if __name__ == "__main__":
    sys.exit(main())
