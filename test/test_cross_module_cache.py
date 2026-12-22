"""Independent artifacts across nested imports and distinct callers."""
from pathlib import Path
from hashlib import sha256
import shutil
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='ylc-cross-module-') as directory:
    root = Path(directory)
    env = dict(os.environ, YLC_MODULE_CACHE='debug', XDG_CACHE_HOME=str(root / 'cache'))

    def run(name, source, statuses, expected=('value=True',), flags=('--debug-cache',), environment=None):
        path = root / (name + '.ylc')
        path.write_text(source)
        result = subprocess.run([str(ROOT / 'build/ylc'), '--base', str(ROOT), *flags, str(path)],
                                cwd=ROOT, env=environment or env, text=True, capture_output=True, timeout=60)
        assert result.returncode == 0, result.stdout + result.stderr
        assert result.stdout.splitlines() == list(expected), result.stdout + result.stderr
        for module, status in statuses.items():
            lines = [line for line in result.stderr.splitlines()
                     if line.startswith('module-cache ' + status + ' ') and module in line]
            assert lines, result.stderr
            if status == 'hit':
                assert all('parse=0 infer=0 mir=0 native=0' in line for line in lines), result.stderr
        return result

    prefix = 'import test/fixtures/module_cache/MathHelpers; '
    run('int', prefix + 'print `value={MathHelpers.choose [|3, 3|] == 3 && '
        'MathHelpers.unit 2. == 1. && MathHelpers.pi > 3.}\\n`; ()',
        {'MathHelpers.ylc': 'miss', '/std/Math.ylc': 'miss'})
    run('double', 'let padding = 99; ' + prefix +
        'print `value={MathHelpers.choose [|3., 3.|] == 3. && MathHelpers.unit 2. == 1.}\\n`; ()',
        {'MathHelpers.ylc': 'hit', '/std/Math.ylc': 'hit'})

    run('reexports', prefix +
        'print `value={MathHelpers.ilog10 1000 == 3 && MathHelpers.Math.PI > 3.}\\n`; '
        'MathHelpers.chance 1. (fn () -> print "called\\n";); ()',
        {'MathHelpers.ylc': 'hit', '/std/Math.ylc': 'hit'}, ('value=True', 'called'))

    run('relative_base', prefix +
        'print `value={MathHelpers.choose [|3., 3.|] == 3.}\\n`; ()',
        {'MathHelpers.ylc': 'hit', 'std/Math.ylc': 'hit'}, flags=('--debug-cache', '--base', '.'))

    # Parent revisions change independently; child edits invalidate their parents.
    child = root / 'MathChild.ylc'
    child.write_bytes((ROOT / 'std/Math.ylc').read_bytes())
    helper = root / 'Helper.ylc'
    helper.write_text('import MathChild; let unit = fn value: (Double) -> '
                      'MathChild.clamp 0. 1. value;; let choose = fn values -> '
                      'MathChild.array_choose values;;')
    source = ('import Helper; print `value={Helper.choose [|3, 3|] == 3 && '
              'Helper.unit 2. == 1.}\\n`; ()')
    statuses = {'/Helper.ylc': 'miss', '/MathChild.ylc': 'miss'}
    run('copy', source, statuses)
    helper.write_text(helper.read_text() + '\n# parent edit\n')
    edited = run('parent_edit', source,
                 {'/Helper.ylc': 'miss', '/MathChild.ylc': 'hit'})
    # Rebuilding the parent must leave the decoded child reusable.
    child_hit = next(line for line in edited.stderr.splitlines()
                     if line.startswith('module-cache hit ') and '/MathChild.ylc' in line)
    assert 'native=0 decode=1' in child_hit, edited.stderr
    stamp = child.stat()
    child.write_text(child.read_text().replace('v |> min mx |> max mn', 'mn |> min mx |> max mn'))
    os.utime(child, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
    source = source.replace('Helper.unit 2. == 1.', 'Helper.unit 2. == 0.')
    run('child_edit', source, statuses)
    run('caller_edit', 'let layout = [|1., 2.|]; ' + source,
        {'/Helper.ylc': 'hit', '/MathChild.ylc': 'hit'})

    # A direct and a transitive reference share the same Math object.
    run('diamond', 'import MathChild; ' + source.replace(
        'Helper.unit 2. == 0.', 'Helper.unit 2. == 0. && MathChild.PI > 3.'),
        {'/Helper.ylc': 'hit', '/MathChild.ylc': 'hit'})

    # Initialization stays at import sites inside parent initializers.
    (root / 'Leaf.ylc').write_text('print "leaf-init\\n"; let value = 42;')
    (root / 'Ordered.ylc').write_text('print "helper-before\\n"; import Leaf; '
        'print "helper-after\\n"; let value = Leaf.value;')
    ordered = ('print "caller-before\\n"; import Ordered; open Leaf; import Ordered; '
               'print `value={Ordered.value == value}\\n`; ()')
    expected = ('caller-before', 'helper-before', 'leaf-init', 'helper-after', 'value=True')
    for status in ('miss', 'hit'):
        run('ordered_' + status, ordered,
            {'/Leaf.ylc': status, '/Ordered.ylc': status}, expected)
    run('ordered_direct', 'import Leaf; ' + ordered,
        {'/Leaf.ylc': 'hit', '/Ordered.ylc': 'hit'},
        ('leaf-init', 'caller-before', 'helper-before', 'helper-after', 'value=True'))

    for name in ('Left', 'Right'):
        (root / (name + '.ylc')).write_text(
            f'print "{name}-before\\n"; import Leaf; print "{name}-after\\n"; '
            'let value = Leaf.value;')
    diamond = ('print "caller-before\\n"; import Left; import Right; open Leaf; '
               'print `value={Left.value == Right.value && value == 42}\\n`; ()')
    events = ('caller-before', 'Left-before', 'leaf-init', 'Left-after',
              'Right-before', 'Right-after', 'value=True')
    run('two_parents', diamond, {'/Left.ylc': 'miss', '/Right.ylc': 'miss',
                                 '/Leaf.ylc': 'hit'}, events)
    run('two_parents_warm', diamond, {'/Left.ylc': 'hit', '/Right.ylc': 'hit',
                                      '/Leaf.ylc': 'hit'}, events)

    (root / 'State.ylc').write_text('let cell = [|0|];')
    (root / 'StateParent.ylc').write_text('import State; let cell = State.cell; '
        'let bump = fn () -> State.cell[0] := State.cell[0] + 1;;')
    state_source = ('import StateParent; import State; StateParent.bump (); '
                    'import StateParent; print `value={State.cell[0] == 1 && '
                    'StateParent.cell[0] == 1}\\n`; ()')
    for status in ('miss', 'hit'):
        run('shared_state_' + status, state_source,
            {'/State.ylc': status, '/StateParent.ylc': status})

    # Corrupt dependency pairs rebuild without invalidating unchanged source keys.
    storage = root / 'cache/ylc/modules'
    ordered_entry = next(entry for entry in storage.iterdir()
                         if str(root / 'Ordered.ylc').encode() in (entry / 'module.mir').read_bytes())
    leaf_entry = next(entry for entry in storage.iterdir()
                      if str(root / 'Leaf.ylc').encode() in (entry / 'module.mir').read_bytes()
                      and entry != ordered_entry
                      and str(root / 'Left.ylc').encode() not in (entry / 'module.mir').read_bytes()
                      and str(root / 'Right.ylc').encode() not in (entry / 'module.mir').read_bytes())
    (leaf_entry / 'module.o').write_bytes(b'truncated')
    run('repair_child', ordered, {'/Leaf.ylc': 'miss', '/Ordered.ylc': 'hit'}, expected)
    (ordered_entry / 'module.mir').write_bytes(b'truncated')
    run('repair_parent', ordered, {'/Leaf.ylc': 'hit', '/Ordered.ylc': 'miss'}, expected)

    # Repair foreign native objects before initialization, retaining typed MIR.
    shutil.copyfile(leaf_entry / 'module.o', ordered_entry / 'module.o')
    manifest = ordered_entry / 'manifest'
    lines = manifest.read_text().splitlines()
    lines[3] = sha256((ordered_entry / 'module.o').read_bytes()).hexdigest()
    manifest.write_text('\n'.join(lines) + '\n')
    result = run('link_repair', ordered,
                 {'/Leaf.ylc': 'miss', '/Ordered.ylc': 'miss'}, expected)
    assert 'reason=native-load-failed' in result.stderr, result.stderr
    assert result.stderr.count('parse=0 infer=0 mir=0 native=1 decode=1') == 2, result.stderr
    run('after_link_repair', ordered,
        {'/Leaf.ylc': 'hit', '/Ordered.ylc': 'hit'}, expected)

    # Interpolated imports bypass discovery without speculative initialization.
    (root / 'Quoted.ylc').write_text('let value = `{(import Leaf; Leaf.value)}`;')
    result = run('interpolation', 'import Quoted; print `value={Quoted.value}\\n`; ()',
                 {}, ('leaf-init', 'value=42'))
    assert 'unsupported import graph' in result.stderr, result.stderr

    # Arrays must not force the entire import graph back to source.
    for status in ('miss', 'hit'):
        run('nested_' + status, 'import test/fixtures/module_cache/Helpers; '
            'print "ready\\n"; ()', {'/Helpers.ylc': status, '/std/Arrays.ylc': status},
            ('helpers initialized', 'ready'))

    # From methods belong to the trait, outside the module's public bindings.
    for status in ('miss', 'hit'):
        run('patterns_' + status, 'open std/Dynamics; open Patterns; '
            'let ctx = PatternCtx 100. 1. 0. [("note", Dynamic 60),]; '
            'let note = prop "note" 0 ctx.plist; print `value={note == 60}\\n`; ()',
            {'/Patterns.ylc': status, '/std/Dynamics.ylc': status})

    (root / 'Wrapped.ylc').write_text("""
        type Wrapped = | Wrap of Int;
        let read = fn value: (Wrapped) -> match value with | Wrap n -> n;;
        let Wrapped : From = module () ->
          let from_int = fn n: (Int) -> Wrap n;;
        ;
    """)
    for status in ('miss', 'hit'):
        run('from_' + status, 'open Wrapped; print `value={read 7 == 7}\\n`; ()',
            {'/Wrapped.ylc': status})

    # The normal debug flag enables imported-module diagnostics without an env var.
    flag_env = dict(env, XDG_CACHE_HOME=str(root / 'flag-cache'))
    flag_env.pop('YLC_MODULE_CACHE', None)
    for status in ('miss', 'hit'):
        result = run('flag_' + status, source,
            {'/Helper.ylc': status, '/MathChild.ylc': status},
            flags=('--debug-cache',), environment=flag_env)
        if status == 'miss':
            assert result.stderr.count('module-cache recompile ') == 2, result.stderr
            assert result.stderr.count('module-cache stored ') == 2, result.stderr
        else:
            assert 'module-cache recompile ' not in result.stderr, result.stderr
            assert 'module-cache stored ' not in result.stderr, result.stderr
            summaries = [line for line in result.stderr.splitlines() if line.startswith('module-cache hit ')]
            # A session hydrates each hit once; callers reuse its working graph.
            assert all('decode=1' in line for line in summaries), result.stderr
    child.write_text(child.read_text() + '\n# changed dependency\n')
    result = run('flag_dependency_edit', source,
        {'/Helper.ylc': 'miss', '/MathChild.ylc': 'miss'},
        flags=('--debug-cache',), environment=flag_env)
    assert result.stderr.count('module-cache recompile ') == 2, result.stderr
    assert result.stderr.count('module-cache stored ') == 2, result.stderr

    quiet_env = dict(flag_env, YLC_MODULE_CACHE='1')
    result = run('quiet', source, {}, flags=(), environment=quiet_env)
    assert 'module-cache ' not in result.stderr, result.stderr
    result = run('plain_cache', source, {}, flags=('--cache',), environment=flag_env)
    assert 'module-cache ' not in result.stderr, result.stderr

print('Cross-module cache passed')
