"""Render Sophie's factory pads, character modes and demo without audio hardware."""
from pathlib import Path
import subprocess
import tempfile

SOPHIE = Path(__file__).resolve().parent
ROOT = SOPHIE.parents[1]
PADS = ('kick rim snare clap snare2 low_tom closed_hat floor_tom pedal_hat '
        'mid_tom open_hat low_mid_tom high_mid_tom crash high_tom ride').split()

with tempfile.TemporaryDirectory(prefix='ylc-sophie-') as tmp:
    tmp = Path(tmp)
    helper = tmp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

void check_hit(Node *node, double rate) {
  assert(node && node->frame_perform && node->output.layout == 1);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  double energy = 0.;
  for (int i = 0; i < 2 * rate; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / rate);
    double sample = node->output.buf[frame];
    assert(isfinite(sample) && fabs(sample) < 1.);
    energy += sample * sample;
    if (i > 1.9 * rate) {
      assert(fabs(sample) < 1e-8);
    }
  }
  assert(energy > 0.01 && node->trig_end);
}

// Every eighth sample of the upstream Pipe and Boom attacks at 48 kHz.
void check_attack(Node *node, int model) {
  const double reference[][4] = {
    {-0.198173776, 0.210253172, -0.076820583, 0.195629153},
    {0.165082698, 0.063572044, 0.219332771, 0.232356405}
  };
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < 32; i++) {
    node->frame_perform(node, node->state_ptr, inputs, i, 1. / 48000.);
    if (i % 8 == 7) {
      assert(fabs(node->output.buf[i] - reference[model][i / 8]) < 0.0001);
    }
  }
}

static int demo_hits;

Node *demo_play(Node *node) {
  check_hit(node, 48000.);
  demo_hits++;
  return node;
}

void check_demo(int expected) {
  assert(demo_hits == expected);
}

void check_ring(Node *node) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i <= 192; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / 48000.);
    double expected = i == 96 ? 1. : (i == 192 ? 0.5 : 0.);
    assert(fabs(node->output.buf[frame] - expected) < 1e-8);
  }
}
''')
    probe = tmp / 'probe.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-I', ROOT, helper, '-o', probe], check=True)

    kit = (SOPHIE / 'SophieKit.ylc').read_text()
    (tmp / 'SophieKit.ylc').write_text(kit.replace('open libs/audio_jit/DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    example = (SOPHIE / 'Sophie.ylc').read_text()
    checks = [f'let _ = dlopen "{probe}";', 'let demo_play = extern fn Ptr -> Ptr;',
              example.replace('|> play_node;', '|> demo_play;').replace('demo () |> play_pattern 0.;', ''),
              'let check_demo = extern fn Int -> ();', 'let sequence = demo ();', 'check_demo 0;',
              'let check_hit = extern fn Ptr -> Double -> ();',
              'let check_ring = extern fn Ptr -> ();',
              'let taps = @Audio fn () -> Sophie.ring 2. 50. 100. 100. (trig 0.);;',
              'check_ring (taps ());',
              'let check_attack = extern fn Ptr -> Int -> ();']
    for index, model in enumerate(('pipe', 'boom')):
        checks += [f'let attack_{model} = @Audio fn () -> Sophie.hit Sophie.{model} '
                   '38. 0. 40. 65. 0. 50. 0.3 0. 55. 1.;;',
                   f'check_attack (attack_{model} ()) {index};']
    for rate in (44100, 48000):
        for voice in [f'Sophie.{pad} 1.' for pad in PADS] + ['bass 34. 0.27 1.', 'bubble 77. 1.', 'fizz 1.']:
            checks.append(f'check_hit ({voice}) {rate}.;')
    hook = [1] * 6 + [2]
    answer = [1] * 4
    hits = 0
    for count in hook + answer + [1] * 3 + hook + answer + [1]:
        hits += count
        checks += ['sequence ();', f'check_demo {hits};']
    checks.append(f'match sequence () with | None -> check_demo {hits} | _ -> check_demo -1;')
    checks.append('print "Sophie passed\\n";')
    script = tmp / 'test.ylc'
    script.write_text('\n'.join(checks))
    result = subprocess.run([ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, script],
                            cwd=ROOT, capture_output=True, text=True, timeout=90)
    assert result.returncode == 0 and 'Sophie passed' in result.stdout, result.stdout + result.stderr
    print('Sophie passed')
