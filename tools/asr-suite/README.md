# ASR pipeline suite

End-to-end test of voice commands on a live site: a stand-in beltpack (`Phone_16`) speaks synthesized commands through
the matrix, and the suite checks what SIPServer and Communicator did. It covers the recognised result, which prompt
files played, retries and too-many-tries, conference membership after a join, and that no crosspoint is left on ASR_Act or ASR_Hold.

Rebuilt on 2026-12-13 from `DebugLog-2026-11-18.md`. The earlier `t3141` / `t_final` scripts were lost. The silence and
too-many-tries cases X07-X11, which those scripts had dropped, are back in.

```
python -I asr_pipeline_suite.py --list                  # the 45 cases
python -I asr_pipeline_suite.py                         # whole suite, about 25-35 min
python -I asr_pipeline_suite.py --only V01,X07-X11      # some cases (the clean-up cases always run)
```

Run it as Administrator on the SIPServer/Communicator server (it uses `EngineCommandLine.exe`, the local event socket and
`asr_events.log`). It needs Python 3 and the Windows SAPI voices David / Zira. Results are written to
`C:\ProgramData\GERRAudio\AsrSuite\<timestamp>\` (`summary.txt`, `results.json`).

**Older site configuration (2026-12-28).** An upgrade keeps the site's `vosk.conf.xml`, so before a release also run the
pause and airlock cases with an old one. The live file is put back at the end; if a run is killed, copy
`vosk.conf.live.xml` from the results folder back and run `reloadxml`.

```
python -I asr_pipeline_suite.py --vosk-conf configs\vosk.conf-pre-1.20.xml --only V01,V09,V10,H06,P01-P05
```

| Group | Cases | What |
|---|---|---|
| V | V01-V14 | valid commands: numbers, phrasings, airlock aliases, pre vault, time, no conference / disconnect |
| L | L01-L06 | headset and mic up / down / reset |
| E | E01-E05 | invalid conference, not understood, no number, two commands in one phrase |
| R | R01-R03 | retries that recover |
| P | P01-P05 | 1 s pause inside a command (needs mod_vosk 2026-12-13 or later: the unfinished-phrase hold) |
| B | B01-B02 | short word right after a retry prompt: **known intermittent** (early empty listen) |
| X | X07-X11 | silence and too-many-tries |
| S | S01-S02 | ASR self-test; a second press while a request runs |
| C | C01-C03 | clean-up: reset headset, reset mic, no conference (always last) |
| O | O01 | voice "operator": only with `--include-operator`, because it pages the real operators |

A known fail is reported as `KNOWN` and does not fail the run.

## Safety on a live site
- It never joins a conference that has a real member (a beltpack, port or phone); that case is reported as `SKIP`.
- It stops if a real member joins the conference Phone_16 is in, because the test speech would be heard there.
- It won't start while an ASR request, a queue entry or an operator alert is active.
- An unexpected operator alert from Phone_16 is cleared at once and reported as a failure.
- It changes no configuration. It finishes with reset headset, reset mic, no conference and `clearstandins`.
- Run it when the intercom is quiet: each case holds an ASR channel for 10-45 s.
