"""
Volume and lead-in check for every ASR reply prompt, as SIPServer plays it (2026-12-14).

Each reply is checked the way it reaches the beltpack: the shared lead-in tone (asr_prompt_tone.wav) followed by the
prompt WAV(s). Checks per reply:
  level   active speech level (RMS of the 20 ms frames within 30 dB of the loudest, the tone excluded) within
          +/- TOLERANCE_DB of the median of all replies
  peak    no sample above -1 dBFS
  tone    the prompt file itself does NOT start with a tone any more (SIPServer 1.22: the tone is the shared prefix;
          a baked-in tone would now play twice), and the shared tone file is 50 ms silence + 150 ms 1 kHz at the reply
          level (-17.7 dBFS RMS) + 60 ms silence
  onset   the first word does not start inside the tone or right at the file start (>= 5 ms of quiet before it),
          so nothing is clipped
The time announcement is built by Communicator itself (GET api/asrtest/timeaudio?hhmm=HHMM, local only, 3.1.43+)
for every minute of the day (--time all) or a sample (--time sample, default), and checked the same way.

Usage (on the SIPServer/Communicator server):
    python -I prompt_levels.py                      # all reply prompts + a time sample
    python -I prompt_levels.py --time all           # every minute of the day (1440 builds, ~2 min)
    python -I prompt_levels.py --time none
    python -I prompt_levels.py --sounds D:\\SIPServer\\sounds\\custom
Exit code 0 when every check passes. Needs numpy.
"""
import argparse, json, math, os, re, sys, urllib.request, wave
import numpy as np

SOUNDS = r"C:\inetpub\SIPServer\sounds\custom"
OPTIONS = r"C:\inetpub\wwwroot\Configuration\AsrOptions.xml"
BASE = "http://localhost"
TOLERANCE_DB = 2.0
REPLY_LEVEL_DB = -17.7      # median active speech level of the reply prompts; beeps are set to it
PEAK_MAX_DBFS = -1.0

# PromptWavFiles element -> default file (Communicator AsrOptionsStore defaults); the site's AsrOptions.xml wins
PROMPTS = {
    "OperatorCalled": "theoperatorhasbeencalledbeep48k.wav", "InvalidConference": "asr_invalid_conference.wav",
    "SystemFault": "asr_system_fault.wav", "TooManyTries": "asr_too_many_tries.wav",
    "NotUnderstood": "asr_not_understood_retry.wav", "NoConference": "asr_disconnected.wav",
    "MicUp": "asr_mic_up.wav", "MicDn": "asr_mic_dn.wav", "VolumeReset": "asr_volume_reset.wav",
    "MicReset": "asr_mic_reset.wav", "JoinedConference": "asr_joining_conf.wav", "PleaseRepeat": "asr_please_repeat.wav",
}
EXTRA = ["asr_not_understood.wav"]          # first-try "I didn't get that, please try again" (TryRetry)


def read(path):
    w = wave.open(path)
    if w.getsampwidth() != 2:
        raise ValueError(f"{path}: not 16-bit PCM")
    x = np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(float)
    if w.getnchannels() > 1:
        x = x.reshape(-1, w.getnchannels()).mean(1)
    return w.getframerate(), x


def _peak(frame):
    s = np.abs(np.fft.rfft(frame)) ** 2
    k = int(s.argmax())
    return k, (s[max(0, k - 1): k + 2].sum() / s.sum() if s.sum() > 0 else 0.0)


def tonal_frames(fr):
    """Which 20 ms frames are a beep: one frequency holds > 85 % of the energy AND the same frequency (+/- 1 bin) holds in
    the next or previous frame (a steady tone). Vowels are peaky too, but their pitch and formants move frame to frame,
    so the first version (purity only, 60 %) took 25-55 % of the Callie digit frames for beeps."""
    pk = [_peak(f) if np.abs(f).max() > 300 else (-9, 0.0) for f in fr]
    out = []
    for i, (k, p) in enumerate(pk):
        steady = any(0 <= j < len(pk) and pk[j][1] > 0.85 and abs(pk[j][0] - k) <= 1 for j in (i - 1, i + 1))
        out.append(p > 0.85 and steady)
    return out


def tonal(frame):
    return _peak(frame)[1] > 0.85


def speech_db(x, sr):
    """Active speech level: 20 ms frames within 30 dB of the loudest speech frame; beeps (tonal frames, e.g. the lead-in
    tone or the beep at the end of the operator prompt) are left out."""
    fl = max(1, sr // 50)
    fr = x[: len(x) // fl * fl].reshape(-1, fl)
    fr = np.array([f for f, t in zip(fr, tonal_frames(fr)) if not t])
    if len(fr) == 0:
        return float("nan")
    p = (fr ** 2).mean(1)
    if p.max() <= 0:
        return float("nan")
    act = p[p > p.max() / 1000.0]
    return 10 * math.log10(act.mean() / 32768.0 ** 2)


def starts_with_tone(x, sr):
    """A baked-in lead-in: 1 kHz dominating 50-200 ms with quiet before it."""
    a, b = sr * 50 // 1000, sr * 200 // 1000
    if len(x) < b:
        return False
    seg = x[a:b]
    if np.abs(seg).max() < 2000 or np.abs(x[:a]).max() > 200:
        return False
    s = np.abs(np.fft.rfft(seg))
    k = int(round(1000 * len(seg) / sr))
    return s[max(0, k - 2): k + 3].sum() / (s.sum() + 1e-9) > 0.5


def onset_ms(x, sr):
    """First 5 ms window whose RMS is within 40 dB of the loudest 20 ms frame."""
    fl = max(1, sr // 50)
    fr = x[: len(x) // fl * fl].reshape(-1, fl)
    top = math.sqrt((fr ** 2).mean(1).max()) if len(fr) else 0
    w = max(1, sr // 200)
    for i in range(0, len(x) - w, w):
        if math.sqrt((x[i:i + w] ** 2).mean()) > top / 100:
            return i * 1000.0 / sr
    return None


def site_prompts(options):
    names = dict(PROMPTS)
    tone = "asr_prompt_tone.wav"
    try:
        xml = re.sub(r"<!--.*?-->", "", open(options, encoding="utf-8-sig").read(), flags=re.S)
        block = re.search(r"<PromptWavFiles>(.*?)</PromptWavFiles>", xml, re.S)
        xml = block.group(1) if block else ""
        for k in list(names) + ["PromptTone"]:
            m = re.search(rf"<{k}>\s*([^<]*?)\s*</{k}>", xml)
            if m and k == "PromptTone":
                tone = m.group(1)
            elif m:
                names[k] = m.group(1)
    except OSError:
        print(f"note: {options} not readable, using the built-in prompt names")
    return names, tone


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sounds", default=SOUNDS)
    ap.add_argument("--options", default=OPTIONS)
    ap.add_argument("--time", choices=["all", "sample", "none"], default="sample")
    ap.add_argument("--json", help="write the measurements here")
    a = ap.parse_args()

    names, tone_name = site_prompts(a.options)
    fails, rows = [], []

    tone_path = os.path.join(a.sounds, tone_name) if tone_name else None
    if not tone_path or not os.path.exists(tone_path):
        fails.append(f"shared tone {tone_path} missing")
    else:
        sr, t = read(tone_path)
        pk = 20 * math.log10(np.abs(t).max() / 32768)
        lead, tail = np.abs(t[: sr * 45 // 1000]).max(), np.abs(t[-sr * 55 // 1000:]).max()
        body = t[sr * 55 // 1000: sr * 195 // 1000]
        rms = 20 * math.log10(math.sqrt((body ** 2).mean()) / 32768)
        ok = abs(rms - REPLY_LEVEL_DB) < 0.5 and lead == 0 and tail == 0 and abs(len(t) / sr - 0.26) < 0.002 and starts_with_tone(t, sr)
        print(f"tone  {tone_name}: {len(t) / sr * 1000:.0f} ms, {rms:.1f} dBFS RMS, peak {pk:.1f} dBFS {'OK' if ok else 'FAIL'}")
        if not ok:
            fails.append(f"shared tone {tone_name} is not 50 ms silence + 150 ms 1 kHz at {REPLY_LEVEL_DB} dBFS RMS + 60 ms silence")

    files = sorted(f for f in os.listdir(a.sounds) if re.fullmatch(r"asr_conf_\d\d\.wav", f))
    files += sorted(set(names.values()) | set(EXTRA))
    for f in files:
        p = os.path.join(a.sounds, f)
        if not os.path.exists(p):
            fails.append(f"{f}: missing")
            continue
        sr, x = read(p)
        rows.append({"reply": f, "sr": sr, "speech_db": speech_db(x, sr), "peak_db": 20 * math.log10(max(1, np.abs(x).max()) / 32768),
                     "baked_tone": starts_with_tone(x, sr), "onset_ms": onset_ms(x, sr), "ms": len(x) * 1000 / sr,
                     "start_db": 20 * math.log10(max(1.0, math.sqrt((x[: max(1, sr // 500)] ** 2).mean())) / 32768)})

    if a.time != "none":
        minutes = range(1440) if a.time == "all" else [0, 1, 9, 15, 59, 75, 135, 555, 615, 721, 795, 915, 1275, 1335, 1439]
        for m in minutes:
            hhmm = f"{m // 60:02d}{m % 60:02d}"
            try:
                with urllib.request.urlopen(f"{BASE}/api/asrtest/timeaudio?hhmm={hhmm}", timeout=10) as r:
                    j = json.loads(r.read().decode())
            except Exception as e:
                fails.append(f"time {hhmm}: api/asrtest/timeaudio failed ({e}) - Communicator 3.1.43 or later needed")
                break
            sr, x = read(j["path"])
            rows.append({"reply": f"time {hhmm[:2]}:{hhmm[2:]}", "sr": sr, "speech_db": speech_db(x, sr),
                         "peak_db": 20 * math.log10(max(1, np.abs(x).max()) / 32768), "baked_tone": starts_with_tone(x, sr),
                         "onset_ms": onset_ms(x, sr), "ms": len(x) * 1000 / sr})
            try:
                os.remove(j["path"])
            except OSError:
                pass

    levels = [r["speech_db"] for r in rows if not r["reply"].startswith("time") and not math.isnan(r["speech_db"])]
    med = float(np.median(levels)) if levels else float("nan")
    for r in rows:
        why = []
        if math.isnan(r["speech_db"]) or abs(r["speech_db"] - med) > TOLERANCE_DB:
            why.append(f"level {r['speech_db']:.1f} dBFS ({r['speech_db'] - med:+.1f} dB from the median)")
        if r["peak_db"] > PEAK_MAX_DBFS + 0.05:
            why.append(f"peak {r['peak_db']:.1f} dBFS")
        if r["baked_tone"]:
            why.append("starts with its own tone (would play twice)")
        if r["onset_ms"] is None:
            why.append("no speech found")
        elif r.get("start_db", -99) > -30:
            why.append(f"starts loud ({r['start_db']:.0f} dBFS in the first 2 ms): the first word may be cut")
        r["result"] = "FAIL: " + "; ".join(why) if why else "PASS"
        if why:
            fails.append(f"{r['reply']}: " + "; ".join(why))

    times = [r for r in rows if r["reply"].startswith("time")]
    others = [r for r in rows if not r["reply"].startswith("time")]
    print(f"replies: {len(others)} prompt files, {len(times)} time announcements; median speech {med:.1f} dBFS, tolerance +/-{TOLERANCE_DB} dB")
    for grp, sel in (("prompts", others), ("time", times)):
        if sel:
            lv = [r["speech_db"] for r in sel]
            print(f"  {grp:8} speech {min(lv):.1f} .. {max(lv):.1f} dBFS, peak max {max(r['peak_db'] for r in sel):.1f} dBFS, "
                  f"first word at {min(r['onset_ms'] or 0 for r in sel):.0f}-{max(r['onset_ms'] or 0 for r in sel):.0f} ms")
    for r in others:
        if r["result"] != "PASS" or not r["reply"].startswith("asr_conf_"):
            print(f"  {r['reply']:38} {r['speech_db']:6.1f} dBFS  peak {r['peak_db']:5.1f}  onset {r['onset_ms'] or 0:4.0f} ms  {r['result']}")
    if a.json:
        json.dump({"median_db": med, "rows": rows, "fails": fails}, open(a.json, "w"), indent=1)
    print("ALL PASS" if not fails else f"{len(fails)} FAILED:\n  " + "\n  ".join(fails[:40]))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
