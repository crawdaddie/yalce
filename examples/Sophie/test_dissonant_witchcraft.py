"""Render the HYPERVAULT bank without opening an audio device."""
from pathlib import Path
import subprocess
import tempfile

SOPHIE = Path(__file__).resolve().parent
ROOT = SOPHIE.parents[1]
KIT = SOPHIE / 'DissonantWitchcraft.ylc'
bank = KIT.read_text()
names = """
basscold1 basscold2 bassfm bassgel bassgnrl basshard bassjust bassplspwm basspwr1 basspwr2
bassshred bassspire bassthnk bd1 bd2a bd2b bd3 bd4bdy bd4lyr bd5meg808 bd6 bd7low bd7main
bd7rmbl bd8scrtch bdclick1 bdclick2 bdclick3 bdcrunch1 bdcrunch2 bdcrunch3 bdponybdy
bdponyclk bdponycrn bdshopbdy bdshopclk bdshopcrn clank1 clank2 clank3 clank4a clank4b
clank4c clank5 clank6 clanklyrhi clanklyrlo clankm1 clankm2a clankm2b clankm3 clankm4
clankm5a clankm5b clankm6 clankrev1 clankrev2 drmhh drmhtom1 drmhtom2 drmhtom3 drmhtom4
drmrs drmsnpny drmsnpnyly drmsnpop drmsnpoply drmsnwhip1 drmsnwhip2 drmsnwhip3 drmsnwire
dubmrph fxacid fxacidpls fxbln1 fxbln2 fxbubbl1 fxbubbl2 fxcat fxcavi fxdrip1 fxdrip2
fxelectr fxgltch1 fxgltch2 fxgrwl fxhail fxlava fxplastic fxpny1 fxpny2 fxpong fxslurp
fxspit fxswsh fxvyz fxwater fxwndw fxzap ldblip ldbrssy ldbrth ldcold1 ldcold2 ldcreep
lddiam ldgel ldhrn1 ldhrn2 ldhrn3 ldjust ldjustlyr ldrub ldtrumpet lsbling1 lsbling2
lsbling3 lsbling4 padfairy padsteow padsttrill sid1 sid2 stabras stbln stdreamy stpnyorgn
stsacred
""".split()
assert len(names) == len(set(names)) == 128

with tempfile.TemporaryDirectory(prefix='ylc-vault-') as tmp:
    tmp = Path(tmp)
    (tmp / 'Bank.ylc').write_text(bank.replace('open libs/audio_jit/DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    probe = tmp / 'probe.c'
    probe.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>
#include <stdlib.h>

double check_voice(Node *node, double rate) {
  assert(node && node->frame_perform && node->output.layout == 1);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  double energy = 0.;
  for (int i = 0; i < 4 * rate && !node->trig_end; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / rate);
    double sample = node->output.buf[frame];
    assert(isfinite(sample) && fabs(sample) <= 1.);
    energy += sample * sample;
  }
  assert(energy > 0.001 && node->trig_end);
  return energy;
}

void check_patch(Node *stock, Node *edited, Node *reset) {
  // Replay the same Swarmer jitter for each comparison.
  srand(1);
  double original = check_voice(stock, 48000.);
  srand(1);
  assert(fabs(check_voice(edited, 48000.) - original) > 0.001);
  srand(1);
  assert(fabs(check_voice(reset, 48000.) - original) < 0.000001);
}
''')
    lib = tmp / 'probe.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-I', ROOT, probe, '-o', lib], check=True)
    lines = ['open Bank;', 'open libs/persistence/Persistence;', f'let _ = dlopen "{lib}";',
             'let check_voice = extern fn Ptr -> Double -> Double;']
    editor = (SOPHIE / 'DN2Editor.ylc').read_text()
    lines.extend([
        editor[editor.index('let voice ='):editor.index('let play =')],
        'let check_patch = extern fn Ptr -> Ptr -> Ptr -> ();',
        'let stock = DissonantWitchcraft.basshard (patch[0]) (patch[1]) (patch[2]);',
        'let index = pmap voice;',
        'patch[index "depth"] := 72.;',
        'let edited = synth voice patch;',
        'reset ();',
        'check_patch stock edited (synth voice patch);',
    ])
    for hz, length, rate in [(110, 0.1, 44100), (261.63, 0.2, 48000), (523.25, 0.42, 48000)]:
        for name in names:
            voice = f'DissonantWitchcraft.{name} {float(hz)} {length} 1.'
            lines.append(f'check_voice ({voice}) {rate}.;')
    lines.append('print "Bank passed\\n";')
    script = tmp / 'check.ylc'
    script.write_text('\n'.join(lines))
    result = subprocess.run([ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, script],
                            cwd=ROOT, capture_output=True, text=True, timeout=180)
    assert result.returncode == 0 and 'Bank passed' in result.stdout, result.stdout + result.stderr
    print('Bank passed')
