import os
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

here = Path(__file__).resolve().parent
rate = 16000
frames = 2 * rate
fine_step = frames // 100
wave_left = 8
wave_width = 943
pixel_tolerance = 2
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    keys = root / "keys.so"
    subprocess.run(
        [
            "cc",
            "-shared",
            "-fPIC",
            here / "test_keys.c",
            "-lSDL3",
            "-lsoundio",
            "-o",
            keys,
        ],
        check=True,
    )
    with wave.open(str(root / "ramp.wav"), "wb") as file:
        file.setparams((1, 2, rate, 0, "NONE", ""))
        file.writeframes(b"".join(struct.pack("<h", i + 1) for i in range(frames)))

    # Cross both loop edges without changing the exported selection.
    for editor in (here / "edit", here / "build/editor"):
        for transport in ("", "p....p", "p...."):
            for motion in ("hhh", "lll"):
                playback = "p" + "." * 40 + "p" if not transport else ""
                commands = f"kLhB{transport}{motion}!.{playback}:w selected.wav\rq"
                env = dict(
                    os.environ,
                    XDG_STATE_HOME=tmp,
                    LD_PRELOAD=str(keys),
                    SDL_AUDIO_DRIVER="invalid",
                    SDL_VIDEO_DRIVER="dummy",
                    EDIT_KEYS=commands,
                    CHECK_CURSOR="1",
                )
                log = subprocess.check_output(
                    [editor, "ramp.wav"], cwd=root, env=env, timeout=15, text=True
                )
                markers = [
                    line.split()[1:]
                    for line in log.splitlines()
                    if line.startswith("cursor")
                ]
                assert markers[-1], log
                points = [int(x) for x in markers[-1]]
                point = min(points) if motion == "hhh" else max(points)
                left = wave_left + wave_width * rate / frames
                right = wave_left + wave_width * (rate + fine_step) / frames
                outside = (
                    point < left - pixel_tolerance
                    if motion == "hhh"
                    else point > right + pixel_tolerance
                )
                assert outside, markers
                data = (root / "selected.wav").read_bytes()
                pcm = data[data.index(b"data") + 8 :]
                assert pcm == b"".join(
                    struct.pack("<f", (i + 1) / 32768)
                    for i in range(rate, rate + fine_step)
                )
                (root / "selected.wav").unlink()
                if not transport:
                    samples = [
                        round(left * 32768) - 1
                        for left, _ in struct.iter_unpack(
                            "<dd", (root / "playback.raw").read_bytes()
                        )
                        if left
                    ]
                    heard = wave_left + wave_width * samples[0] / frames
                    assert abs(heard - point) <= pixel_tolerance, (heard, point)
                    assert any(
                        a > b and abs(b - rate) <= 1
                        for a, b in zip(samples, samples[1:])
                    ), samples[-10:]

    # Editing and clearing the selection preserves loop audio and brackets.
    for editor in (here / "edit", here / "build/editor"):
        env = dict(
            os.environ,
            XDG_STATE_HOME=tmp,
            LD_PRELOAD=str(keys),
            SDL_AUDIO_DRIVER="invalid",
            SDL_VIDEO_DRIVER="dummy",
            EDIT_KEYS="kLBp....LL....v....p....p....q",
            CHECK_LOOPS="1",
        )
        log = subprocess.check_output(
            [editor, "ramp.wav"], cwd=root, env=env, timeout=15, text=True
        )
        brackets = [
            line.split()[1:] for line in log.splitlines() if line.startswith("loops ")
        ]
        brackets = [(row[0], row[-1]) for row in brackets]
        assert len(brackets) > 3 and all(row == brackets[0] for row in brackets), (
            brackets
        )
        assert len(brackets[0]) == 2, brackets
        samples = [
            round(left * 32768) - 1
            for left, _ in struct.iter_unpack(
                "<dd", (root / "playback.raw").read_bytes()
            )
            if left
        ]
        assert samples and all(rate <= frame < rate + fine_step for frame in samples), (
            samples[-10:]
        )

    # Shift moves the right selection edge; the cursor stays put and H can
    # cross the anchor to grow leftward.
    for motion, lower, upper in (
        ("H", rate - fine_step, rate),
        ("L", rate, rate + fine_step),
        ("J", 0, rate),
        ("K", rate, frames),
        ("LLHHH", rate - fine_step, rate),
    ):
        env = dict(
            os.environ,
            XDG_STATE_HOME=tmp,
            LD_PRELOAD=str(keys),
            SDL_AUDIO_DRIVER="invalid",
            SDL_VIDEO_DRIVER="dummy",
            EDIT_KEYS=f"k{motion}hljk:w shifted.wav\rq",
        )
        subprocess.run(
            [here / "build/editor", "ramp.wav"],
            cwd=root,
            env=env,
            timeout=15,
            check=True,
            stdout=subprocess.PIPE,
        )
        data = (root / "shifted.wav").read_bytes()
        assert data[data.index(b"data") + 8 :] == b"".join(
            struct.pack("<f", (i + 1) / 32768) for i in range(lower, upper)
        )
        (root / "shifted.wav").unlink()

    # Bottom loop handles resize the loop without changing the export selection.
    env = dict(
        os.environ,
        XDG_STATE_HOME=tmp,
        LD_PRELOAD=str(keys),
        SDL_AUDIO_DRIVER="invalid",
        SDL_VIDEO_DRIVER="dummy",
        EDIT_DRAG="1",
        EDIT_LOOP_HANDLE="1",
        CHECK_LOOPS="1",
        CHECK_CURSOR="1",
        EDIT_KEYS="+~68~Bglp....64....89....!:w loop-edit.wav\rq",
    )
    log = subprocess.check_output(
        [here / "build/editor", "ramp.wav"], cwd=root, env=env, timeout=15, text=True
    )
    brackets = [
        tuple(map(int, line.split()[1:]))
        for line in log.splitlines()
        if line.startswith("loops ")
    ]
    for start, finish in ((6, 8), (4, 8), (4, 9)):
        assert any(
            len(row) == 2
            and abs(row[0] - (wave_left + start * 10)) <= 4
            and abs(row[1] - (wave_left + finish * 10)) <= 4
            for row in brackets
        ), brackets
    cursor = next(line for line in log.splitlines() if line.startswith("cursor "))
    expected_cursor = wave_left + wave_width / 100
    assert (
        abs(min(map(int, cursor.split()[1:])) - expected_cursor) <= pixel_tolerance
    ), cursor
    data = (root / "loop-edit.wav").read_bytes()
    lower, upper = [round(point * 10 * rate / wave_width) for point in (6, 8)]
    assert data[data.index(b"data") + 8 :] == b"".join(
        struct.pack("<f", (i + 1) / 32768) for i in range(lower, upper)
    )
