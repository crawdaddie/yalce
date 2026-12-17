"""Inspect generated bundles without loading their code."""

from hashlib import sha256
import os
from pathlib import Path
import shutil
from struct import pack
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
YLC = ROOT / 'build/ylc'
INSPECT = ROOT / 'tools/inspect_module.ylc'
TIMEOUT = 60
FUNCTION_REF = 1
NULL_STRING = 0
INVALID_FUNCTION_INDEX = 0xffffffff


def run(env, *args):
    return subprocess.run([YLC, *args], cwd=ROOT, env=env, text=True,
                          capture_output=True, timeout=TIMEOUT)


def inspect(env, *args, status=0):
    result = run(dict(env, YLC_MODULE_CACHE='0'), '--no-cache', INSPECT, '--', *args)
    assert result.returncode == status, result.stdout + result.stderr
    return result


def build_bundles(root, env, storage, caller, expected):
    before = set(storage.glob('*'))
    path = root / 'caller.ylc'
    path.write_text(caller)
    result = run(env, '--debug-cache', '--base', ROOT, path)
    assert result.returncode == 0, result.stdout + result.stderr
    assert result.stdout.splitlines() == expected, result.stdout
    assert 'module-cache miss' in result.stderr, result.stderr
    return set(storage.glob('*')) - before


def rewrite_member(bundle, member, payload):
    (bundle / member).write_bytes(payload)
    path = bundle / 'manifest'
    manifest = path.read_text().splitlines()
    checksum_line = {'module.mir': 2, 'module.o': 3}[member]
    manifest[checksum_line] = sha256(payload).hexdigest()
    path.write_text('\n'.join(manifest) + '\n')


with tempfile.TemporaryDirectory(prefix='ylc-inspect-') as directory:
    root = Path(directory)
    cache = root / 'cache with spaces'
    storage = cache / 'ylc/modules'
    env = dict(os.environ, XDG_CACHE_HOME=str(cache), YLC_MODULE_CACHE='debug')

    entry, = build_bundles(root, env, storage,
                           'import std/Math; print `value={Math.clamp 0 10 12}\\n`; ()',
                           ['value=10'])
    result = inspect(env, entry)
    assert result.stderr == '', result.stderr
    for label in ('Manifest: ylc-module-bundle-v1', f'Key: {entry.name}',
                  'Checksums: module.mir valid', 'module.o valid',
                  f'Module: {ROOT / "std/Math.ylc"}', 'Initializer: function #0',
                  'Dependencies (', 'Exports (', 'PI : Double',
                  'clamp : ', 'Functions (', 'specialization of:', 'Globals (',
                  'Native object:', 'Sections:', 'Symbols:',
                  'defined, global', 'undefined, global'):
        assert label in result.stdout, (label, result.stdout)
    assert 'Typed MIR:' not in result.stdout and 'relocation +' not in result.stdout

    result = inspect(env, f'{entry}/', '--verbose')
    assert 'Typed MIR:' in result.stdout, result.stdout
    assert 'relocation +' in result.stdout, result.stdout

    # Inspect an effectful module with its original source removed.
    source = root / 'Leaf.ylc'
    marker = 'leaf-initializer-ran'
    source.write_text(f'let value = 42; let initialized = print "{marker}\\n";')
    leaf, = build_bundles(root, env, storage,
                          'import Leaf; print `value={Leaf.value}\\n`; ()',
                          [marker, 'value=42'])
    source.unlink()
    before = {path.name: path.read_bytes() for path in leaf.iterdir()}
    for options in ((), ('--verbose',)):
        result = inspect(env, leaf, *options)
        assert 'value : Int' in result.stdout, result.stdout
        assert marker not in result.stdout.splitlines(), result.stdout
        assert not result.stderr, result.stderr
    assert before == {path.name: path.read_bytes() for path in leaf.iterdir()}

    # Copy the nested fixture and its source dependency so both can be removed.
    math = root / 'InspectorMath.ylc'
    shutil.copyfile(ROOT / 'std/Math.ylc', math)
    helper = root / 'MathHelpers.ylc'
    fixture = (ROOT / 'test/fixtures/module_cache/MathHelpers.ylc').read_text()
    nested_marker = 'nested-initializer-ran'
    helper.write_text(fixture.replace('std/Math', math.stem).replace('Math.', f'{math.stem}.')
                      + f'\nlet initialized = print "{nested_marker}\\n";\n')
    caller = ('import MathHelpers; print `value={MathHelpers.unit 2. == 1. && '
              'MathHelpers.pi > 3.}\\n`; ()')
    nested_entries = build_bundles(root, env, storage, caller,
                                   [nested_marker, 'value=True'])
    assert len(nested_entries) == 2, nested_entries
    helper.unlink()
    math.unlink()
    nested, = [path for path in nested_entries
               if f'Module: {helper}' in inspect(env, path).stdout]
    dependency, = nested_entries - {nested}
    shutil.rmtree(dependency)

    before = {path.name: path.read_bytes() for path in nested.iterdir()}
    for options in ((), ('--verbose',)):
        result = inspect(env, nested, *options)
        assert not result.stderr, result.stderr
        assert nested_marker not in result.stdout.splitlines(), result.stdout
        for label in (f'Module: {helper}', f'module {math}', f'global {math}::PI',
                      f'owner: {helper}; definition: function {math}',
                      f'specialization of: function {math}', 'unit : (Double -> Double)'):
            assert label in result.stdout, (label, result.stdout)
    assert 'Typed MIR:' in result.stdout and 'relocation +' in result.stdout
    assert before == {path.name: path.read_bytes() for path in nested.iterdir()}

    # A v1 function reference stores its kind, module, optional name and index.
    encoded_path = os.fsencode(math) + b'\0'
    prefix = pack('<II', FUNCTION_REF, len(encoded_path)) + encoded_path + pack('<I', NULL_STRING)
    typed = before['module.mir']
    index = typed.index(prefix) + len(prefix)
    malformed = typed[:index] + pack('<I', INVALID_FUNCTION_INDEX) + typed[index + 4:]
    damaged = root / 'damaged' / nested.name
    shutil.copytree(nested, damaged)
    rewrite_member(damaged, 'module.mir', malformed)
    assert 'module.mir: invalid' in inspect(env, damaged, status=1).stderr

    assert 'Usage:' in inspect(env, status=2).stdout
    assert 'Usage:' in inspect(env, entry, '--unknown', status=2).stdout
    assert 'manifest' in inspect(env, root / 'absent', status=1).stderr

    # Copy the bundle so malformed inputs cannot alter the generated cache.
    copied = root / 'copy' / entry.name
    shutil.copytree(entry, copied)
    (copied / 'module.o').unlink()
    assert 'module.o' in inspect(env, copied, status=1).stderr
    (copied / 'module.o').symlink_to(entry / 'module.o')
    assert 'module.o' in inspect(env, copied, status=1).stderr
    (copied / 'module.o').unlink()
    shutil.copyfile(entry / 'module.o', copied / 'module.o')

    mir = copied / 'module.mir'
    truncated = mir.read_bytes()[:24]
    mir.write_bytes(truncated)
    assert 'module.mir: SHA256 mismatch' in inspect(env, copied, status=1).stderr
    rewrite_member(copied, 'module.mir', truncated)
    assert 'module.mir: invalid or truncated' in inspect(env, copied, status=1).stderr
    rewrite_member(copied, 'module.mir', (entry / 'module.mir').read_bytes())

    rewrite_member(copied, 'module.o', b'truncated object')
    assert 'module.o:' in inspect(env, copied, status=1).stderr
    rewrite_member(copied, 'module.o', (entry / 'module.o').read_bytes())

    renamed = copied.with_name('wrong-key')
    copied.rename(renamed)
    assert 'key does not match' in inspect(env, renamed, status=1).stderr
    renamed.rename(copied)
    (copied / 'manifest').write_bytes(b'truncated')
    assert 'manifest: invalid or truncated' in inspect(env, copied, status=1).stderr

print('Module bundle inspector passed')
