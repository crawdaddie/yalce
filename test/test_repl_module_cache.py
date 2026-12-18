"""Persist imported artifacts and code across interactive submissions."""
from pathlib import Path
from hashlib import sha256
import os
import shutil
import select
import time
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 60
ALLOCATOR_POISON = '165'

with tempfile.TemporaryDirectory(prefix='ylc-repl-cache-') as directory:
    root = Path(directory)
    env = dict(os.environ, XDG_CACHE_HOME=str(root / 'cache'),
               MALLOC_PERTURB_=ALLOCATOR_POISON)
    storage = root / 'cache/ylc/modules'
    prelude = root / 'prelude.ylc'
    prelude.write_text('import std/Math; ()')

    def run(lines=(), script=None, flags=('--debug-cache',), cwd=ROOT, base=ROOT):
        command = [str(ROOT / 'build/ylc'), *flags]
        if base:
            command.extend(['--base', str(base)])
        if lines:
            command.append('-i')
        if script:
            command.append(str(script))
        result = subprocess.run(command, input='\n'.join([*lines, '%quit', '']),
                                cwd=cwd, env=env, text=True, capture_output=True,
                                timeout=TIMEOUT)
        assert result.returncode == 0, result.stdout + result.stderr
        return result

    run(script=prelude)
    warm = run(['let padding = 71', 'import std/Math',
                'Math.clamp 0 10 12', 'Math.clamp 0. 1. 2.',
                'Math.ilog10 1000', 'padding + 1'])
    assert 'module-cache hit' in warm.stderr, warm.stdout + warm.stderr
    assert 'parse=0 infer=0 mir=0 native=0' in warm.stderr, warm.stderr
    assert 'native=0 decode=1' in warm.stderr, warm.stderr
    for expected in ('Int: 10', 'Double: 1', 'Int: 3', 'Int: 72'):
        assert expected in warm.stdout, warm.stdout + warm.stderr

    preloaded = run(['Math.clamp 0 10 12', 'Math.clamp 0. 1. 2.',
                     'let old = fn x -> Math.ilog10 x;;',
                     'let saved = old', 'let old = fn x -> x + 1;;',
                     'saved 1000', 'old 1000',
                     'let make = fn n: (Int) -> (fn x: (Int) -> Math.ilog10 x + n);;',
                     'let closure = make 7', 'closure 1000',
                     'let make = fn n: (Int) -> (fn x: (Int) -> x + n);;',
                     'closure 100',
                     'Math.ilog10 "bad"', 'let =', 'Math.ilog10 100',
                     'Math.clamp 0 1 "bad"', 'Math.clamp 0. 1. 2.',
                     'Math.clamp 0 10 12'], prelude)
    assert 'module-cache hit' in preloaded.stderr, preloaded.stderr
    for expected in ('Int: 10', 'Double: 1', 'Int: 3', 'Int: 1001', 'Int: 2', 'Int: 9'):
        assert expected in preloaded.stdout, preloaded.stdout + preloaded.stderr
    assert preloaded.stdout.splitlines().count('Double: 1.000000') == 2, preloaded
    assert preloaded.stdout.splitlines().count('Int: 10') == 3, preloaded

    failed = run(['import std/Math', 'let kept = 17',
                  'let ylc_cache_missing = extern fn Int -> Int;',
                  'let kept = ylc_cache_missing 1', 'kept', 'Math.ilog10 1000'])
    assert failed.stdout.splitlines().count('Int: 17') == 2, failed
    assert 'Int: 3' in failed.stdout, failed
    assert 'Error linking JIT module' in failed.stderr, failed.stderr

    opened = run(['import std/Math', 'open std/Math', 'clamp 0 10 12', 'clamp 0. 1. 2.',
                  'ilog10 1000'])
    assert 'Int: 10' in opened.stdout and 'Double: 1.000000' in opened.stdout, opened
    assert 'Int: 3' in opened.stdout and 'Error' not in opened.stderr, opened

    # New prompt specializations never rewrite imported bundles or cache callers.
    def bundles():
        return {str(p): (p.read_bytes(), p.stat().st_mtime_ns)
                for p in storage.rglob('*') if p.is_file()}

    before = bundles()
    run(['import std/Math', 'Math.clamp 0. 5. 8.', 'Math.clamp 0 7 9'], base=None)
    assert bundles() == before
    assert not list((root / 'cache/ylc/jit').glob('*'))

    # Cold prompt creates the same pair that a later script reuses.
    shutil.rmtree(storage)
    cold = run(['import std/Math', 'Math.ilog10 100'])
    assert 'module-cache miss' in cold.stderr, cold.stderr
    assert len(list(storage.glob('*/module.mir'))) == 1
    assert len(list(storage.glob('*/module.o'))) == 1
    math_entry = next(storage.iterdir())
    assert 'module-cache hit' in run(script=prelude).stderr

    for status in ('miss', 'hit'):
        nested = run(['import test/fixtures/module_cache/MathHelpers',
                      'MathHelpers.unit 2.', 'MathHelpers.choose [|3, 3|]',
                      'MathHelpers.choose [|4., 4.|]', 'MathHelpers.ilog10 1000'])
        assert 'MathHelpers.ylc' in nested.stderr, nested.stderr
        assert 'module-cache ' + status in nested.stderr, nested.stderr
        for expected in ('Double: 1.000000', 'Int: 3', 'Double: 4.000000'):
            assert expected in nested.stdout, nested.stdout + nested.stderr

    (root / 'State.ylc').write_text(
        'let cell = [|0|]; let initialized = print "state-init\\n"; '
        'let bump = fn () -> cell[0] := cell[0] + 1;;')
    (root / 'Parent.ylc').write_text(
        'let before = print "parent-before\\n"; import State; '
        'let after = print "parent-after\\n"; let cell = State.cell; '
        'let bump = fn () -> State.bump ();;')
    state_lines = ['let seed = 41', 'let prior = fn x: (Int) -> x + seed;;',
                   'let held = prior', 'held 1', 'import std/Math',
                   'let calc = fn x -> Math.ilog10 x;;', 'calc 1000',
                   'let capture = fn n: (Int) -> (fn x: (Int) -> Math.ilog10 x + n);;',
                   'let earlier = capture 8', 'earlier 1000',
                   'print "before\\n"; import Parent', 'held 2', 'calc 100', 'earlier 100',
                   'let later = capture 9', 'later 1000',
                   'Parent.bump ()', 'import State', 'State.cell[0]',
                   'open State', 'bump ()', 'Parent.cell[0]',
                   'import Parent', 'open State', 'cell[0]',
                   'let prior = fn x: (Int) -> x + 100;;', 'held 3', 'prior 3']
    for status in ('miss', 'hit'):
        state = run(state_lines, cwd=root)
        assert 'module-cache ' + status in state.stderr, state.stderr
        output = state.stdout.splitlines()
        for effect in ('state-init', 'parent-before', 'parent-after'):
            assert output.count(effect) == 1, state.stdout + state.stderr
        effects = [line for line in output if line in
                   ('before', 'state-init', 'parent-before', 'parent-after')]
        assert effects == ['before', 'parent-before', 'state-init', 'parent-after'], effects
        for expected in ('Int: 42', 'Int: 43', 'Int: 44', 'Int: 103',
                         'Int: 1', 'Int: 2', 'Int: 3', 'Int: 10', 'Int: 11', 'Int: 12'):
            assert expected in output, state.stdout + state.stderr
        assert output.count('Int: 2') >= 3, state.stdout + state.stderr

    # Unsupported later imports preserve cached definitions and mutable storage.
    mixed = run(['import std/Math', 'Math.ilog10 1000',
                 'import std/Arrays', 'Math.clamp 0 10 12',
                 'Math.clamp 0. 1. 2.'])
    assert 'Int: 10' in mixed.stdout and 'Double: 1.000000' in mixed.stdout, mixed

    # Invalid native bytes rebuild without poisoning existing prompt bindings.
    (math_entry / 'module.o').write_bytes(b'invalid object')
    manifest = (math_entry / 'manifest').read_text().splitlines()
    manifest[3] = sha256((math_entry / 'module.o').read_bytes()).hexdigest()
    (math_entry / 'manifest').write_text('\n'.join(manifest) + '\n')
    repaired = run(['let x = 81', 'import std/Math', 'Math.ilog10 100', 'x + 1'])
    assert 'Int: 2' in repaired.stdout and 'Int: 82' in repaired.stdout, repaired
    assert 'module-cache miss' in repaired.stderr, repaired.stderr

    # A valid foreign object fails before effects and preserves earlier owners.
    foreign = root / 'Foreign.ylc'
    foreign.write_text('let value = 29; let init = print "foreign-init\\n";')
    run(['import Foreign', 'Foreign.value'], cwd=root)
    foreign_entry = next(entry for entry in storage.iterdir()
                         if str(foreign).encode() in (entry / 'module.mir').read_bytes())
    shutil.copyfile(math_entry / 'module.o', foreign_entry / 'module.o')
    manifest = (foreign_entry / 'manifest').read_text().splitlines()
    manifest[3] = sha256((foreign_entry / 'module.o').read_bytes()).hexdigest()
    (foreign_entry / 'manifest').write_text('\n'.join(manifest) + '\n')
    recovered = run(['import std/Math', 'Math.ilog10 100', 'import Foreign',
                     'Foreign.value', 'Math.ilog10 1000', 'import Foreign'], cwd=root)
    assert 'reason=native-load-failed' in recovered.stderr, recovered.stderr
    assert recovered.stdout.splitlines().count('foreign-init') == 1, recovered
    assert 'Int: 29' in recovered.stdout and 'Int: 3' in recovered.stdout, recovered

    # Retained code and schemes survive removal of their original files.
    ephemeral = root / 'Ephemeral.ylc'
    ephemeral.write_text('let cell = [|5|]; let bump = fn () -> cell[0] := cell[0] + 1;;')
    process = subprocess.Popen([str(ROOT / 'build/ylc'), '--debug-cache', '-i'],
                               cwd=root, env=env, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    process.stdin.write(b'import Ephemeral; print "cache-ready\\n"\n')
    process.stdin.flush()
    prefix = b''
    deadline = time.monotonic() + TIMEOUT
    while b'\ncache-ready\n' not in prefix:
        ready, _, _ = select.select([process.stdout], [], [], max(0, deadline - time.monotonic()))
        assert ready, prefix
        chunk = os.read(process.stdout.fileno(), 4096)
        assert chunk, prefix
        prefix += chunk
    ephemeral.unlink()
    shutil.rmtree(storage)
    output, errors = process.communicate(b'Ephemeral.bump ()\nEphemeral.cell[0]\n%quit\n',
                                         timeout=TIMEOUT)
    assert process.returncode == 0 and b'Int: 6' in output, (prefix, output, errors)
    assert not storage.exists()

    shutil.rmtree(root / 'cache')
    disabled = run(['import std/Math', 'Math.ilog10 100'],
                   flags=('--no-cache', '--debug-cache'))
    assert 'module-cache hit' not in disabled.stderr
    assert not storage.exists()
    quiet = run(['import std/Math', 'Math.ilog10 100'], flags=())
    assert 'module-cache' not in quiet.stderr and 'Int: 2' in quiet.stdout, quiet

print('REPL module cache tests passed')
