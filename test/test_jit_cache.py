"""Check optional object caching and subsequent REPL use in fresh processes."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 30
CACHE_EVENT = re.compile(r'^cache (\w+) (.+?): (.+)$', re.MULTILINE)
SOURCE = '''
let state = [|40|];
let add = fn n: (Int) -> state[0] + n;;
let identity = fn x -> x;;
print `initialized\\n`;
'''
SESSION = '''print `answer={add 2}\\n`;
state[0] := 50;
print `updated={add 2}\\n`;
print `generic={identity true}\\n`;
let add = fn n: (Int) -> n + 100;;
print `redefined={add 2}\\n`;
%quit
'''


def run(path, cache, flags, session=''):
    result = subprocess.run(
        [str(ROOT / 'build/ylc'), *flags, '--base', str(ROOT), str(path)],
        cwd=ROOT, env=dict(os.environ, XDG_CACHE_HOME=str(cache)),
        input=session, text=True, capture_output=True, timeout=TIMEOUT)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    assert not re.search(r'Error|failed|unresolved identifier', output), output
    for _, source, _ in CACHE_EVENT.findall(result.stderr):
        assert source == str(path), result.stderr
    return result


def events(result):
    return [(event, detail) for event, _, detail in CACHE_EVENT.findall(result.stderr)]


def check_session(result):
    # Mutable state must be initialized anew, including after a prior warm run.
    assert result.stdout.count('initialized\n') == 1, result.stdout
    for expected in ('answer=42', 'updated=52', 'generic=True', 'redefined=102'):
        assert expected in result.stdout, result.stdout


with tempfile.TemporaryDirectory(prefix='ylc-cache-test-') as directory:
    root = Path(directory)
    path = root / 'script.ylc'
    path.write_text(SOURCE)
    cache = root / 'cache'
    flags = ['--debug-cache']

    # A cached base script must leave compiler state usable by later inputs.
    baseline = run(path, cache, ['--no-cache', '-i'], SESSION)
    check_session(baseline)
    assert not events(baseline)
    assert not cache.exists()
    cold = run(path, cache, [*flags, '-i'], SESSION)
    check_session(cold)
    assert [event for event, _ in events(cold)] == ['miss', 'stored'], cold.stderr
    for _ in range(2):
        warm = run(path, cache, [*flags, '-i'], SESSION)
        check_session(warm)
        assert [event for event, _ in events(warm)] == ['hit'], warm.stderr

    # Session and standalone objects have distinct identities.
    standalone = run(path, cache, flags)
    assert [event for event, _ in events(standalone)] == ['miss', 'stored']
    assert events(standalone)[0][1] != events(cold)[0][1]
    assert [event for event, _ in events(run(path, cache, flags))] == ['hit']

    # Corrupt objects fall back without duplicating initialization.
    Path(events(cold)[0][1]).write_bytes(b'truncated')
    repaired = run(path, cache, [*flags, '-i'], SESSION)
    check_session(repaired)
    assert [event for event, _ in events(repaired)] == ['miss', 'stored']

    changed = run(path, cache, [*flags, '-O0', '-i'], SESSION)
    check_session(changed)
    assert [event for event, _ in events(changed)] == ['miss', 'stored']
    path.write_text(SOURCE.replace('[|40|]', '[|41|]'))
    changed = run(path, cache, [*flags, '-i'], 'print `answer={add 2}\\n`;\n%quit\n')
    assert 'answer=43' in changed.stdout, changed.stdout
    assert [event for event, _ in events(changed)] == ['miss', 'stored']

    # Diagnostic modes retain their normal compilation path.
    for mode in ('--dump-ir-pre', '--dump-ir', '--dump-mir', '-g'):
        assert not events(run(path, cache, [*flags, mode]))

    path.write_text('print `verified\\n`;\n')
    for expected in (['miss', 'stored'], ['hit']):
        result = run(path, cache, [*flags, '--verify-ir'])
        assert [event for event, _ in events(result)] == expected, result.stderr

    # Plugins and retained synth definitions must survive an initial cache hit.
    path.write_text(f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";
open libs/audio_jit/DSP_common;
let tone = @Audio fn hz -> sin_osc hz;;
print `audio ready\\n`;
''')
    audio_session = 'let node = tone 220.;\nprint `constructed\\n`;\n%quit\n'
    for expected in (['miss', 'stored'], ['hit']):
        result = run(path, cache, [*flags, '-i'], audio_session)
        assert [event for event, _ in events(result)] == expected, result.stderr
        assert result.stdout.count('audio ready\n') == 1, result.stdout
        assert 'constructed\n' in result.stdout, result.stdout

print('Object cache and cached REPL startup passed')
