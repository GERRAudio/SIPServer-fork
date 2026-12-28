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
    # 2026-12-14 (Communicator 3.1.43 / SIPServer 1.22): to/too/two homophones - Vosk writes "to" for two; the reply must
    # not be rejected as low confidence (to scored 0.78 and pulled two-word phrases under 0.75)
    c("H01", "two as 'to': conference forty two", ["conference forty two"], "join:42", 42, [join(42)]),
    c("H02", "two as 'to': connect to thirty two", ["connect to thirty two"], "join:32", 32, [join(32)]),
    c("H03", "two as 'to': go to sixty two", ["go to sixty two"], "join:62", 62, [join(62)]),
    c("H04", "two as 'to': switch to conference seventy two", ["switch to conference seventy two"], "join:72", 72, [join(72)]),
    c("H05", "two as 'to': join thirty two", ["join thirty two"], "join:32", 32, [join(32)]),
    c("H06", "two as 'to': go to airlock two", ["go to airlock two"], "join:99", 99, [join(99)]),
    c("H07", "two as 'to': connect to airlock two", ["connect to airlock two"], "join:99", 99, [join(99)]),
    c("H08", "two as 'to': ninety two (number only)", ["ninety two"], "join:92", 92, [join(92)]),
    c("H09", "four / for: conference forty four", ["conference forty four"], "join:44", 44, [join(44)]),
    # airlock numbers other than the mapped 1 / 2 (decision 2026-12-14: the teen words are not in the grammar, so "twelve"
    # may be heard as "twenty [unk]" or "ten" as "turn"): the first try must be refused - "Invalid conference" or "I didn't
    # get that", both retried - and the retry must join the mapped airlock
    c("A01", "airlock twelve (not mapped) -> refused, then airlock one", ["airlock twelve", "airlock one"], "join:98", 98, [join(98)]),
    c("A02", "airlock nineteen (not mapped) -> refused, then airlock two", ["airlock nineteen", "airlock two"], "join:99", 99, [join(99)]),
    c("A03", "airlock one hundred (not mapped) -> refused, then airlock one", ["airlock one hundred", "airlock one"], "join:98", 98, [join(98)]),
    c("A04", "airlock ten (not mapped) -> refused, then airlock two", ["airlock ten", "airlock two"], "join:99", 99, [join(99)]),
    # the new teen words must not steal the tens ("thirty" heard as "thirteen")
    c("A05", "tens vs teens: conference thirty", ["conference thirty"], "join:30", 30, [join(30)]),
    c("A06", "tens vs teens: conference forty", ["conference forty"], "join:40", 40, [join(40)]),
    c("A07", "tens vs teens: go to sixty", ["go to sixty"], "join:60", 60, [join(60)]),
    c("A08", "tens vs teens: conference seventy", ["conference seventy"], "join:70", 70, [join(70)]),
    c("A09", "tens vs teens: eighty", ["eighty"], "join:80", 80, [join(80)]),
    # mic / mike: one spelling in the grammar (mike scored 0.50)
    c("M01", "reset mike", ["reset mike"], "level:MicReset", None, ["asr_mic_reset.wav"]),
    c("M02", "mike up", ["mike up"], "level:MicUp", None, ["asr_mic_up.wav"]),
    c("M03", "turn up mic", ["turn up mic"], "level:MicUp", None, ["asr_mic_up.wav"]),
    c("M04", "microphone down", ["microphone down"], "level:MicDn", None, ["asr_mic_dn.wav"]),
    c("T01", "time (level of the built announcement)", ["what time is it"], "time", None, []),
    # 2026-12-14: filler words around a command (hostile, hurried users): the command must still be understood
    c("F01", "please before", ["please join thirty six"], "join:36", 36, [join(36)]),
    c("F02", "please after (time)", ["what is the time please"], "time", None, []),
    c("F03", "okay ... please", ["okay conference forty two please"], "join:42", 42, [join(42)]),
    c("F04", "can you ... airlock", ["can you put me on airlock two"], "join:99", 99, [join(99)]),
    c("F05", "um before a number", ["um seventy five"], "join:75", 75, [join(75)],
      known="'um' is not in the grammar (it stole words; decision 2026-12-14): may be refused and retried, never a wrong action"),
    c("F06", "reset mic thanks", ["reset mic thanks"], "level:MicReset", None, ["asr_mic_reset.wav"]),
    c("F07", "i want to go to", ["i want to go to fifty"], "join:50", 50, [join(50)],
      known="'i'/'want' are not in the grammar (they stole 'one'/'higher'): may be refused and retried, never a wrong action"),
    c("F08", "filler, 1 s pause, command", ["can you <1000> join sixty one"], "join:61", 61, [join(61)]),
    c("F09", "hey ... volume up", ["hey volume up please"], "level:Up", None, ["asr_volume_up.wav"],
      known="'hey' is not in the grammar (it stole 'eighty'; decision 2026-12-14): may be refused and retried"),
    # a lone filler is refused ("Please repeat" or "I didn't get that": "thank" / "you" are not in the grammar) and retried
    c("F10", "filler only, then valid", ["thank you", "conference thirty six"], "join:36", 36, [join(36)]),
    c("F11", "thank you after leave", ["no conference thank you"], "leave", None, ["asr_disconnected.wav"]),
    # 2026-12-14: pause limits. mod_vosk holds an unfinished phrase ("conference thirty", "airlock") up to
    # endpoint-incomplete-ms (1800); with the +/-15 % human jitter, pauses up to 1500 ms must join the right conference.
    # 2000 / 2500 ms are beyond the limit: reported (KNOWN), to show where the limit is and what happens after it.
    *[c("Q%02d" % (i + 1), "pause %d ms inside 'conference thirty .. six'" % ms, ["conference thirty <%d> six" % ms],
        "join:36", 36, [join(36)], known=None if ms <= 1500 else "beyond endpoint-incomplete-ms (1800): shows the limit")
      for i, ms in enumerate((500, 1000, 1500, 1700, 2000, 2500))],
    *[c("Q%02d" % (i + 7), "pause %d ms inside 'airlock .. two'" % ms, ["airlock <%d> two" % ms],
        "join:99", 99, [join(99)], known=None if ms <= 1500 else "beyond endpoint-incomplete-ms (1800): shows the limit")
      for i, ms in enumerate((500, 1000, 1500, 1700, 2000, 2500))],
    c("Q13", "filler, 1000 ms pause, command", ["please <1000> join forty two"], "join:42", 42, [join(42)]),
    c("Q14", "filler, 2500 ms pause, command", ["please <2500> join forty two"], "join:42", 42, [join(42)]),
    c("Q15", "filler, 2500 ms pause, level command", ["can you <2500> reset headset"], "level:VolReset", None,
      ["asr_volume_reset.wav"]),
    c("Q16", "complete command, 1500 ms pause, please", ["join forty two <1500> please"], "join:42", 42, [join(42)]),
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
VOSK_CONF = r"C:\inetpub\SIPServer\conf\autoload_configs\vosk.conf.xml"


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
        self.records = []           # (time, event, uuid, file, playback status)
        self.error = None
        self.rec_dir = None         # 2026-12-14: write-only recording of each ASR channel of the case (levels)
        self.case_id = ""
        self.recs = {}              # uuid -> (path, time the recording was started)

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
                if self.rec_dir and uuid not in self.recs and name != "CHANNEL_HANGUP_COMPLETE":
                    path = os.path.join(self.rec_dir, "%s_%s.wav" % (self.case_id, uuid[:8])).replace("\\", "/")
                    self.recs[uuid] = (path, time.time())
                    threading.Thread(target=self._record, args=(uuid, path), daemon=True).start()
            if uuid not in self.uuids:
                return
            path = ev.get("Playback-File-Path", "")
            files = re.findall(r"([\w.-]+\.wav)", path.replace("\\", "/")) if path else []
            if name in ("PLAYBACK_START", "PLAYBACK_STOP"):
                for fn in files or [path[:60]]:
                    self.records.append((time.time(), name, uuid, fn, ev.get("Playback-Status", "")))
            elif name == "CHANNEL_HANGUP_COMPLETE":
                self.records.append((time.time(), name, uuid, "", ""))

    def _record(self, uuid, path):
        # what SIPServer sends to the matrix on this ASR channel (write direction only), at the channel rate
        cli("uuid_setvar %s RECORD_WRITE_ONLY true" % uuid)
        cli("uuid_record %s start %s" % (uuid, path))

    def reset(self):
        with self.lock:
            self.uuids.clear()
            self.records.clear()
            self.recs = {}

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

def add_babble(speech, folder, snr_db):
    """2026-12-14 (--noise SNR): hostile-site test. Each utterance gets continuous background babble - three other
    utterances of the run looped and mixed, snr_db below the speech's active level - for 0.3 s before the speech and
    3 s after it, so the listen never ends on clean silence. Also a noise-only file (8 s) for the "silent" attempts.
    Needs numpy. Returns ({ssml: noisy path}, noise-only path)."""
    import numpy as np, wave
    def rd(p):
        w = wave.open(p)
        return w.getframerate(), np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(float)
    def wr(p, sr, x):
        w = wave.open(p, "wb")
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
        w.writeframes(np.clip(x, -32768, 32767).astype("<i2").tobytes()); w.close()
    def active_rms(x, sr):
        fl = sr // 50
        f = x[: len(x) // fl * fl].reshape(-1, fl)
        p = (f ** 2).mean(1)
        return float(np.sqrt(p[p > p.max() / 1000].mean())) if len(p) and p.max() > 0 else 1.0
    paths = sorted(set(speech.values()))
    srs, clips = zip(*[rd(p) for p in paths])
    sr = srs[0]
    bed = np.zeros(sr * 60)
    rng = np.random.RandomState(14)
    for k in range(3):                                   # three overlapping talkers
        pos = rng.randint(0, sr)
        while pos < len(bed):
            c = clips[rng.randint(len(clips))]
            n = min(len(c), len(bed) - pos)
            bed[pos:pos + n] += c[:n]
            pos += n + rng.randint(sr // 10, sr // 2)
    bed /= active_rms(bed, sr)
    ref = np.median([active_rms(c, sr) for c in clips])
    out, off = {}, 0
    for ssml, p in speech.items():
        _, x = rd(p)
        head, tail = int(0.3 * sr), int(3.0 * sr)
        y = np.concatenate([np.zeros(head), x, np.zeros(tail)])
        n = len(y)
        if off + n > len(bed):
            off = 0
        y += bed[off:off + n] * active_rms(x, sr) * 10 ** (-snr_db / 20.0)
        off += n
        q = p[:-4] + "_babble%d.wav" % snr_db
        wr(q, sr, y)
        out[ssml] = q
    q = os.path.join(folder, "noise_only_babble%d.wav" % snr_db)
    wr(q, sr, bed[: 8 * sr] * ref * 10 ** (-snr_db / 20.0))
    return out, q

def speak(path):
    cli("bgapi originate aes67/endpoints/%s &playback(%s)" % (PORT_NAME, path.replace("\\", "/")))


# ── 2026-12-14: cutoffs, listen timing and levels of every reply ────────────────────────────────────────────────────
REPLY_LEVEL_DB = -17.7       # median active speech level of the reply prompts; beeps are set to it (SIPServer 1.22 / Communicator 3.1.43)
SPEECH_TOL_DB = 2.5
TONE_TOL_DB = 1.5
SILENT_LISTEN_MAX_S = 13.0   # 10 s window + no-input timeout 1 s + margin (was ~15.5 s)

def _wav(path):
    import array, wave
    w = wave.open(path)
    a = array.array("h", w.readframes(w.getnframes()))
    if w.getnchannels() > 1:
        a = a[::w.getnchannels()]
    return w.getframerate(), a

def _frames(a, sr):
    import math
    fl = sr // 50
    for i in range(0, len(a) - fl, fl):
        f = a[i:i + fl]
        yield f, math.sqrt(sum(x * x for x in f) / fl)

def _peak(f):
    """(frequency bin, share of the energy in it +/- 1 bin) by Goertzel over 300-1500 Hz in 50 Hz steps."""
    import math
    n = len(f)
    tot = sum(x * x for x in f) * n / 2.0 or 1.0
    best, kb, pw = 0.0, -9, []
    for k in range(6, 31):
        w = 2 * math.pi * k / n
        c, s1, s2 = 2 * math.cos(w), 0.0, 0.0
        for x in f:
            s1, s2 = x + c * s1 - s2, s1
        pw.append(s1 * s1 + s2 * s2 - c * s1 * s2)
    i = max(range(len(pw)), key=lambda j: pw[j])
    return i, sum(pw[max(0, i - 1): i + 2]) / tot

def _tonal_flags(frames):
    """A beep, not speech: > 85 % of the energy at one frequency, held (+/- 1 bin) into the next or previous frame. Vowels
    are peaky too but move from frame to frame (a purity-only test took up to half of the Callie digit frames for beeps)."""
    pk = [_peak(f) for f in frames]
    return [p > 0.85 and any(0 <= j < len(pk) and pk[j][1] > 0.85 and abs(pk[j][0] - k) <= 1 for j in (i - 1, i + 1))
            for i, (k, p) in enumerate(pk)]

def reply_windows(records):
    """[(start, stop, files, status, uuid)] for every reply played by the Communicator (not the dialplan's own files).
    FreeSWITCH reports each file of a multi-file playback ("tone!asr_conf_36.wav") as its own PLAYBACK_START/STOP, so
    files that follow each other within 0.35 s are joined into one reply; status is "done" only if every part finished."""
    files = []
    for t, ev, uuid, fn, *rest in records:
        st = rest[0] if rest else ""
        if not fn.endswith(".wav") or fn in DIALPLAN_FILES or fn == "asr_ready.wav":
            continue
        if ev == "PLAYBACK_START":
            files.append([t, None, fn, "", uuid])
        elif ev == "PLAYBACK_STOP":
            for f in files:
                if f[1] is None and f[2] == fn and f[4] == uuid:
                    f[1], f[3] = t, st
                    break
    out = []
    for f in sorted((f for f in files if f[1] is not None), key=lambda f: f[0]):
        if out and out[-1][4] == f[4] and f[0] - out[-1][1] < 0.35:
            o = out[-1]
            out[-1] = (o[0], f[1], o[2] + [f[2]], o[3] if o[3] not in ("", "done") else (f[3] or o[3]), o[4])
        else:
            out.append((f[0], f[1], [f[2]], f[3], f[4]))
    return out

def listen_times(records):
    """Seconds from the end of each "Ready" to the next reply prompt or hang-up (one per listen)."""
    out = []
    readies = [r[0] for r in records if r[1] == "PLAYBACK_STOP" and r[3] == "asr_ready.wav"]
    for t in readies:
        nxt = [r[0] for r in records if r[0] > t and ((r[1] == "PLAYBACK_START" and r[3].endswith(".wav")
               and r[3] not in DIALPLAN_FILES and r[3] != "asr_ready.wav") or r[1] == "CHANNEL_HANGUP_COMPLETE")]
        out.append(round(min(nxt) - t, 2) if nxt else None)
    return out

def reply_levels(esl, records):
    """Level of the beeps and the speech in each reply, from the write-only recording of its ASR channel."""
    import math
    out = []
    for start, stop, files, status, uuid in reply_windows(records):
        rec = esl.recs.get(uuid)
        if not rec or not os.path.exists(rec[0]):
            out.append({"files": files, "error": "no recording"})
            continue
        try:
            sr, a = _wav(rec[0])
        except Exception as e:
            out.append({"files": files, "error": "recording unreadable: %s" % e})
            continue
        # where the recording really started: uuid_record starts a moment after it is asked for, so the hang-up time minus
        # the recording's length is used (the time it was asked for put the window late and missed the 150 ms tone)
        hang = [r[0] for r in records if r[1] == "CHANNEL_HANGUP_COMPLETE" and r[2] == uuid]
        t0 = (hang[0] - len(a) / float(sr)) if hang else rec[1]
        i0, i1 = max(0, int((start - t0 - 0.15) * sr)), int((stop - t0 + 0.15) * sr)
        tone, speech = [], []
        loud = [(f, r) for f, r in _frames(a[i0:i1], sr) if r >= 32768 * 10 ** (-45 / 20.0)]
        for (f, r), t in zip(loud, _tonal_flags([f for f, _ in loud])):
            (tone if t else speech).append(r)
        db = lambda v: round(20 * math.log10(math.sqrt(sum(x * x for x in v) / len(v)) / 32768), 1) if v else None
        if speech:
            top = max(speech)
            speech = [x for x in speech if x > top / 31.6]
        out.append({"files": files, "status": status, "tone_db": db(tone), "speech_db": db(speech), "all_db": db(tone + speech),
                    "tone_frames": len(tone), "seconds": round(stop - start, 2)})
    return out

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
    if state.get("conf_row") and real_members(rows, state["conf_row"], state.get("p16")) and not state.get("allow_occupied"):
        raise SystemExit("STOP: %s is in '%s' and a real member has joined it - remove Phone_16 from that conference "
                         "in the dashboard, then run again with --only." % (PORT_NAME, state["conf_row"]))
    target = find_row(rows, case["conf"])
    if case["conf"] is not None:
        if target is None:
            res.update(status="SKIP", note="conference %s not in the matrix" % case["conf"])
            return res
        if real_members(rows, target, state.get("p16")) and not (target == state.get("conf_row") and state.get("p16")) \
                and not state.get("allow_occupied"):
            res.update(status="SKIP", note="'%s' has a real member - not joined" % target)
            return res
    before = cells_of(rows, target) if target else set()

    esl.reset()
    esl.case_id = case["id"]
    offset = os.path.getsize(EVENTS_LOG)
    t0 = time.time()
    http("POST", "/api/asrtest/injectport?port=" + PORT_NAME)
    spoken = 0
    busy_sent = False
    while time.time() - t0 < CASE_TIMEOUT_S and not esl.hung_up():
        n = esl.ready_count()
        if n > spoken:
            spoken = n
            if n <= len(plan) and plan[n - 1] is None and state.get("noise_only"):
                time.sleep(0.4)
                speak(state["noise_only"])          # a "silent" attempt on a noisy site: background only
            elif n <= len(plan) and plan[n - 1] is not None:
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
    # 2026-12-14: no reply cut off (FreeSWITCH Playback-Status "done", not "break"), silent listens end on time, and
    # the beeps and speech of every reply at the reply level
    recs = esl.snapshot()
    for start, stop, files, status, _u in reply_windows(recs):
        if status:
            check(status == "done", "reply %s played to the end (status %s)" % ("!".join(files), status))
    res["listen_s"] = listen_times(recs)
    for k, att in enumerate(case["attempts"]):
        if att is None and k < len(res["listen_s"]) and res["listen_s"][k] is not None:
            check(res["listen_s"][k] <= SILENT_LISTEN_MAX_S, "silent listen %d ended in %.1f s (<= %.0f s)" % (k + 1, res["listen_s"][k], SILENT_LISTEN_MAX_S))
    if esl.rec_dir:
        time.sleep(0.5)
        res["levels"] = reply_levels(esl, recs)
        for lv in res["levels"]:
            name = "!".join(lv["files"])
            if lv.get("error"):
                check(False, "level of %s: %s" % (name, lv["error"]))
                continue
            # 2026-12-14: information only. A write-only channel recording holds only the frames SIPServer wrote, so it can be
            # seconds shorter than the call and a time window cannot be placed reliably (it caught the "Ready" beep, or missed
            # the reply). Levels are proven by tools\asr-levels\prompt_levels.py (every prompt file and every minute of the
            # time), cutoffs by Playback-Status below, the lead-in tone by the playback order below.
            res["checks"].append("info level %s: tone %s dBFS, speech %s dBFS (recording, not judged)" % (name, lv["tone_db"], lv["speech_db"]))
            # every spoken part has the shared lead-in tone right before it (3.1.42 had a tone baked into each part)
            fl = lv["files"]
            for k, f in enumerate(fl):
                if f in ("asr_volume_up.wav", "asr_volume_dn.wav", "asr_prompt_tone.wav"):
                    continue
                check(k > 0 and fl[k - 1] == "asr_prompt_tone.wav", "lead-in tone before %s (reply %s)" % (f, name))

    # 2026-12-14: SIPServer's failsafe ring (00_asr.xml, %(200,200,400,450)) = Communicator did not end the call in time
    check(not any("400,450" in r[3] for r in recs if r[1] == "PLAYBACK_START"), "no failsafe ring (Communicator ended the call in time)")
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
    ap.add_argument("--no-record", action="store_true", help="no write-only recording of the ASR channel (no level checks)")
    ap.add_argument("--noise", type=int, default=None, metavar="SNR",
                    help="hostile site: continuous background babble SNR dB below the speech (e.g. 15 or 8; needs numpy)")
    ap.add_argument("--allow-occupied", action="store_true",
                    help="join conferences that have other members (devtest systems only - the test speech is heard there)")
    ap.add_argument("--vosk-conf", metavar="FILE",
                    help="run with this vosk.conf.xml (e.g. configs\\vosk.conf-pre-1.20.xml, as an upgraded site may have); "
                         "the live file is put back afterwards")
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
    noise_only = None
    if a.noise is not None:
        speech, noise_only = add_babble(speech, os.path.join(a.out, "speech"), a.noise)
        log("hostile mode: background babble %d dB below the speech, also during silent attempts" % a.noise)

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

    if not a.no_record:
        esl.rec_dir = os.path.join(run_dir, "rec")
        os.makedirs(esl.rec_dir, exist_ok=True)
    xp0 = crosspoints()
    port_ref = next(iter(xp0))                    # first entry = the port asked for (Phone_16)
    state = {"port_ref": port_ref, "port_rest": list(xp0[port_ref]), "conf_row": None, "p16": None,
             "allow_occupied": a.allow_occupied, "noise_only": noise_only}
    log("%s = %s, resting routes %s" % (PORT_NAME, port_ref, state["port_rest"]))
    if stand_in_leftovers(xp0, state):
        print("Not started: a route to %s is already on an ASR port: %s" % (PORT_NAME, xp0))
        return 2
    results = []
    live_conf = None
    try:
        if a.vosk_conf:                              # 2026-12-28: test with an older site file
            wanted = open(a.vosk_conf, "rb").read()
            live_conf = open(VOSK_CONF, "rb").read()
            open(os.path.join(run_dir, "vosk.conf.live.xml"), "wb").write(live_conf)
            open(VOSK_CONF, "wb").write(wanted)
            log("vosk.conf.xml = %s (live file saved in %s): %s" % (a.vosk_conf, run_dir, cli("reloadxml").strip()))
            time.sleep(2)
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
        if live_conf is not None:
            open(VOSK_CONF, "wb").write(live_conf)
            log("live vosk.conf.xml put back: %s" % cli("reloadxml").strip())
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
