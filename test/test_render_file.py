#!/usr/bin/env python3
"""Render scheduled parameter changes without an audio device or wall clock."""
import ctypes
import ctypes.util
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RATE = 48000


class Info(ctypes.Structure):
    _fields_ = [('frames', ctypes.c_int64), ('samplerate', ctypes.c_int),
                ('channels', ctypes.c_int), ('format', ctypes.c_int),
                ('sections', ctypes.c_int), ('seekable', ctypes.c_int)]


def read_audio(path):
    library = ctypes.CDLL(ctypes.util.find_library('sndfile'))
    library.sf_open.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.POINTER(Info)]
    library.sf_open.restype = ctypes.c_void_p
    library.sf_readf_double.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_double), ctypes.c_int64]
    library.sf_readf_double.restype = ctypes.c_int64
    library.sf_close.argtypes = [ctypes.c_void_p]
    info = Info()
    read_mode = 0x10  # SFM_READ
    handle = library.sf_open(str(path).encode(), read_mode, ctypes.byref(info))
    assert handle
    try:
        samples = (ctypes.c_double * (info.frames * info.channels))()
        assert library.sf_readf_double(handle, samples, info.frames) == info.frames
        return info, list(samples)
    finally:
        library.sf_close(handle)


with tempfile.TemporaryDirectory(prefix='ylc-render-') as directory:
    temp = Path(directory)
    output = temp / 'sequence.wav'
    silent = temp / 'silent.wav'
    routed = temp / 'routed.wav'
    nested = temp / 'nested.wav'
    tail = temp / 'tail.wav'
    script = temp / 'render.ylc'
    script.write_text(f'''
open libs/audio_jit/Offline;
let constant = @Audio fn value -> value;;
let change = fn voice ->
  yield 0.001;
  set_input_scalar voice 0 0.2;
  yield 0.0005;
  set_input_scalar voice 0 0.3;
  yield 0.0015;
  set_input_scalar voice 0 0.;
  yield 1.
;;
let setup = fn () ->
  let voice = constant 0.1 |> play_node;
  change voice |> play_pattern 0.
;;
print `render result: {{render_file "{output}" 0.01 setup}}\\n`;
print `second result: {{render_file "{silent}" 0.01 (fn () -> ())}}\\n`;
print `invalid result: {{render_file "{output}" -1. setup}}\\n`;
let bus = @Audio fn input -> input * 2.;;
let routed_setup = fn () ->
  let target = bus 0. |> play_node;
  let voice = constant 0.1 ~> target;
  let task = change voice |> play_pattern 0.;
  cancel_task task
;;
print `routed result: {{render_file "{routed}" 0.01 routed_setup}}\\n`;
let foreign = bus 0.;
let use_foreign = fn target ->
  render_file "{output}" 0.01 (fn () -> constant 0.1 ~> target)
;;
print `foreign result: {{use_foreign foreign}}\\n`;
let outer_result = render_file "{silent}" 0.01 (fn () ->
  print `nested inner: {{render_file "{nested}" 0.01 setup}}\\n`);
print `nested outer: {{outer_result}}\\n`;
let late_setup = fn () ->
  yield 0.001;
  let voice = constant 0.1 |> play_node;
  change voice |> play_pattern 0.;
  yield 1.
;;
print `nested patterns: {{render_file "{nested}" 0.01 (fn () -> late_setup () |> play_pattern 0.)}}\\n`;
let echo = @Audio fn input -> comb 0.001 0.002 0.5 input;;
let stop = fn voice ->
  yield 0.001;
  set_input_scalar voice 0 0.;
  yield 1.
;;
let tail_setup = fn () ->
  let target = echo 0. |> play_node;
  let voice = constant 0.1 ~> target;
  stop voice |> play_pattern 0.
;;
print `tail result: {{render_file "{tail}" 0.01 tail_setup}}\\n`;
''')
    result = subprocess.run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)],
                            cwd=ROOT, capture_output=True, text=True, timeout=30)
    log = result.stdout + result.stderr
    assert result.returncode == 0, log
    for marker in ('render result: 1', 'second result: 1', 'invalid result: 0',
                   'routed result: 1', 'foreign result: 0', 'nested outer: 1',
                   'nested inner: 0', 'nested patterns: 1', 'tail result: 1'):
        assert marker in log, log
    info, samples = read_audio(output)
    assert (info.frames, info.samplerate, info.channels) == (480, RATE, 2)
    for frame in range(info.frames):
        expected = 0.1 if frame < 48 else 0.2 if frame < 72 else 0.3 if frame < 144 else 0.
        # Match the engine's default master gain.
        for channel in range(info.channels):
            assert abs(samples[frame * 2 + channel] - expected * 0.25) < 1e-6, frame
    _, samples = read_audio(silent)
    assert not any(samples), 'A previous render leaked voices or events'
    _, samples = read_audio(routed)
    assert all(abs(sample - 0.05) < 1e-6 for sample in samples), 'Routing or cancellation failed'
    _, samples = read_audio(nested)
    for frame in range(480):
        expected = (0. if frame < 48 else 0.1 if frame < 96 else
                    0.2 if frame < 120 else 0.3 if frame < 192 else 0.)
        assert abs(samples[frame * 2] - expected * 0.25) < 1e-6, frame
    _, samples = read_audio(tail)
    assert max(abs(sample) for sample in samples[2 * 96:2 * 192]) > 0.001
    assert max(abs(sample) for sample in samples[-96:]) < 0.001
    assert sorted(path.name for path in temp.iterdir()) == [
        'nested.wav', 'render.ylc', 'routed.wav', 'sequence.wav', 'silent.wav', 'tail.wav']
    print('Scheduled file rendering: passed')
