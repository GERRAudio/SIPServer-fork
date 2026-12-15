"""
Start-of-reply check, end to end (2026-12-14): is the beginning of each reply (lead-in tone and first word) intact where it
reaches a listener?

One call is opened on the stand-in port (Phone_16) and what it RECEIVES from the matrix is recorded. In that same call each
command is played into the port (uuid_broadcast) after a button press (api/asrtest/injectport), exactly as the suite does.
Afterwards every expected reply is located in the recording by cross-correlating its envelope with the reply as SIPServer
plays it (350 ms silence + asr_prompt_tone.wav + prompt WAV), and its first 300 ms are compared:
  tone      the lead-in tone is present at the expected level (no lost first 150 ms)
  onset     the envelope of the first 300 ms after the tone correlates with the file (>= 0.8) and has >= 70 % of its energy
The time announcement is built per request, so only its tone and a speech onset right after it are checked.

Limit: Phone_16 is a wired AES67 port. This proves the path up to the matrix output; a wireless beltpack's own link and
echo canceller can still clip a start (the lead-in tone exists for that) and cannot be measured from here.

Usage (as Administrator on the server; the ASR channels must be idle; needs numpy):
    python -I onset_check.py [--voice David] [--out D:\\onset]
Exit code 0 when every reply passes.
"""
import argparse, json, math, os, subprocess, sys, time, urllib.request, uuid, wave
import numpy as np

CLI = r"C:\inetpub\SIPServer\EngineCommandLine.exe"
SOUNDS = r"C:\inetpub\SIPServer\sounds\custom"
BASE = "http://localhost"
PORT = "Phone_16"
CASES = [("conference thirty six", "asr_conf_36.wav"), ("reset headset", "asr_volume_reset.wav"),
         ("conference forty two", "asr_conf_42.wav"), ("reset mic", "asr_mic_reset.wav"),
         ("what time is it", None), ("no conference", "asr_disconnected.wav")]


def cli(cmd):
    return subprocess.run([CLI, "-x", cmd], capture_output=True, text=True, timeout=60).stdout.strip()


def http(method, path):
    req = urllib.request.Request(BASE + path, data=(b"" if method == "POST" else None), method=method)
    with urllib.request.urlopen(req, timeout=30) as r:
        return r.read().decode("utf-8", "replace")


def rd(p):
    w = wave.open(p)
    x = np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(float)
    if w.getnchannels() > 1:
        x = x.reshape(-1, w.getnchannels())[:, 0]
    return w.getframerate(), x


def to48(sr, x):
    if sr == 48000:
        return x
    n = int(round(len(x) * 48000 / sr))
    return np.interp(np.linspace(0, len(x) - 1, n), np.arange(len(x)), x)


def env(x, sr=48000, ms=5):
    fl = sr * ms // 1000
    f = x[: len(x) // fl * fl].reshape(-1, fl)
    return np.sqrt((f ** 2).mean(1))


def synth(text, path, voice):
    ps = ("Add-Type -AssemblyName System.Speech; $s=New-Object System.Speech.Synthesis.SpeechSynthesizer; "
          "$v=$s.GetInstalledVoices()|ForEach-Object{$_.VoiceInfo.Name}|Where-Object{$_ -like '*%s*'}|Select-Object -First 1; $s.SelectVoice($v); "
          "$f=New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(48000,[System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,[System.Speech.AudioFormat.AudioChannel]::Mono); "
          "$s.SetOutputToWaveFile('%s',$f); $s.Speak('%s'); $s.Dispose()" % (voice, path, text))
    subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True)


def idle():
    s = json.loads(http("GET", "/api/asrtest/status"))
    return all(p["idle"] for p in s["pool"]) and s["queueDepth"] == 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--voice", default="David")
    ap.add_argument("--out", default=os.path.join(os.environ.get("TEMP", "."), "onset_check"))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    if not idle():
        print("ASR busy - not started"); return 2
    speech = []
    for i, (text, _) in enumerate(CASES):
        p = os.path.join(a.out, "say_%d.wav" % i)
        if not os.path.exists(p):
            synth(text, p, a.voice)
        speech.append(p.replace("\\", "/"))
    rec = os.path.join(a.out, "phone16_rx.wav").replace("\\", "/")
    u = str(uuid.uuid4())
    print(cli("originate {origination_uuid=%s,origination_caller_id_number=onsetcheck}aes67/endpoints/%s &park()" % (u, PORT)))
    time.sleep(1.0)
    cli("uuid_setvar %s RECORD_READ_ONLY true" % u)
    print(cli("uuid_record %s start %s" % (u, rec)))
    t0 = time.time()
    marks = []
    try:
        for i, (text, reply) in enumerate(CASES):
            http("POST", "/api/asrtest/injectport?port=" + PORT)
            time.sleep(4.0)                                       # transfer + beep + "Ready"
            cli("uuid_broadcast %s %s aleg" % (u, speech[i]))
            marks.append(time.time() - t0)
            for _ in range(60):                                   # reply + clean-up
                time.sleep(0.5)
                if idle():
                    break
            time.sleep(1.5)
    finally:
        cli("uuid_record %s stop %s" % (u, rec))
        cli("uuid_kill %s" % u)
        try:
            http("POST", "/api/asrtest/clearstandins")
        except Exception:
            pass
    time.sleep(1.0)
    sr, x = rd(rec)
    x = to48(sr, x)
    E = env(x)
    tsr, tone = rd(os.path.join(SOUNDS, "asr_prompt_tone.wav"))
    tone = to48(tsr, tone)
    fails = []
    for i, (text, reply) in enumerate(CASES):
        lo = int((marks[i]) * 200)                              # 5 ms frames
        hi = int((marks[i + 1] if i + 1 < len(marks) else len(x) / 48000.0) * 200)
        seg = E[lo:hi]
        if reply:
            rsr, r = rd(os.path.join(SOUNDS, reply))
            ref = np.concatenate([tone, to48(rsr, r)])
        else:
            ref = np.concatenate([tone, np.zeros(48000)])
        R = env(ref)
        if len(seg) < len(R):
            fails.append("%s: reply not in the recording" % text); continue
        # locate by normalised envelope correlation
        best, at = -1, 0
        for k in range(0, len(seg) - len(R) + 1):
            w = seg[k:k + len(R)]
            c = np.corrcoef(w, R)[0, 1] if w.std() > 0 else 0
            if c > best:
                best, at = c, k
        tone_n = len(env(tone))
        got_tone = seg[at + 10: at + 40]                         # 50-200 ms: the tone
        t_db = 20 * math.log10(max(1e-9, np.sqrt((got_tone ** 2).mean())) / 32768)
        on = seg[at + tone_n: at + tone_n + 60]                  # first 300 ms after the tone
        ref_on = R[tone_n: tone_n + 60]
        if reply:
            c_on = np.corrcoef(on, ref_on)[0, 1] if on.std() > 0 and ref_on.std() > 0 else 0
            # energy of the first 300 ms relative to the whole reply, received vs file (the matrix may change the level)
            body, ref_body = seg[at + tone_n: at + len(R)], R[tone_n:]
            rel = (on ** 2).sum() / max(1e-9, (body ** 2).sum())
            ref_rel = (ref_on ** 2).sum() / max(1e-9, (ref_body ** 2).sum())
            e_ratio = rel / max(1e-9, ref_rel)
            ok = c_on >= 0.8 and e_ratio >= 0.7 and t_db > -40
        else:
            c_on, e_ratio = float("nan"), float("nan")
            ok = t_db > -40 and on.max() > 32768 * 10 ** (-40 / 20)
        print("%-24s match %.2f  tone %.1f dBFS  onset corr %.2f  onset energy x%.2f  %s" % (
            text, best, t_db, c_on, e_ratio, "PASS" if ok else "FAIL"))
        if not ok:
            fails.append(text)
    print("recording:", rec)
    print("ALL PASS" if not fails else "FAILED: " + ", ".join(fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
