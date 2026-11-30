"""
ASR end-to-end test without a beltpack (SIPServer + Communicator + Vosk on the same server).

Proves, from the server alone, that speech gets through the whole ASR chain and is recognised:

  1. Communicator's ASR self-test with its normal 1 kHz tone (must PASS, ~-30 dBFS): the matrix path is open.
  2. Same self-test with synthesized speech swapped in for the tone: SIPServer plays it on ASR_Hold, the matrix
     routes ASR_Hold -> ASR_Act_1/2, SIPServer records each ASR_Act channel
     (SIPServer TX -> Dante card -> matrix -> Dante card -> SIPServer RX). The tone file is always restored.
  3. Each recording sent to the Vosk server the way mod_vosk sends it (16 kHz, site grammar from vosk.conf.xml).
  4. Each recording played into a SIPServer loopback call running play_and_detect_speech with mod_vosk
     (the dialplan's ASR app), at 48 kHz like an AES67 channel.

Usage (as Administrator, on the SIPServer machine; Python 3, no extra packages):
    python -I asr_e2e_test.py [--phrase "conference thirty six"] [--out <folder>]
Exit code 0 when every step recognises the phrase.

Notes / gotchas found while building it (30 Nov 2026):
  - The self-test plays its file for only ~2.2 s and starts it right after setting the crosspoint; the matrix
    takes a variable moment to connect. Usable window ~0.25-1.7 s into the file: the phrase starts 0.4 s in
    (0.25 s clipped "con-" on one channel or the other; 0.6 s cut off "six").
  - mod_vosk assumes 48 kHz input. Loopback calls default to L16/8000, and mod_loopback reads
    loopback_initial_codec before it applies originate {vars}: it is set as a GLOBAL variable for the test
    and cleared afterwards.
  - Backslashes in a loopback dial string are eaten (\\s -> s), so the feed file is placed in the sound prefix
    folder and played by name, then deleted.
  - The self-test refuses to run ("busy") while an ASR session is active or a beltpack is parked on hold.
  - KNOWN LIMITATION: because of that fixed ~2.2 s window and the variable crosspoint delay, step 2 clips the
    phrase differently on each run (start or end, one channel or the other), so steps 3-4 on the LOOP recordings
    are not a reliable pass/fail yet. Full-phrase recognition through the loop was achieved on both channels on
    30 Nov (manual runs 14:34-14:38). The "clean" rows (synthesized file straight into Vosk / mod_vosk) are reliable.
    Fix: give Communicator's api/asrtest/selftest an optional play duration (e.g. ?toneMs=4000) - see DebugLog TODO 18.
  - Steps 1 and 3-4 "clean" are safe to run any time; step 2 swaps Communicator's tone file for ~10 s (restored).
"""
import argparse, array, hashlib, json, os, re, shutil, socket, struct, subprocess, sys, time, urllib.request, wave

CLI = r"C:\inetpub\SIPServer\EngineCommandLine.exe"          # SIPServer's fs_cli
LOG = r"C:\inetpub\SIPServer\log\freeswitch.log"
VOSK_CONF = r"C:\inetpub\SIPServer\conf\autoload_configs\vosk.conf.xml"
QUEUE = r"C:\ProgramData\GERRAudio\Communicator\asr-queue"    # Communicator ASR folder (self-test files)
TONE = os.path.join(QUEUE, "selftest_tone_1k.wav")
SELFTEST_URL = "http://localhost/api/asrtest/selftest"
VOSK = ("127.0.0.1", 2700)
FEED_NAME = "zz_asr_e2e_feed.wav"
CHANNELS = ("ASR_Act_1", "ASR_Act_2")


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def cli(cmd):
    return subprocess.run([CLI, "-x", cmd], capture_output=True, text=True, timeout=60).stdout.strip()


def selftest():
    req = urllib.request.Request(SELFTEST_URL, data=b"", method="POST")
    with urllib.request.urlopen(req, timeout=90) as r:
        return json.load(r)["result"]


def read_wav(path):
    w = wave.open(path)
    assert w.getsampwidth() == 2 and w.getnchannels() == 1, path + ": need 16-bit mono"
    return w.getframerate(), w.readframes(w.getnframes())


def write_wav(path, rate, frames):
    w = wave.open(path, "wb")
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate); w.writeframes(frames); w.close()


def make_speech(phrase, out):
    """48 kHz mono speech via Windows SAPI, starting 0.4 s in (self-test plays only ~2.2 s, see notes)."""
    raw = os.path.join(out, "speech_raw.wav")
    ps = ("Add-Type -AssemblyName System.Speech; $s=New-Object System.Speech.Synthesis.SpeechSynthesizer; $s.Rate=2; "
          "$f=New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(48000,"
          "[System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,[System.Speech.AudioFormat.AudioChannel]::Mono); "
          f"$s.SetOutputToWaveFile('{raw}',$f); $s.Speak('{phrase}'); $s.Dispose()")
    subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True)
    rate, fr = read_wav(raw)
    a = array.array("h", fr)
    start = next((i for i, x in enumerate(a) if abs(x) > 300), 0)          # first clearly audible sample
    a = a[max(0, start - rate // 20):]          # keep 50 ms before it: trimming at it clipped the soft "c" of "conference"
    end = max((i for i, x in enumerate(a) if abs(x) > 300), default=0)
    a = a[:end + rate // 20]
    path = os.path.join(out, "speech.wav")
    write_wav(path, rate, bytes(2 * (rate * 2 // 5)) + a.tobytes())   # 0.4 s lead-in
    dur = 0.4 + len(a) / rate
    if dur > 1.7:
        log(f"WARNING: phrase is {dur:.2f} s; the self-test plays ~2.2 s, the end may be cut")
    return path


def loop_through_matrix(speech, out):
    """Self-test with the speech file in place of the tone; returns {channel: recording path}."""
    backup = os.path.join(out, "selftest_tone_1k.orig.wav")
    shutil.copyfile(TONE, backup)
    h = hashlib.md5(open(TONE, "rb").read()).hexdigest()
    try:
        shutil.copyfile(speech, TONE)
        result = selftest()
    finally:
        shutil.copyfile(backup, TONE)
        restored = hashlib.md5(open(TONE, "rb").read()).hexdigest() == h
        log(f"tone file restored: {restored}")
    recs = {}
    for ch in CHANNELS:
        dst = os.path.join(out, f"loop_{ch}.wav")
        shutil.copyfile(os.path.join(QUEUE, f"selftest_{ch}.wav"), dst)
        recs[ch] = dst
    return result, recs


def ws_frame(op, data):
    m = os.urandom(4)
    n = len(data)
    h = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else bytes([0xFE]) + struct.pack(">H", n))
    return h + m + bytes(b ^ m[i % 4] for i, b in enumerate(data))


def vosk_direct(path, grammar):
    """Send a recording to the Vosk server like mod_vosk: config + grammar, 20 ms frames at 16 kHz, eof."""
    rate, fr = read_wav(path)
    a = array.array("h", fr)
    step = rate // 16000
    if step > 1:
        a = array.array("h", [int(sum(a[i:i + step]) / step) for i in range(0, len(a) - step + 1, step)])
    pcm = a.tobytes()
    s = socket.create_connection(VOSK, timeout=10)
    s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
              b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n")
    if b"101" not in s.recv(4096):
        raise RuntimeError("Vosk WebSocket upgrade failed")
    s.sendall(ws_frame(1, ('{"config":{"sample_rate":16000,"min_confidence":0.75,"vad_mode":3,'
                           '"speech_complete_timeout":1500,"grammar":[%s]}}' % grammar).encode()))
    s.settimeout(0.05)
    buf, texts = b"", []
    for i in range(0, len(pcm), 640):
        s.sendall(ws_frame(2, pcm[i:i + 640]))
        try:
            buf += s.recv(65536)
        except socket.timeout:
            pass
    s.sendall(ws_frame(1, b'{"eof":1}'))
    time.sleep(0.5)
    try:
        buf += s.recv(65536)
    except socket.timeout:
        pass
    s.sendall(ws_frame(8, b"")); s.close()
    while len(buf) >= 2:                         # parse server frames (unmasked)
        n, o = buf[1] & 0x7F, 2
        if n == 126:
            n, o = struct.unpack(">H", buf[2:4])[0], 4
        if len(buf) < o + n:
            break
        texts.append(buf[o:o + n].decode(errors="replace"))
        buf = buf[o + n:]
    finals = [re.search(r'"text"\s*:\s*"([^"]*)"', t).group(1) for t in texts if '"text"' in t]
    finals = [f for f in finals if f]
    return " ".join(finals)


def mod_vosk(path, sound_dir):
    """Play a recording into a loopback call running play_and_detect_speech (mod_vosk) at 48 kHz."""
    rate, fr = read_wav(path)
    feed = os.path.join(sound_dir, FEED_NAME)
    write_wav(feed, rate, bytes(2 * rate * 2) + fr + bytes(2 * rate * 3))
    offset = os.path.getsize(LOG)
    try:
        cli("originate {origination_caller_id_number=asr_e2e_test}loopback/playback:%s/default/inline "
            "'play_and_detect_speech:silence_stream://12000 detect:vosk default,"
            "log:CRIT ASR_E2E result=[${detect_speech_result}]' inline" % FEED_NAME)
        time.sleep(11)
    finally:
        try:
            os.remove(feed)
        except OSError:
            pass
    with open(LOG, "rb") as f:
        f.seek(offset)
        new = f.read().decode(errors="replace")
    codec = sorted(set(re.findall(r"setup codec (L16/\d+)", new)))
    # the result is multi-line JSON (return-json=1) whose word list contains "}]": take the first "text" after it
    pos = new.find("ASR_E2E result=[{")
    m = re.search(r'"text"\s*:\s*"([^"]*)"', new[pos:pos + 8000]) if pos >= 0 else None
    text = m.group(1) if m else ""
    forced = re.search(r"forced final: '([^']*)'", new)
    return text or (forced.group(1) if forced else ""), codec


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--phrase", default="conference thirty six")
    ap.add_argument("--out", default=os.path.join(os.environ.get("TEMP", "."), "asr_e2e"))
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    want = args.phrase.lower()
    ok = True

    log("1. self-test with the 1 kHz tone (matrix path)")
    base = selftest()
    log("   " + base)
    if base.count("PASS") != len(CHANNELS):
        log("   matrix path not open (FAIL/busy): fix that first (Dante subscriptions, matrix monitors)")
        return 2

    log(f"2. synthesized '{args.phrase}' through ASR_Hold -> ASR_Act_1/2")
    speech = make_speech(args.phrase, args.out)
    res, recs = loop_through_matrix(speech, args.out)
    log("   " + res)

    grammar = " ".join(re.search(r"<grammar><!\[CDATA\[(.*?)\]\]>", open(VOSK_CONF).read(), re.S).group(1).split())
    log("3. Vosk server (as mod_vosk sends it, site grammar)")
    for name, p in [("clean", speech)] + list(recs.items()):
        t = vosk_direct(p, grammar)
        ok &= (t == want)
        log(f"   {name:10s} -> '{t}' {'OK' if t == want else 'MISMATCH'}")

    sound_dir = cli("global_getvar sound_prefix").replace("/", "\\")
    log("4. mod_vosk in SIPServer (loopback call, play_and_detect_speech, 48 kHz)")
    cli("global_setvar loopback_initial_codec=L16@48000h")
    try:
        for name, p in [("clean", speech)] + list(recs.items()):
            t, codec = mod_vosk(p, sound_dir)
            ok &= (t == want)
            log(f"   {name:10s} -> '{t}' {'OK' if t == want else 'MISMATCH'}  (codec {','.join(codec)})")
    finally:
        cli("global_setvar loopback_initial_codec=")
        log("   loopback_initial_codec cleared")

    log("RESULT: " + ("PASS - speech recognised end to end" if ok else "FAIL - see above") + f"  (files: {args.out})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
