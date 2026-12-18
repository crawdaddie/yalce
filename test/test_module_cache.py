"""Independent imported MIR/object reuse across source callers."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 60
INT = 'import std/Math; print `value={Math.clamp 0 10 12}\\n`; ()'
DOUBLE = ('let unrelated = 99; let padding = [|1., 2.|]; import std/Math; '
          'print `value={Math.clamp 0. 1. 2. == 1. && Math.PI > 3.}\\n`; ()')

with tempfile.TemporaryDirectory(prefix='ylc-module-cache-') as directory:
    root = Path(directory)
    env = dict(os.environ, YLC_MODULE_CACHE='debug', XDG_CACHE_HOME=str(root / 'cache'))
    storage = root / 'cache/ylc/modules'

    def run(name, source, expected, status, flags=(), environment=None):
        path = root / (name + '.ylc')
        path.write_text(source)
        result = subprocess.run([str(ROOT / 'build/ylc'), '--debug-cache', '--base', str(ROOT), *flags, str(path)],
                                cwd=ROOT, env=environment or env, text=True,
                                capture_output=True, timeout=TIMEOUT)
        output = result.stdout + result.stderr
        assert result.returncode == 0, output
        assert expected in result.stdout.splitlines(), output
        if status:
            assert 'module-cache ' + status in result.stderr, output
        if status == 'hit':
            assert 'parse=0 infer=0 mir=0 native=0' in result.stderr, output
            assert 'native=0 decode=1' in result.stderr, output
        return result

    def rewrite_manifest(entry):
        manifest = entry / 'manifest'
        lines = manifest.read_text().splitlines()
        lines[2] = sha256((entry / 'module.mir').read_bytes()).hexdigest()
        lines[3] = sha256((entry / 'module.o').read_bytes()).hexdigest()
        manifest.write_text('\n'.join(lines) + '\n')

    assert 'native=1 decode=1' in run('int', INT, 'value=10', 'miss').stderr
    entry = next(storage.iterdir())
    run('double', DOUBLE, 'value=True', 'hit')
    run('concrete', 'import std/Math; print `value={Math.ilog10 1000 == 3 && '
        'Math.rrand 7. 7. == 7. && Math.sqrt 9. == 3.}\\n`; ()', 'value=True', 'hit')
    for suffix in ('', '.'):
        run('array' + ('double' if suffix else 'int'), 'import std/Math; '
            f'let arr = Math.shuffle_ip [|1{suffix}, 2{suffix}, 3{suffix}|]; '
            f'print `value={{arr[0] + arr[1] + arr[2] == 6{suffix}}}\\n`; ()',
            'value=True', 'hit')
    run('callback', 'import std/Math; let mark = fn () -> print "called\\n";; '
        'Math.chance 1. mark; ()', 'called', 'hit')

    # An exported effect runs once despite repeated import/open aliases.
    (root / 'Leaf.ylc').write_text('let value = 42; let initialized = print "module-init\\n";')
    aliases = 'print "before-import\\n"; import Leaf; open Leaf; import Leaf; print `value={value}\\n`; (1, 2)'
    for status in ('miss', 'hit'):
        output = run('aliases', aliases, 'value=42', status)
        assert output.stdout.splitlines() == ['before-import', 'module-init', 'value=42'], output.stdout
    leaf_entry = next(path for path in storage.iterdir() if path != entry)

    # Missing/partial and checksum-invalid pairs rebuild from source.
    for member in ('module.mir', 'module.o', 'manifest'):
        (entry / member).write_bytes(b'truncated')
        run('repair', DOUBLE, 'value=True', 'miss')
        run('repaired', INT, 'value=10', 'hit')
    (entry / 'module.o').unlink()
    run('missing', DOUBLE, 'value=True', 'miss')

    # Checksums alone cannot authorize invalid object bytes.
    (entry / 'module.o').write_bytes(b'not an object')
    rewrite_manifest(entry)
    run('invalid_native', DOUBLE, 'value=True', 'miss')
    run('valid_native', INT, 'value=10', 'hit')

    # Foreign objects are repaired from typed MIR before any initializer runs.
    shutil.copyfile(leaf_entry / 'module.o', entry / 'module.o')
    rewrite_manifest(entry)
    output = run('wrong_native', DOUBLE, 'value=True', 'miss')
    assert 'module-init' not in output.stdout, output.stdout
    assert 'parse=0 infer=0 mir=0 native=1' in output.stderr, output.stderr
    assert 'native=1 decode=1' in output.stderr, output.stderr
    run('repair_native', DOUBLE, 'value=True', 'hit')

    shutil.copyfile(leaf_entry / 'module.mir', entry / 'module.mir')
    rewrite_manifest(entry)
    run('wrong_mir', DOUBLE, 'value=True', 'miss')

    # Target settings and copied-module edits choose distinct revisions.
    run('optimization', DOUBLE, 'value=True', 'miss', ('-O0',))
    run('optimization_warm', DOUBLE, 'value=True', 'hit', ('-O0',))
    copied = root / 'MathCopy.ylc'
    copied.write_bytes((ROOT / 'std/Math.ylc').read_bytes())
    copied_source = DOUBLE.replace('std/Math', 'MathCopy').replace('Math.', 'MathCopy.')
    run('copy', copied_source, 'value=True', 'miss')
    copied.write_text(copied.read_text().replace('2147483647', '2147483646'))
    run('copy_edit', copied_source, 'value=True', 'miss')
    run('original', DOUBLE, 'value=True', 'hit')

    for status in ('miss', 'hit'):
        run('filter', 'import std/Arrays; let xs = Arrays.filter (fn x -> x > 1) [|1,2,3|]; '
            'let empty = Arrays.filter (fn x -> x > 3) [|1,2,3|]; '
            'print `value={xs[0] * 10 + xs[1]},{array_size empty}\\n`; ()', 'value=23,0', status)

    # Keep the original tail-recursive cons binding independent of Arrays.filter.
    (root / 'Cons.ylc').write_text("""
        let sum = fn xs n acc ->
          match n with
          | 0 -> acc
          | _ -> (
            let x::rest = xs;
            sum rest (n - 1) (acc + x)
          )
        ;;
    """)
    for status in ('miss', 'hit'):
        run('binding', 'import Cons; print `value={Cons.sum [1,2,3] 3 0}\\n`; ()',
            'value=6', status)
    run('repl', INT, 'value=10', 'hit', ('-i',))

    blocked = root / 'blocked'
    blocked.write_text('not a directory')
    blocked_env = dict(env, XDG_CACHE_HOME=str(blocked))
    run('storage', INT, 'value=10', 'bypass storage', environment=blocked_env)

    # Concurrent producers expose only complete manifests.
    shutil.rmtree(storage)
    with ThreadPoolExecutor(max_workers=2) as pool:
        results = list(pool.map(lambda index: run('concurrent' + str(index), DOUBLE,
                            'value=True', None), range(2)))
    assert all('module-cache miss' in r.stderr or 'module-cache hit' in r.stderr
               for r in results)
    run('after_writers', INT, 'value=10', 'hit')
    for directory in storage.iterdir():
        assert directory.stat().st_mode & 0o077 == 0
        for member in directory.iterdir():
            assert member.stat().st_mode & 0o077 == 0

print('Independent module cache passed')
