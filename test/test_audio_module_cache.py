"""Imported synth code survives fresh callers and REPL transitions, without devices."""
from pathlib import Path
import hashlib
import os
import subprocess
import shutil
import struct
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HELPER = r'''
#include "libs/engine/engine_core.h"
#include "lang/config.h"
#include <assert.h>
#include <math.h>
int cache_audio_init(void) {
  init_ctx();
  get_audio_ctx()->sample_rate = 48000;
  get_audio_ctx()->spf = 1. / 48000;
  return 0;
}
static int audio_init_calls;
int init_audio(void) { audio_init_calls++; return cache_audio_init(); }
int cache_audio_inits(int expected) { assert(audio_init_calls == expected); return 0; }
int cache_audio_check(NodeRef node, double left, double right) {
  const int frames = 32;
  NodeRef buffer = render_to_buf(frames, node);
  assert(buffer && (buffer->output.layout == 1 || buffer->output.layout == 2));
  int lanes = buffer->output.layout;
  for (int i = 0; i < frames; i++) {
    assert(fabs(buffer->output.buf[lanes * i] - left) < 1e-12);
    if (lanes == 2) { assert(fabs(buffer->output.buf[lanes * i + 1] - right) < 1e-12); }
  }
  return 0;
}
int cache_audio_state(NodeRef first, NodeRef second) {
  // Compare a delayed start and a short final block against frame dispatch.
  const int frames = BUF_SIZE + 17;
  assert(first != second && first->block_perform && second->frame_perform);
  first->frame_perform = NULL;
  second->block_perform = NULL;
  first->frame_offset = second->frame_offset = 7;
  NodeRef a = render_to_buf(frames, first);
  NodeRef b = render_to_buf(frames, second);
  assert(a && b && a->output.layout == 1 && b->output.layout == 1);
  for (int i = 0; i < frames; i++) {
    assert(fabs(a->output.buf[i] - b->output.buf[i]) < 1e-12);
  }
  assert(a->output.buf[frames - 1] > a->output.buf[0]);
  return 0;
}
int cache_audio_index(int actual, int expected) { assert(actual == expected); return 0; }
NodeRef cache_audio_node(NodeRef node) { return node; }
int cache_audio_interactive(void) {
  ylc_config.interactive_mode = true;
  return 0;
}
'''

def run(source, env, *flags, stdin=None, base=ROOT, cwd=None):
    result = subprocess.run([ROOT / 'build/ylc', '--debug-cache', '--base', base,
                             *flags, source], cwd=cwd or base, env=env, input=stdin,
                            text=True, capture_output=True, timeout=90)
    assert result.returncode == 0, result.stdout + result.stderr
    assert 'Error' not in result.stderr and 'Symbols not found' not in result.stderr, result.stderr
    return result


def hit(result, module):
    line = next((line for line in result.stderr.splitlines()
                 if line.startswith(f'module-cache hit {module} ')), '')
    assert line and 'parse=0 infer=0 mir=0 native=0' in line, result.stderr

with tempfile.TemporaryDirectory(prefix='ylc-audio-cache-') as name:
    tmp = Path(name)
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
                    '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
                    f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library)], check=True)
    env = dict(os.environ, XDG_CACHE_HOME=str(tmp / 'cache'), LD_PRELOAD=str(library))
    module = tmp / 'Voices.ylc'
    module.write_text('''
open test/fixtures/audio_jit/DSP_noinit;
print "voice-init\\n";
let mono = @Audio fn gain -> gain * 2.;;
let stereo = @Audio fn gain -> ~[gain, gain * 3.];;
let ramp = @Audio fn freq -> phasor freq;;
let Bank = module () ->
  let nested = @Audio fn gain -> gain * 5.;;
;
''')
    prelude = '''open Voices;
let cache_audio_init = extern fn () -> Int;
let cache_audio_check = extern fn Ptr -> Double -> Double -> Int;
let cache_audio_state = extern fn Ptr -> Ptr -> Int;
let cache_audio_interactive = extern fn () -> Int;
let cache_audio_node = extern fn Ptr -> Ptr;
let cache_audio_index = extern fn Int -> Int -> Int;
cache_audio_init ();
'''
    for index in range(2):
        caller = tmp / f'caller{index}.ylc'
        caller.write_text(prelude + f'''
let parent = @Audio fn x -> Bank.nested (mono x) * {index + 1}.;;
cache_audio_check (mono 2.) 4. 4.;
cache_audio_check (Bank.nested 2.) 10. 10.;
cache_audio_check (Filter.biquad 1. 0. 0. 0. 0. 2.) 2. 2.;
cache_audio_check (stereo 2.) 2. 6.;
cache_audio_check (parent 2.) {20 * (index + 1)}. {20 * (index + 1)}.;
cache_audio_state (ramp 100.) (ramp 100.);
let params = pmap mono;
cache_audio_index (params "gain") 0;
cache_audio_index (params "missing") (-1);
let defaults = synth_default [| 3. |] mono;
cache_audio_check (defaults []) 6. 6.;
print "render-ok";
''')
        result = run(caller, env, cwd=tmp if index else ROOT)
        assert 'render-ok' in result.stdout, result.stdout
        if index:
            hit(result, module)
    storage = tmp / 'cache/ylc/modules'
    snapshot = {p: hashlib.sha256(p.read_bytes()).hexdigest()
                for p in storage.glob('*/*')}
    common = ROOT / 'libs/audio_jit/DSP_common.ylc'
    prompt = '\n'.join([
        'open test/fixtures/audio_jit/DSP_noinit;',
        'let cache_audio_init = extern fn () -> Int;',
        'let cache_audio_check = extern fn Ptr -> Double -> Double -> Int;',
        'cache_audio_init ();',
        'let prompt_parent = @Audio fn x -> Filter.biquad 1. 0. 0. 0. 0. x;;',
        '(cache_audio_check (prompt_parent 3.) 3. 3.; print "prompt-ok\\n");', '%quit', ''])
    prompted = subprocess.run([ROOT / 'build/ylc', '--debug-cache', '-i', '--base', ROOT],
                              cwd=ROOT, env=env, input=prompt, text=True,
                              capture_output=True, timeout=90)
    assert prompted.returncode == 0 and 'prompt-ok\n' in prompted.stdout, prompted
    hit(prompted, common)
    assert snapshot == {p: hashlib.sha256(p.read_bytes()).hexdigest()
                        for p in storage.glob('*/*')}, 'Prompt code was persisted'

    source_result = run(caller, env, '--no-cache')
    assert source_result.stdout == result.stdout, (source_result.stdout, result.stdout)

    # Runtime opt-in to interactive mode must retain the script's nodes and code.
    interactive = tmp / 'interactive.ylc'
    interactive.write_text(prelude + '''let old = cache_audio_node (stereo 4.);
cache_audio_interactive ();
''')
    result = run(interactive, env, stdin='(cache_audio_check old 4. 12.; print "retained-ok\\n");\n\n%quit\n')
    hit(result, module)
    assert "retained-ok\n" in result.stdout, result.stdout
    result = run(interactive, env, '-i', stdin='(cache_audio_check old 4. 12.; print "retained-ok\\n");\n\n%quit\n')
    hit(result, module)
    assert "retained-ok\n" in result.stdout, result.stdout
    # Interpose only device startup, so the real DSP and Timezone sources are cached.
    heavy = tmp / 'heavy.ylc'
    heavy.write_text('open libs/audio_jit/Timezone;\n'
                     'open examples/Sophie/DissonantWitchcraft;\n'
                     'let cache_audio_check = extern fn Ptr -> Double -> Double -> Int;\n'
                     'let cache_audio_inits = extern fn Int -> Int;\n'
                     'cache_audio_check (Timezone.cosmic 8. 0.5 0.6 0.3 0. 0.) 0. 0.;\n'
                     'cache_audio_inits 1;\n')
    run(heavy, env)
    heavy_warm = run(heavy, env)
    for imported in ('std/Math.ylc', 'libs/audio_jit/DSP_common.ylc',
                     'libs/audio_jit/Task.ylc', 'libs/audio_jit/DSP.ylc',
                     'libs/audio_jit/Timezone.ylc',
                     'examples/Sophie/DissonantWitchcraft.ylc'):
        hit(heavy_warm, ROOT / imported)
    # Checksum-valid malformed descriptors must rebuild before initialization.
    storage = tmp / 'cache/ylc/modules'
    artifact = next(p for p in storage.glob('*/module.mir')
                    if str(module).encode() in p.read_bytes()[:512])
    inspect_env = dict(env)
    inspect_env.pop('LD_PRELOAD', None)
    inspected = subprocess.run([ROOT / 'build/ylc', '--no-cache',
                                ROOT / 'tools/inspect_module.ylc', '--', artifact.parent],
                               cwd=tmp, env=inspect_env, text=True, capture_output=True,
                               timeout=90)
    assert inspected.returncode == 0 and 'extension' in inspected.stdout, inspected
    assert 'loaded ' not in inspected.stderr, inspected.stderr
    provider = struct.pack('<I', len('audio_jit') + 1) + b'audio_jit\0'
    for corruption in ('version', 'state'):
        blob = bytearray(artifact.read_bytes())
        cursor = 0
        while True:
            index = blob.find(provider, cursor)
            assert index >= 0, 'Missing synth descriptor'
            offset = index + len(provider)
            version, words, strings, functions = struct.unpack_from('<IIII', blob, offset)
            if version == 2 and words >= 4 and strings >= 1 and functions == 5:
                break
            cursor = offset
        field = offset if corruption == 'version' else offset + 7 * 4
        struct.pack_into('<I', blob, field, 0xffffffff)
        artifact.write_bytes(blob)
        manifest = artifact.parent / 'manifest'
        lines = manifest.read_text().splitlines()
        lines[2] = hashlib.sha256(blob).hexdigest()
        manifest.write_text('\n'.join(lines) + '\n')
        rebuilt = run(caller, env)
        assert f'module-cache miss {module} ' in rebuilt.stderr, rebuilt.stderr
        assert rebuilt.stdout.count('voice-init\n') == 1, rebuilt.stdout
        hit(run(caller, env), module)

    # Change only a copied kernel resource; never touch a developer's live plugin.
    sandbox = tmp / 'sandbox'
    resources = ['libs/audio_jit/libaudio_jit.so', 'libs/engine/build/libyalce_synth.so',
                 'std/Dynamics.ylc', 'std/Maps.ylc', 'std/Hash.ylc',
                 'libs/audio_jit/build/osc_kernels.bc', 'libs/audio_jit/DSP_common.ylc',
                 'libs/audio_jit/Task.ylc', 'test/fixtures/audio_jit/DSP_noinit.ylc',
                 'std/Math.ylc']
    for resource in resources:
        target = sandbox / resource
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / resource, target, follow_symlinks=False)
    plugin_link = sandbox / 'libs/audio_jit/libaudio_jit.ylc-plugin.so'
    plugin_link.symlink_to('libaudio_jit.so')
    copied_module = sandbox / 'Voices.ylc'
    shutil.copy2(module, copied_module)
    copied_caller = sandbox / 'caller.ylc'
    copied_caller.write_text('open Voices; print "dependency-ok";\n')
    copied_env = dict(os.environ, XDG_CACHE_HOME=str(tmp / 'sandbox-cache'))
    copied_env.pop('LD_PRELOAD', None)
    run(copied_caller, copied_env, base=sandbox)
    hit(run(copied_caller, copied_env, base=sandbox), copied_module)
    bitcode = sandbox / 'libs/audio_jit/build/osc_kernels.bc'
    llvm_dis = shutil.which('llvm-dis-21') or '/usr/lib/llvm21/bin/llvm-dis'
    llvm_as = shutil.which('llvm-as-21') or '/usr/lib/llvm21/bin/llvm-as'
    ir = subprocess.check_output([llvm_dis, str(bitcode), '-o', '-'], text=True)
    ir += '\n!ylc_cache_test = !{!1234567}\n!1234567 = !{!"dependency revision"}\n'
    subprocess.run([llvm_as, '-o', str(bitcode)], input=ir, text=True, check=True)
    rebuilt = run(copied_caller, copied_env, base=sandbox)
    for imported in (copied_module, sandbox / 'libs/audio_jit/DSP_common.ylc'):
        assert f'module-cache miss {imported} ' in rebuilt.stderr, rebuilt.stderr
    hit(run(copied_caller, copied_env, base=sandbox), copied_module)

    plugin = sandbox / 'libs/audio_jit/libaudio_jit.so'
    with plugin.open('ab') as stream:
        stream.write(b'\0')  # ELF ignores trailing data; executable behavior is unchanged.
    revised = run(copied_caller, copied_env, base=sandbox)
    assert f'module-cache miss {copied_module} ' in revised.stderr, revised.stderr
    hit(run(copied_caller, copied_env, base=sandbox), copied_module)

    print('Imported audio render, state, defaults, namespaces, and REPL lifetime passed')
