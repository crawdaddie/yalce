import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time
import wave

here = Path(__file__).resolve().parent
project = here.parents[1]
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    keys = root / "keys.so"
    subprocess.run(["cc", "-shared", "-fPIC", here / "test_keys.c", "-lSDL3", "-lsoundio", "-o", keys], check=True)
    rate = 16000
    samples = [(1 + i % 1024, -i % 256) for i in range(10 * rate)]
    samples[2] = (-1, 0)  # Crossing just past the first frame.
    with wave.open(str(root / "input file.wav"), "wb") as file:
        file.setparams((2, 2, rate, 0, "NONE", ""))
        file.writeframes(b"".join(struct.pack("<hh", *pair) for pair in samples))

    env = dict(os.environ, XDG_STATE_HOME=tmp, LD_PRELOAD=str(keys), SDL_AUDIO_DRIVER="invalid",
               SDL_VIDEO_DRIVER="dummy", EDIT_KEYS="+klHH:w base.wav\rP........P........q")
    start = time.monotonic_ns()
    log = subprocess.check_output(
        [here / "edit", "input file.wav"], cwd=root, timeout=5, text=True,
        env=env)
    print(f"First frame {(int(log.split('first ')[1].split()[0]) - start) / 1e6:.1f} ms")
    assert "layout 2" in log
    data = (root / "base.wav").read_bytes()
    offset = data.index(b"data") + 8
    audio = list(struct.iter_unpack("<ff", data[offset:]))
    mix = list(struct.iter_unpack("<dd", (root / "playback.raw").read_bytes()))
    live = [pair for pair in mix if any(pair)]
    # Replaying should render exactly the selection at device rate.
    ratio = 48000 // rate
    assert len(live) == len(audio) * ratio * 2, len(live)
    for actual, expected in zip(live[::ratio], audio * 2, strict=True):
        assert all(math.isclose(a, b, abs_tol=1e-10) for a, b in zip(actual, expected))
    # At 2x zoom a fine step covers 1% of the visible five seconds.
    step = len(samples) // 2 // 100
    assert audio == [(l / 32768, r / 32768) for l, r in samples[rate-step:rate+step]], len(audio)
    # Check native argument handling, selection and playback against the JIT.
    (root / "playback.raw").unlink()
    start = time.monotonic_ns()
    log = subprocess.check_output(
        [here / "build/editor", "input file.wav"], cwd=root, timeout=5, text=True,
        env={**env, "EDIT_KEYS": env["EDIT_KEYS"].replace("base.wav", "native.wav")})
    print(f"Native first frame {(int(log.split('first ')[1].split()[0]) - start) / 1e6:.1f} ms")
    assert (root / "native.wav").read_bytes()[offset:] == data[offset:]
    native = struct.iter_unpack("<dd", (root / "playback.raw").read_bytes())
    assert [pair for pair in native if any(pair)] == live

    # Holding + for three steps and - for two must match a single zoom in.
    for layout in ({}, {"EDIT_KEYPAD": "1"}, {"EDIT_DIRECT_PLUS": "1"}):
        subprocess.run([here / "edit", "input file.wav"], cwd=root, timeout=5,
                       env={**env, "EDIT_KEYS": "+++--klHH:w other.wav\rq", **layout}, check=True)
        other = root / "other.wav"
        assert other.read_bytes()[offset:] == data[offset:], layout
        other.unlink()
    # At sample zoom, a nearby crossing must not swallow a single-frame step.
    env["EDIT_KEYS"] = "+" * 12 + "L:w single.wav\rq"
    subprocess.run([here / "edit", "input file.wav"], cwd=root, env=env, timeout=5,
                   check=True, stdout=subprocess.PIPE)
    single = root / "single.wav"
    assert len(single.read_bytes()[offset:]) == struct.calcsize("<ff")
    single.unlink()
    monitor = root / "playback.raw"
    monitor.unlink()
    env["EDIT_KEYS"] = "r..........r:w export.wav\ru:w empty.wav\rq"
    subprocess.run([here / "edit"], cwd=root, env=env, timeout=5, check=True, stdout=subprocess.PIPE)
    take, = root.glob("take-*.wav")
    assert take.stat().st_size > 1024
    exported = root / "export.wav"
    assert exported.read_bytes()[offset:] == take.read_bytes()[offset:]
    assert not (root / "empty.wav").exists()

    data = take.read_bytes()
    assert monitor.exists() and monitor.stat().st_size > 0, "missing engine monitor"
    monitor.unlink()
    assert struct.unpack_from("<HHI", data, data.index(b"fmt ") + 8) == (3, 2, 48000)
    take.unlink()

    def pcm(file):
        data = file.read_bytes()
        return data[data.index(b"data") + 8:]

    for keys, start, end in (("k", 0, len(samples)), ("+klHH", rate-step, rate+step)):
        dest = root / "normalized.wav"
        commands = keys + ":normalize\r" + ("c" if start else "") + "g:w normalized.wav\rq"
        subprocess.run([here / "edit", "input file.wav"], cwd=root, timeout=5,
                       env={**env, "EDIT_KEYS": commands}, check=True, stdout=subprocess.PIPE)
        peak = max(abs(value) for pair in samples[start:end] for value in pair)
        for i, actual in enumerate(struct.iter_unpack("<ff", pcm(dest))):
            divisor = peak if start <= i < end else 32768
            assert all(math.isclose(a, b / divisor, rel_tol=1e-7)
                       for a, b in zip(actual, samples[i])), (keys, i, actual, samples[i], divisor)
        assert len(pcm(dest)) == len(samples) * struct.calcsize("<ff")
        dest.unlink()

    lo, hi = rate - step, rate + step
    selected = samples[lo:hi]
    fade_frames = rate // 100
    cases = (
        ("gain -6", "", [(l * 10**(-6/20), r * 10**(-6/20)) for l, r in samples]),
        ("reverse", "", samples[::-1]),
        ("trim", "+klHH", selected),
        ("silence", "+klHH", samples[:lo] + [(0, 0)] * len(selected) + samples[hi:]),
    )
    for name in ("fadein", "fadeout"):
        faded = []
        for i, (left, right) in enumerate(selected):
            edge = i if name == "fadein" else len(selected) - i - 1
            gain = min(1, edge / (fade_frames - 1))
            faded.append((left * gain, right * gain))
        cases += ((name + " 10ms", "+klHH", samples[:lo] + faded + samples[hi:]),)

    for command, keys, expected in cases:
        commands = f"{keys}:{command}\rcg:w edited.wav\rq"
        subprocess.run([here / "build/editor", "input file.wav"], cwd=root, timeout=5,
                       env={**env, "EDIT_KEYS": commands}, check=True, stdout=subprocess.PIPE)
        dest = root / "edited.wav"
        for actual, pair in zip(struct.iter_unpack("<ff", pcm(dest)), expected, strict=True):
            assert all(math.isclose(a, b / 32768, rel_tol=1e-7)
                       for a, b in zip(actual, pair)), (command, actual, pair)
        dest.unlink()

    log = subprocess.check_output([here / "build/editor", "input file.wav"], cwd=root,
                                  timeout=5, text=True, env={**env, "EDIT_KEYS": ":stats\rq"})
    rms = math.sqrt(sum(l*l + r*r for l, r in samples) / (2 * len(samples))) / 32768
    assert f"10.000 s | Peak 0.031 | RMS {rms:.3f} | Clipped samples 0" in log

    grid = list(range(0, len(samples), step))
    for command, expected in (
        ("trim", [x - lo for x in grid if lo <= x < hi]),
        ("silence", [x for x in grid if x < lo or x >= hi]),
    ):
        commands = f":chopn {len(grid)}\r+klHH:{command}\r:ref\rq"
        log = subprocess.check_output([here / "build/editor", "input file.wav"], cwd=root,
                                      timeout=5, text=True, env={**env, "EDIT_KEYS": commands})
        snippet = next(line for line in log.splitlines() if line.startswith("clipboard "))
        assert snippet.endswith(", [| " + ", ".join(map(str, expected)) + " |])"), snippet

    # Replace at 1s, then undo an append and the replacement independently.
    original = root / "original.wav"
    with wave.open(str(original), "wb") as file:
        file.setparams((2, 2, 48000, 0, "NONE", ""))
        file.writeframes(struct.pack("<hh", 16384, -8192) * 96000)
    before = original.read_bytes()
    base = struct.pack("<ff", .5, -.25) * 96000
    commands = (":chopn 4\rkr........r:w tail.wav\rbch."
                "g:w replaced.wav\rGr....rg:w extended.wav\r"
                "ug:w once.wav\rug:w undone.wav\rl.q")
    log = subprocess.check_output([here / "build/editor", original], cwd=root, timeout=6,
                                  env=dict(env, EDIT_KEYS=commands, EDIT_LIVE="1",
                                           CHECK_BREAKS="1"), text=True)
    takes = sorted(root.glob("take-*.wav"), key=lambda f: -f.stat().st_size)
    first, second = map(pcm, takes)
    start = len(base) // 2
    tail = base[start + len(first):]
    replaced = base[:start] + first + tail
    assert original.read_bytes() == before
    assert pcm(root / "tail.wav") == tail
    assert pcm(root / "replaced.wav") == pcm(root / "once.wav") == replaced
    assert pcm(root / "extended.wav") == replaced + second
    assert pcm(root / "undone.wav") == base
    markers = [line.split()[1:] for line in log.splitlines() if line.startswith("markers")]
    assert any(row[:2] + row[3:] == markers[-1] and len(row) == len(markers[-1]) + 1
               for row in markers), markers
    assert "live waveform" in log, log
    for take in takes:
        take.unlink()

    # A stereo take in a mono document promotes both lanes at the document rate.
    with wave.open(str(root / "mono.wav"), "wb") as file:
        file.setparams((1, 2, rate, 0, "NONE", ""))
        file.writeframes(struct.pack("<h", 8192) * (2 * rate))
    commands = ":monitor off\rkr.....rbp....g:w mixed.wav\rug:w mono-again.wav\rq"
    subprocess.run([here / "edit", "mono.wav"], cwd=root, timeout=5, check=True,
                   env=dict(env, EDIT_KEYS=commands, EDIT_LIVE="1"), capture_output=True)
    take, = root.glob("take-*.wav")
    duration = round(len(pcm(take)) / 8 * rate / 48000)
    mixed = list(struct.iter_unpack("<ff", pcm(root / "mixed.wav")))
    assert len(mixed) == 2 * rate
    assert set(mixed[:rate] + mixed[rate + duration:]) == {(.25, .25)}
    left, right = mixed[rate]
    assert left != right
    heard = [p for p in struct.iter_unpack("<dd", monitor.read_bytes()) if any(p)]
    assert heard and all(math.isclose(a, b, abs_tol=1e-8) for a, b in zip(heard[0], (left, right)))
    assert pcm(root / "mono-again.wav") == struct.pack("<f", .25) * (2 * rate)
    take.unlink()
    monitor.unlink()

    def record_from(command, stop="r", channels=2):
        result = subprocess.run([here / "edit"], cwd=root, timeout=5, capture_output=True,
                                env=dict(env, EDIT_KEYS=f":monitor off\r:inputs\r:input {command}\rr..........{stop}q"),
                                check=True)
        assert all(line.startswith(b"loaded ") for line in result.stderr.splitlines()), result.stderr
        take, = root.glob("take-*.wav")
        data = take.read_bytes()
        take.unlink()
        assert struct.unpack_from("<HHI", data, data.index(b"fmt ") + 8) == (3, channels, 48000)
        return list(struct.iter_unpack("<" + "f" * channels, data[data.index(b"data") + 8:]))

    frames = record_from("sca\t")
    assert frames[:2] == [(0.25, -0.5), (-0.75, 0.125)], frames[:2]

    assert record_from("scarlett 3\t", channels=1)[:2] == [(1.,), (-1.,)]
    assert record_from("Scarlett 2-\t")[:2] == [(-0.5, 1.), (0.125, -1.)]

    # Capture and render while the UI thread sleeps.
    subprocess.run([here / "edit"], cwd=root, env=dict(env, EDIT_KEYS=":input sca\t\r...q",
                   EDIT_STALL="1"), timeout=5, check=True, stdout=subprocess.PIPE)
    heard = [p for p in struct.iter_unpack("<dd", monitor.read_bytes()) if any(p)]
    assert heard == frames[:2], heard[:4]
    monitor.unlink()

    # A single channel is centered in the engine, but written as mono.
    subprocess.run([here / "edit"], cwd=root, env=dict(env, EDIT_KEYS=":input scarlett 3\r....q"),
                   timeout=5, check=True, stdout=subprocess.PIPE)
    heard = [p for p in struct.iter_unpack("<dd", monitor.read_bytes()) if any(p)]
    assert heard == [(1., 1.), (-1., -1.)], heard[:4]
    monitor.unlink()

    invalid = subprocess.run([here / "edit"], cwd=root, timeout=5, capture_output=True,
                             env=dict(env, EDIT_KEYS=":input scarlett 4\rr...q"), check=True)
    assert b"Unknown input" in invalid.stderr and not list(root.glob("take-*.wav"))
    if os.environ.get("EDIT_OVERWITCH"):
        for command, pair in [("dn\t", 0), ("dn2 3\t", 3), ("dn2 \v", 16)]:
            frames = record_from(command, stop="" if pair else "r")
            assert frames == [((2 * pair + 1) / n, -(2 * pair + 2) / n) for n in (64, 128)], frames[:2]

        assert not monitor.exists()
        # Audition two inputs, then mute and unmute during a take.
        keys = ":input dn2\r...:input dn2 3\r...r...m........m...rq"
        subprocess.run([here / "edit"], cwd=root, env=dict(env, EDIT_KEYS=keys, EDIT_LIVE="1"),
                       timeout=5, check=True, stdout=subprocess.PIPE)
        heard = [p for p in struct.iter_unpack("<dd", monitor.read_bytes()) if any(p)]
        assert heard[0] == (1 / 64, -2 / 64) and (7 / 64, -8 / 64) in heard
        take, = root.glob("take-*.wav")
        data = take.read_bytes()
        frames = list(struct.iter_unpack("<ff", data[data.index(b"data") + 8:]))
        live = (7 / 32, -8 / 32)
        assert frames[-1] == (7 / 128, -8 / 128) and set(frames[:-1]) == {live}
        assert 0 < heard.count(live) < frames.count(live)
        take.unlink()
        monitor.unlink()

    # A ramp makes the playhead visible in the engine output.
    with wave.open(str(root / "ramp.wav"), "wb") as file:
        file.setparams((1, 2, rate, 0, "NONE", ""))
        file.writeframes(b"".join(struct.pack("<h", i + 1) for i in range(2 * rate)))
    # A successful open replaces file metadata and clears the previous selection.
    commands = "L:e ramp.wav\r:e missing.wav\ryq"
    log = subprocess.check_output([here / "build/editor", "input file.wav"], cwd=root,
                                  env=dict(env, EDIT_KEYS=commands), timeout=5, text=True)
    assert 'ramp.wav" 0.000000000 2.000000000' in log, log

    env["EDIT_KEYS"] = "p....k....j....q"
    log = subprocess.check_output(
        [project / "build/ylc", "examples/audio_edit/editor.ylc", "--", "ramp.wav"],
        cwd=project, env=dict(env, YLC_AUDIO_CWD=tmp), timeout=5, text=True)
    assert "layout 1" in log
    ramp = [l * 32768 for l, _ in struct.iter_unpack("<dd", (root / "playback.raw").read_bytes()) if l]
    jumps = [b - a for a, b in zip(ramp, ramp[1:]) if abs(b - a) > rate / 2]
    assert len(jumps) == 2 and jumps[0] > 0 > jumps[1], jumps
    assert ramp[-1] > rate / 8

    # Pause inside a selection and resume with Space.
    env["EDIT_KEYS"] = "KKP....p.... ....q"
    subprocess.run([here / "edit", "ramp.wav"], cwd=root, env=env,
                   timeout=5, check=True, stdout=subprocess.PIPE)
    mix = [l for l, _ in struct.iter_unpack("<dd", (root / "playback.raw").read_bytes())]
    starts = [i for i in range(1, len(mix)) if mix[i] and not mix[i - 1]]
    assert len(starts) == 2 and mix[starts[1]] > mix[starts[0]], starts

    # Seek while stopped, then paused. Both runs keep the same visual range.
    env["EDIT_KEYS"] = "lKKjhp....pkjlp....yq"
    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, env=env,
                                  timeout=5, text=True)
    mix = [l for l, _ in struct.iter_unpack("<dd", (root / "playback.raw").read_bytes())]
    starts = [round(s * 32768) - 1 for i, s in enumerate(mix) if s and not mix[i - 1]]
    fine = 2 * rate // 100
    assert starts == [rate - fine, rate + fine], starts
    assert 'ramp.wav" 0.020000000 2.000000000' in log, log

    # Commit each edited selection as loop points, then disable looping.
    env["EDIT_KEYS"] = ("LLhhBp.......llLBgBp........cglLLhhBgBp........"
                        "p+~86~BBp.......p89hBBp.......p65BBp.......cB.......q")
    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, env=dict(env, EDIT_DRAG="1"),
                                  timeout=5, text=True)
    assert log.count("layout 1") == 2
    ramp = [l * 32768 - 1 for l, _ in struct.iter_unpack("<dd", (root / "playback.raw").read_bytes()) if l]
    # Look across the interpolated samples at each wrap.
    wraps = [(a, b) for a, b in zip(ramp, ramp[ratio + 1:]) if a - b > 100]

    def mouse(digit):
        return round(digit * 10 * rate / (960 - 2 * 8 - 1))

    for lower, upper in [(0, 640), (0, 960), (320, 960), (mouse(6), mouse(8)),
                         (mouse(6), mouse(9)), (mouse(5), mouse(9))]:
        assert any(abs(a - upper) < 3 and abs(b - lower) < 3 for a, b in wraps), (lower, upper)
    assert ramp[-1] > mouse(9)  # Disabling looping releases the old end.

    # Plain click-drag on empty space creates a selection.
    def drag_frames(digit):
        return round(digit * 10 * frames / (960 - 2 * 8 - 1))

    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, timeout=5,
                                  env=dict(env, EDIT_KEYS="34yq", EDIT_DRAG="1"), text=True)
    assert f'ramp.wav" {drag_frames(3) / rate:.9f} {drag_frames(4) / rate:.9f}' in log, log
    result = subprocess.run([here / "edit", "ramp.wav"], cwd=root, timeout=5, check=True,
                            env=dict(env, EDIT_KEYS="ll24yq", EDIT_DRAG="1"), capture_output=True)
    expected = f'ramp.wav" {drag_frames(2) / rate:.9f} {drag_frames(4) / rate:.9f}'.encode()
    assert expected in result.stdout, result.stdout

    # Zoom around the second marker, drag it, then zoom out and seek to it.
    commands = ":chopn 16\r>,.68.<,.wyq"
    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, timeout=5,
                                  env=dict(env, EDIT_KEYS=commands, EDIT_DRAG="1",
                                           CHECK_BREAKS="1"), text=True)
    markers = [line.split()[1:] for line in log.splitlines() if line.startswith("markers")]
    assert 7 <= len(markers[1]) <= 9 and len(markers[3]) == 15, markers
    assert abs(int(markers[1][0]) - 67) <= 2 and abs(int(markers[2][0]) - 88) <= 2, markers
    moved = float(log.split('ramp.wav" ')[1].split()[0]) * rate
    assert abs(moved - mouse(6) - mouse(8)) <= 1, moved

    # Dragging past a neighbor leaves both offsets distinct and ordered.
    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, timeout=5,
                                  env=dict(env, EDIT_KEYS=":chopn 32\r69wwyq", EDIT_DRAG="1"),
                                  text=True)
    assert 'ramp.wav" 0.187437500 2.000000000' in log, log

    # The top handle moves a marker even when a selection edge covers it.
    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, timeout=5,
                                  env=dict(env, EDIT_KEYS=":chopn 16\r16.68cgwyq", EDIT_DRAG="1",
                                           EDIT_HANDLE="1"), text=True)
    assert abs(float(log.split('ramp.wav" ')[1].split()[0]) * rate - 2 * mouse(8)) <= 1, log

    # Double-click at 2x and in the last slice at 1x.
    for wheel, x, bounds in [(">", 138, "0.125000000 0.250000000"),
                             ("", 940, "1.875000000 2.000000000")]:
        keys = f":chopn 16\r{wheel},!!,yq"
        log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, timeout=5,
                                      env=dict(env, EDIT_KEYS=keys, EDIT_CLICK_X=str(x)), text=True)
        assert bounds in log, log

    # Jump to 12, back to 11, then select slice 11. Invalid jumps leave it intact.
    before = set(root.glob("*.wav"))
    env["EDIT_KEYS"] = "wW:chopn 16\r12ggb,!!,99gg1g\033yq"
    log = subprocess.check_output([here / "edit", "ramp.wav"], cwd=root, env=dict(env, EDIT_CLICK_X="627"),
                                  timeout=5, text=True)
    assert 'ramp.wav" 1.250000000 1.375000000' in log, log
    assert set(root.glob("*.wav")) == before

    # A zero in a count is a digit. Numbered jumps retrigger live playback.
    env["EDIT_KEYS"] = ":chopn 16\r10ggp....1gg....q"
    subprocess.run([here / "edit", "ramp.wav"], cwd=root, env=env,
                   timeout=5, check=True, stdout=subprocess.PIPE)
    ramp = [round(l * 32768) - 1 for l, _ in struct.iter_unpack("<dd", (root / "playback.raw").read_bytes()) if l]
    assert ramp[0] == 9 * (2 * rate // 16) and 0 in ramp, (ramp[0], min(ramp))

    # Help must consume navigation keys and leave the selection intact.
    result = subprocess.run([here / "edit", "ramp.wav"], cwd=root, timeout=5, check=True,
                            env=dict(env, EDIT_KEYS="L:?\rjk\033:'<,'>w helped.wav\rq"),
                            capture_output=True, text=True)
    for binding in ("h/l", "H/L", "J/K", "Ngg", "Shift+Tab", "Up/Down", "Ctrl+P/N",
                    ":?", ":e", ":cd", ":w", ":'<,'>w", ":inputs", ":input", ":monitor",
                    ":loop", ":break", ":chop", ":chopn"):
        assert binding in result.stdout, (binding, result.stdout)
    assert (root / "helped.wav").exists(), result.stderr

    # Recall across JIT and native runs. Esc must leave history untouched.
    state = root / "history"
    up, down, prev, next_cmd = "\x01", "\x02", "\x10", "\x0e"
    subprocess.run([here / "edit", "ramp.wav"], cwd=root, timeout=5, check=True,
                   env=dict(env, XDG_STATE_HOME=str(state),
                            EDIT_KEYS=":chopn 4\r:chopn 8\r:loop\r:chopn 2\033q"))
    commands = (f":ch\t{up}{up}{down}\r,!!,:w recalled.wav\r"
                f":w {up}{down}draft.wav\r:ignored{prev}{prev}{next_cmd}.wav\r:{up}{down}\r:\rq")
    result = subprocess.run([here / "build/editor", "ramp.wav"], cwd=root, timeout=5, check=True,
                            env=dict(env, XDG_STATE_HOME=str(state), EDIT_KEYS=commands,
                                     EDIT_CLICK_X="100"),
                            capture_output=True)
    recalled = (root / "recalled.wav").read_bytes()
    assert len(recalled[recalled.index(b"data") + 8:]) == (2 * rate // 8) * 4, result.stderr
    assert (root / "draft.wav").exists() and (root / "draft.wav.wav").exists(), result.stderr
    history = state / "ylc/audio_edit_history"
    assert history.stat().st_mode & 0o077 == 0
    assert history.read_text().splitlines() == [
        "w draft.wav.wav", "w draft.wav", "w recalled.wav", "chopn 8", "loop", "chopn 4"]

    # Complete chopn from the shared prefix, then use its first slice.
    for tabs, hold in [("\t\t", False), ("\v", False), ("\t", True)]:
        keys = f": ch{tabs} 8\r,!!,:w slice.wav\rq"
        options = {"EDIT_HOLD_TAB": "1"} if hold else {}
        options["EDIT_CLICK_X"] = "100"
        result = subprocess.run([here / "edit", "ramp.wav"], cwd=root, timeout=5, check=True,
                                env=dict(env, EDIT_KEYS=keys, **options), capture_output=True)
        assert b"Unknown command" not in result.stderr, result.stderr
        sliced = root / "slice.wav"
        data = sliced.read_bytes()
        assert len(data[data.index(b"data") + 8:]) == (2 * rate // 8) * 4
        sliced.unlink()

    # Complete a directory, cycle through files and keep the range on errors.
    sounds = root / "sound files"
    sounds.mkdir()
    (sounds / "in a.wav").write_bytes(b"keep")
    (sounds / "in b.wav").write_bytes((root / "ramp.wav").read_bytes())
    commands = (":e ~/sou\tin\t\t\rL:e missing.wav\r:w cancel.wav\033"
                ":unknown arg\r:w\r"
                ":w ~/sou\tin a.wav\r:w ~/sou\tq + 1.wav\rq")
    result = subprocess.run([here / "edit"], cwd=root, timeout=5, check=True,
                            env=dict(env, HOME=tmp, EDIT_KEYS=commands), capture_output=True)
    assert b"missing.wav" in result.stderr and b"in a.wav" in result.stderr, result.stderr
    assert b"Unknown command unknown" in result.stderr and b"Use :w path" in result.stderr
    assert (sounds / "in a.wav").read_bytes() == b"keep"
    assert not (root / "cancel.wav").exists()
    written = (sounds / "q + 1.wav").read_bytes()
    assert written[written.index(b"data") + 8:] == b"".join(
        struct.pack("<f", (i + 1) / 32768) for i in range(2 * rate // 100))

    # Vim's explicit range requires a selection, including with path completion.
    commands = ":'<,'>w empty.wav\rL:'<,'>w ~/sou\tvisual.wav\rq"
    subprocess.run([here / "edit", "ramp.wav"], cwd=root, timeout=5, check=True,
                   env=dict(env, HOME=tmp, EDIT_KEYS=commands), capture_output=True)
    assert not (root / "empty.wav").exists()
    visual = (sounds / "visual.wav").read_bytes()
    assert visual[visual.index(b"data") + 8:] == written[written.index(b"data") + 8:]

    # Uneven division and attacks on opposite channels, away from peak boundaries.
    frames = rate + 3
    hits = [3897, 8545, 9645]
    soft_hit = 5000
    with wave.open(str(root / "hits.wav"), "wb") as file:
        file.setparams((2, 2, rate, 0, "NONE", ""))
        audio = bytearray(frames * 4)
        struct.pack_into("<hh", audio, hits[0] * 4, 0, -18000)
        struct.pack_into("<hh", audio, hits[1] * 4, 20000, 0)
        # Peaks at roughly 1.65x and 2.4x the preceding envelope.
        struct.pack_into("<hh", audio, soft_hit * 4, 6000, 0)
        struct.pack_into("<hh", audio, hits[2] * 4, 9700, 0)
        file.writeframes(audio)
    commands = (": chopn 8\r.:chopn 0\r.:chopn\r.:chop 1.5\r.:chop 3\r."
                ":chop 2bad\r.:chop 0\r.:chop\r.l:break\rg.:e ramp.wav\rq")
    log = subprocess.check_output([here / "edit", "hits.wav"], cwd=root, timeout=5,
                                  env=dict(env, EDIT_KEYS=commands, CHECK_BREAKS="1"), text=True)
    markers = [[int(x) for x in line.split()[1:]] for line in log.splitlines()
               if line.startswith("markers")]
    grid = [i * frames // 8 for i in range(1, 8)]
    strict = hits[:2]
    expected = [[], grid, grid, grid, sorted(hits + [soft_hit]), strict, strict, strict,
                hits, [frames // 100] + hits, []]
    for actual, points in zip(markers, expected, strict=True):
        for x, point in zip(actual, points, strict=True):
            assert abs(x - (8 + 943 * point / frames)) <= 2, markers

    # Three matches distinguish forward, backward and wraparound.
    (sounds / "in c.wav").touch()
    for tabs, hold, expected in [("\t", True, "b"), ("\v", True, "b"), ("\t\v", False, "c")]:
        keys = f":w ~/sound files/in{tabs}\rq"
        options = {"EDIT_HOLD_TAB": "1"} if hold else {}
        result = subprocess.run([here / "edit", "ramp.wav"], cwd=root, timeout=5, check=True,
                                env=dict(env, HOME=tmp, EDIT_KEYS=keys, **options),
                                capture_output=True, text=True)
        assert f"in {expected}.wav" in result.stderr, result.stderr

    # :cd skips files in completion and keeps the open source pinned.
    (root / "sound a.wav").touch()
    commands = ":cd ~/sou\t\r:cd\ryq"
    log = subprocess.check_output([here / "build/editor", "ramp.wav"], cwd=root, timeout=5,
                                  env=dict(env, HOME=tmp, EDIT_KEYS=commands), text=True)
    assert f'"{root / "ramp.wav"}"' in log, log

    commands = ":cd ~\r:cd sou\t\r:cd missing\r:e in b\t\r:w out.wav\ryq"
    result = subprocess.run([here / "edit"], cwd=root, timeout=5, check=True,
                            env=dict(env, HOME=tmp, EDIT_KEYS=commands), text=True, capture_output=True)
    assert "missing" in result.stderr, result.stderr
    assert f'"{sounds / "in b.wav"}"' in result.stdout, result.stdout
    assert (sounds / "out.wav").is_file()

    # Different signs and levels reveal downmixing in either display or audio.
    with wave.open(str(root / "lanes.wav"), "wb") as file:
        file.setparams((2, 2, rate, 0, "NONE", ""))
        lane = struct.pack("<hh", 24576, -8192)
        selection = rate // 100
        file.writeframes(lane * selection + struct.pack("<hh", -16384, 16384) * selection
                         + lane * (rate - 2 * selection))
    env.update(EDIT_KEYS="LhBp.......cB....:input scarlett 1\rr......rp....q", CHECK_LANES="1")
    log = subprocess.check_output([here / "edit", "lanes.wav"], cwd=root, env=dict(env, EDIT_LIVE="1"),
                                  timeout=5, text=True)
    left = [int(line.split()[1]) for line in log.splitlines() if line.startswith("left ")]
    right = [int(line.split()[1]) for line in log.splitlines() if line.startswith("right ")]
    assert len(left) > len(right) > 10 and max(left) < min(right), (left, right)
    assert "layout 2" in log and "layout 1" not in log, log
    mix = list(struct.iter_unpack("<dd", (root / "playback.raw").read_bytes()))
    live = [pair for pair in mix if any(pair)]
    period = selection * ratio
    assert len(live) > 3 * period, len(live)
    assert set(live[:3 * period]) == {(0.75, -0.25)}

    # The compiler must pass through spaces and option-like arguments.
    script = root / "args.ylc"
    script.write_text("""
let ylc_args = extern fn () -> Array of String;
let ylc_argc = extern fn () -> Int;
let ylc_argv = extern fn Int -> String;
print `{ylc_argc ()}\\n`;
let args = ylc_args ();
let arg = ylc_argv 0;
print `{array_size args} {args[0]} {args[1]}\\n`;
print `{arg}\\n{ylc_argv 1}\\n{array_size arg}\\n`;
print `[{ylc_argv (-1)}][{ylc_argv 2}]\\n`;
""")
    args = subprocess.check_output(
        [project / "build/ylc", script, "--", "first arg", "--test"], text=True)
    assert args.splitlines() == ["2", "2 first arg --test", "first arg", "--test", "9", "[][]"], args

    # Seek past a crossing, then select backwards to the previous one.
    source = 'cross "test".wav'
    with wave.open(str(root / source), "wb") as file:
        file.setparams((2, 2, rate, 0, "NONE", ""))
        first, last = 153, 324
        outside = struct.pack("<hh", -500, 500)
        inside = struct.pack("<hh", 500, -500)
        file.writeframes(outside * first + inside * (last - first) + outside * (rate - last))
    env.pop("CHECK_LANES")
    env["EDIT_KEYS"] = "llHy:w snapped.wav\rq"
    log = subprocess.check_output([here / "edit", source], cwd=root, env=env,
                                  timeout=5, text=True)
    snapped = root / "snapped.wav"
    assert snapped.read_bytes()[offset:] == struct.pack("<ff", 500 / 32768, -500 / 32768) * (last - first)

    # Paste the clipboard into a different working directory.
    snippet, = [line.removeprefix("clipboard ") for line in log.splitlines()
                if line.startswith("clipboard ")]
    script.write_text(f"""
let _ = dlopen "{project}/libs/audio_jit/libaudio_jit.ylc-plugin.so";
import libs/audio_jit/SF;
let selected = {snippet};
print `frames={{SF.sf_buffer_frames selected}}\\n`;
""")
    result = subprocess.check_output([project / "build/ylc", "--base", project, script],
                                     cwd=project, text=True)
    assert f"frames={last - first}" in result, result

    env["EDIT_KEYS"] = "llHYq"
    log = subprocess.check_output([here / "edit", source], cwd=root, env=env,
                                  timeout=5, text=True)
    assert "clipboard " + snippet.replace("load_ref_sel", "load_ref_sel_opt") in log
