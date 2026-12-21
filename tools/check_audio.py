"""check_audio.py - the audio module (td_py_audio.c) works in the firmware's MicroPython.

    python tools/check_audio.py PATH/TO/tdsim

Starts the simulated desktop (tools/tdsim.c), where the module has no sound
device (TD_AUDIO=off) and its clock runs silently, and runs a script that
schedules notes, drums and PCM the way apps do: the clock advances, notes
start and end on time, stop() drops what waits, 1024 notes can wait, and
a script gets ValueError for a wrong wave or rate. Then once more with
TD_AUDIO=wav:FILE, the backend that records what a sound card would have
played: an A (440 Hz sine) must come out as 440 Hz, unclipped, and the
file must be complete when the script ends. The script writes what it
saw; this fails on anything unexpected. Run by ctest.
"""
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PROBE = r'''import audio, json, time
from array import array
out = {}
try:
    out["device"] = audio.available()
    out["rate"] = audio.RATE
    t0 = audio.time()
    time.sleep_ms(300)
    out["clock"] = 250 <= audio.time() - t0 <= 450
    out["note"] = audio.note(60, 200)
    out["later"] = audio.note(64, 200, at=audio.time() + 600, wave="square", vol=0.3,
                              attack=1, decay=10, sustain=0.5, release=50)
    out["busy"] = [audio.busy()]
    time.sleep_ms(400)
    out["busy"].append(audio.busy())
    time.sleep_ms(600)
    out["busy"].append(audio.busy())
    for w in ("sine", "triangle", "square", "saw", "noise", "kick", "snare", "hat"):
        audio.note(40, 50, wave=w)
    out["pcm"] = [audio.play(array("h", [0, 1000, -1000] * 1600), rate=16000),
                  audio.play(bytes(6400), 8000, at=audio.time() + 1000)]
    out["playing"] = audio.busy()
    audio.stop()
    out["stopped"] = audio.busy()
    n = 0
    while audio.note(60, 10, at=audio.time() + 5000):
        n += 1
    out["queue"] = n
    audio.stop()
    out["volume"] = audio.volume(0.25)
    errors = []
    for bad in (lambda: audio.note(60, 10, wave="flute"), lambda: audio.play(bytes(10), rate=10)):
        try:
            bad()
        except Exception as e:
            errors.append(type(e).__name__)
    out["errors"] = errors
except Exception as e:

    out["error"] = "%s: %s" % (type(e).__name__, e)
with open("/root/audio_check.json", "w") as f:
    json.dump(out, f)
'''

RECORD = r'''import audio, time
audio.note(69, 400, wave="sine", vol=0.5, attack=5, decay=5, sustain=1, release=5)
audio.note(36, 150, at=audio.time() + 600, wave="kick", vol=0.8)
with open("/root/audio_rec.json", "w") as f:
    f.write("%s" % audio.available())
time.sleep_ms(1200)
'''

WANT = {
    "device": False,
    "rate": 44100,
    "clock": True,
    "note": True,
    "later": True,
    "busy": [2, 1, 0],
    "pcm": [True, True],
    "playing": 10,
    "stopped": 0,
    "queue": 1024,
    "volume": 0.25,
    "errors": ["ValueError", "ValueError"],
}

def run_probe(tdsim, work, name, env=None):
    return subprocess.run([str(tdsim), "wait=300", "key=Enter", "wait=1500", "type=py /root/%s\\r" % name,
                           "wait=4000", "shot"], cwd=work, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=120, env=env)


def check_recording(path):
    """What the WAV backend recorded: [problems]."""
    data = Path(path).read_bytes() if Path(path).exists() else b""
    if len(data) < 44 or data[:4] != b"RIFF" or data[8:16] != b"WAVEfmt ":
        return ["no WAV file was recorded"]
    size = struct.unpack("<I", data[40:44])[0]
    if size == 0 or size + 44 != len(data):
        return ["the WAV header was not completed when the script ended"]
    rate = struct.unpack("<I", data[24:28])[0]
    s = struct.unpack("<%dh" % (size // 2), data[44:44 + size])
    loud = [i for i, v in enumerate(s) if abs(v) > 1000]
    if not loud:
        return ["the recording is silent"]
    problems = []
    # the A: zero crossings over 0.2 s from its start
    a = s[loud[0] + rate // 20:loud[0] + rate // 4]
    crossings = sum(1 for x, y in zip(a, a[1:]) if x < 0 <= y)
    hz = crossings * rate / len(a)
    if not 430 <= hz <= 450:
        problems.append("the A sounded at %.0f Hz, not 440" % hz)
    if max(abs(v) for v in s) >= 32767:
        problems.append("the recording clips")
    tail = s[loud[0] + int(rate * 0.55):]
    if not any(abs(v) > 1000 for v in tail):
        problems.append("the kick drum 0.6 s later is missing")
    return problems


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    tdsim = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="audio-check-") as work:
        root = Path(work) / "tinydesk_fs" / "root"
        root.mkdir(parents=True)
        (root / "probe.py").write_text(PROBE, encoding="utf-8")
        env = dict(os.environ)
        env.pop("TD_AUDIO", None)
        run = run_probe(tdsim, work, "probe.py", env)
        result = root / "audio_check.json"
        if not result.exists():
            print(run.stdout[-3000:])
            sys.exit("check_audio: the probe did not run in the simulator (see the screen above)")
        got = json.loads(result.read_text(encoding="utf-8"))
        (root / "record.py").write_text(RECORD, encoding="utf-8")
        wav = Path(work) / "rec.wav"
        env["TD_AUDIO"] = "wav:" + str(wav)
        run_probe(tdsim, work, "record.py", env)
        rec_device = (root / "audio_rec.json").read_text() if (root / "audio_rec.json").exists() else None
        recorded = check_recording(wav)
    errors = []
    if rec_device != "True":
        errors.append("with TD_AUDIO=wav:FILE, available() should be True, got %r" % rec_device)
    errors += recorded
    if "error" in got:
        errors.append("the probe failed:\n" + got["error"])
    for key, want in WANT.items():
        if got.get(key) != want:
            errors.append("%s: want %r, got %r" % (key, want, got.get(key)))
    for e in errors:
        print("check_audio:", e)
    if errors:
        print("check_audio: if td_py_audio.c changed its names, regenerate ports/common/python/gen with tools/micropython/gen.sh")
        return 1
    print("check_audio: audio works: notes, drums and PCM keep time; a recorded A is 440 Hz")
    return 0

if __name__ == "__main__":
    sys.exit(main())
