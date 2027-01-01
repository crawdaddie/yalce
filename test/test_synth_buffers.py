#!/usr/bin/env python3
"""Render shared sample synths without an audio device."""
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

ROOT = Path(__file__).resolve().parent.parent
RATE = 48000


def run(args, **kwargs):
    result = subprocess.run(args, cwd=ROOT, text=True, capture_output=True,
                            timeout=60, **kwargs)
    assert result.returncode == 0, result.stdout + result.stderr
    return result


def write_wave(path, samples, channels=1, rate=RATE):
    with wave.open(str(path), 'wb') as wav:
        wav.setnchannels(channels)
        wav.setsampwidth(2)
        wav.setframerate(rate)
        wav.writeframes(struct.pack('<' + 'h' * len(samples), *samples))


def main():
    with tempfile.TemporaryDirectory(prefix='ylc-buffers-') as temp:
        temp = Path(temp)
        helper = temp / 'probe.c'
        helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>

/* Drive generated frame adapters directly, including their signal inputs. */
double probe_frame(Node *node, int frame) {
  Node *inputs[MAX_INPUTS] = {0};
  assert(node && frame >= 0 && frame < node->output.size);
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
    if (inputs[i] && inputs[i]->frame_perform) {
      probe_frame(inputs[i], frame);
    }
  }
  node->frame_perform(node, node->state_ptr, inputs, frame, 1. / 48000.);
  return node->output.buf[frame * node->output.layout];
}
int probe_inputs(Node *node) { return node->num_inputs; }
int probe_layout(Node *node) { return node->output.layout; }
void probe_reset(Node *node) { node->state_init(node->state_ptr); }
int probe_same_code(Node *a, Node *b) {
  return a->frame_perform == b->frame_perform;
}
double probe_lane(Node *node, int lane) { return node->output.buf[lane]; }
''')
        library = temp / 'probe.so'
        run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper),
             '-o', str(library)])
        first, second = temp / 'first.wav', temp / 'second.wav'
        write_wave(first, [8192, 16384, -8192, -16384])
        write_wave(second, [-16384, -8192, 8192, 16384])
        stereo, slow = temp / 'stereo.wav', temp / 'slow.wav'
        write_wave(stereo, [8192, 16384, -8192, -16384], channels=2)
        write_wave(slow, [8192, 16384, -8192, -16384], rate=RATE // 2)
        script = temp / 'probe.ylc'
        script.write_text(f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";
let _ = dlopen "{library}";
open libs/audio_jit/DSP_common;
import libs/audio_jit/SF;
let probe_frame = extern fn Ptr -> Int -> Double;
let probe_inputs = extern fn Ptr -> Int;
let probe_layout = extern fn Ptr -> Int;
let probe_reset = extern fn Ptr -> ();
let probe_same_code = extern fn Ptr -> Ptr -> Int;
let probe_lane = extern fn Ptr -> Int -> Double;
let player = @Audio fn buffer rate -> SF.play buffer rate 0. (trig 0);;
let mixed = @Audio fn gain buffer rate -> SF.play buffer rate 0. (trig 0) * gain;;
let speed = @Audio fn () -> 0.5;;
let nested = @Audio fn buffer ->
  let partial = player buffer;
  partial 1.
;;
let local = @Audio fn buffer ->
  let child = @Audio fn rate -> SF.play buffer rate 0. (trig 0);;
  child 1.
;;
let lanes = @Audio fn buffer -> player buffer (~[1., 0.5]);;

let kick = @Audio fn buffer -> SF.play buffer 1. 0. (trig 0);;
let pair = @Audio fn first second ->
  SF.play first 1. 0. (trig 0) + SF.play second 1. 0. (trig 0)
;;
let start_at = @Audio fn buffer -> SF.play buffer 1. 0.5 (trig 0);;
let faded = @Audio fn buffer ->
  SF.play_loop_xfade buffer 1. 0.75 0. 1. 1. (trig 0)
;;
let faded2 = @Audio fn buffer ->
  SF.play_loop_xfade2 buffer 1. 0.75 0. 1. 1. (trig 0)
;;
let stereo_player = @Audio fn buffer rate start ->
  SF.play2 buffer rate start (trig 0)
;;
let check = fn () ->
  match SF.load_ref_opt "{first}" with
  | None -> print "FAIL first load\\n"
  | Some first -> (
    let one = kick first;
    let shared = kick first;
    match SF.load_ref_opt "{second}" with
    | None -> print "FAIL second load\\n"
    | Some second -> (
      let two = kick second;
      let a = probe_frame one 0;
      let b = probe_frame one 1;
      let c = probe_frame shared 0;
      let d = probe_frame two 0;
      probe_reset one;
      let e = probe_frame one 0;
      print `samples:{{a}},{{b}},{{c}},{{d}},{{e}}\\n`;
      print `inputs:{{probe_inputs one}}\\n`;
      print `same-code:{{probe_same_code one two}}\\n`;
      let legacy = kick (SF.sf_buffer 0);
      print `legacy-pointer:{{probe_frame legacy 0}}\\n`;
      let combined = pair first second;
      print `pair:{{probe_frame combined 0}},{{probe_inputs combined}}\\n`;
      let offset_voice = start_at first;
      print `start:{{probe_frame offset_voice 0}}\\n`;
      let numeric = mixed 0.5 first 1.;
      print `mixed:{{probe_frame numeric 0}},{{probe_inputs numeric}}\\n`;
      let modulated = player first (speed ());
      let m0 = probe_frame modulated 0;
      let m1 = probe_frame modulated 1;
      print `modulated:{{m0}},{{m1}},{{probe_inputs modulated}}\\n`;
      let nested_voice = nested first;
      print `nested:{{probe_frame nested_voice 0}}\\n`;
      let local_voice = local second;
      print `local:{{probe_frame local_voice 0}}\\n`;
      let loop_voice = faded first;
      let loop2 = faded2 (SF.sf_ref_load "{stereo}");
      let left = probe_frame loop2 0;
      print `fade:{{probe_frame loop_voice 0}},{{left}},{{probe_lane loop2 1}}\\n`;
      let stereo_voice = kick (SF.sf_ref_load "{stereo}");
      print `stereo:{{probe_frame stereo_voice 0}}\\n`;
      let direct2 = SF.play2 first 1. 0. 1.;
      let direct_left = probe_frame direct2 0;
      print `direct2:{{probe_layout direct2}},{{direct_left}},{{probe_lane direct2 1}}\\n`;
      let mono2 = stereo_player first 1. 0.;
      let mono_left = probe_frame mono2 0;
      print `mono2:{{probe_layout mono2}},{{mono_left}},{{probe_lane mono2 1}}\\n`;
      let stereo2 = stereo_player (SF.sf_ref_load "{stereo}") 1. 0.;
      let stereo_left = probe_frame stereo2 0;
      print `stereo2:{{probe_layout stereo2}},{{stereo_left}},{{probe_lane stereo2 1}}\\n`;
      let stereo_next = probe_frame stereo2 1;
      print `stereo2-next:{{stereo_next}},{{probe_lane stereo2 3}}\\n`;
      let stereo_wrap = probe_frame stereo2 2;
      print `stereo2-wrap:{{stereo_wrap}},{{probe_lane stereo2 5}}\\n`;
      probe_reset stereo2;
      let reset_left = probe_frame stereo2 0;
      print `stereo2-reset:{{reset_left}},{{probe_lane stereo2 1}}\\n`;
      let stereo_offset = stereo_player (SF.sf_ref_load "{stereo}") 0.5 0.5;
      let offset_left = probe_frame stereo_offset 0;
      print `stereo2-start:{{offset_left}},{{probe_lane stereo_offset 1}}\\n`;
      let offset_next = probe_frame stereo_offset 1;
      print `stereo2-rate:{{offset_next}},{{probe_lane stereo_offset 3}}\\n`;
      let slow_voice = kick (SF.sf_ref_load "{slow}");
      let s0 = probe_frame slow_voice 0;
      let s1 = probe_frame slow_voice 1;
      print `samplerate:{{s0}},{{s1}}\\n`;
      let expanded = lanes first;
      let l0 = probe_frame expanded 0;
      let l1 = probe_frame expanded 1;
      print `lanes:{{l0}},{{l1}},{{probe_lane expanded 3}}\\n`;
      for i = 0 .. 64 in SF.load_ref "{second}";
      probe_reset one;
      print `stable:{{probe_frame one 0}}\\n`;
      match SF.load_ref_opt "{temp}/missing.wav" with
      | None -> print "missing:ok\\n"
      | Some _ -> print "FAIL missing file\\n"

    )
  )
;;
check ();
''')
        result = run([str(ROOT / 'build/ylc'), '--verify-ir', '--base',
                      str(ROOT), str(script)])
        assert 'samples:0.250000,0.500000,0.250000,-0.500000,0.250000' in result.stdout, result.stdout
        for expected in (
            'fade:0.000000,-0.125000,-0.250000',
            'direct2:2,0.250000,0.250000',
            'mono2:2,0.250000,0.250000', 'stereo2:2,0.250000,0.500000',
            'stereo2-next:-0.250000,-0.500000', 'stereo2-wrap:0.250000,0.500000',
            'stereo2-reset:0.250000,0.500000', 'stereo2-start:-0.250000,-0.500000',
            'stereo2-rate:0.000000,0.000000',
            'inputs:0', 'same-code:1', 'mixed:0.125000,2',
            'modulated:0.250000,0.375000,1', 'nested:0.250000',
            'local:-0.500000', 'stereo:0.375000',
            'samplerate:0.250000,0.375000',
            'lanes:0.250000,0.500000,0.375000', 'stable:0.250000',
            'missing:ok', 'legacy-pointer:0.250000', 'pair:-0.250000,0', 'start:-0.250000',
        ):
            assert expected in result.stdout, result.stdout
        assert 'FAIL' not in result.stdout, result.stdout
        # A pointer alias still requires a pointer at the constructor boundary.
        prefix = script.read_text().split('let check =')[0]
        for label, expression in (
            ('number', 'kick 1.'),
            ('partial', f'player (SF.sf_ref_load "{first}")'),
        ):
            invalid = temp / f'{label}.ylc'
            invalid.write_text(prefix + expression + ';\n')
            failure = subprocess.run(
                [str(ROOT / 'build/ylc'), '--base', str(ROOT), str(invalid)],
                cwd=ROOT, capture_output=True, text=True, timeout=60)
            assert failure.returncode > 0, f"{label}: {failure.returncode}\n" + failure.stdout + failure.stderr
            diagnostic = 'host partial application' if label == 'partial' else 'BufferRef'
            assert diagnostic in failure.stderr, failure.stderr
        print('Buffer constructors, rendering, captures, reset and type checks passed')


if __name__ == '__main__':
    main()
