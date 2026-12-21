"""Source scripts retain state and plugin definitions without whole-script caching."""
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
    assert not CACHE_EVENT.search(result.stderr), result.stderr
    assert not (cache / 'ylc/jit').exists()
    return result


def check_session(result):
    # Each process initializes state once, regardless of earlier executions.
    assert result.stdout.count('initialized\n') == 1, result.stdout
    for expected in ('answer=42', 'updated=52', 'generic=True', 'redefined=102'):
        assert expected in result.stdout, result.stdout


with tempfile.TemporaryDirectory(prefix='ylc-cache-test-') as directory:
    root = Path(directory)
    path = root / 'script.ylc'
    path.write_text(SOURCE)
    cache = root / 'cache'
    flags = ['--debug-cache']

    # Initial scripts leave compiler state usable by later inputs.
    baseline = run(path, cache, ['--no-cache', '-i'], SESSION)
    check_session(baseline)
    assert not cache.exists()
    for _ in range(2):
        check_session(run(path, cache, [*flags, '-i'], SESSION))

    # Standalone execution also initializes once on each invocation.
    standalone = run(path, cache, flags)
    assert standalone.stdout == 'initialized\n', standalone.stdout
    assert run(path, cache, flags).stdout == standalone.stdout

    changed = run(path, cache, [*flags, '-O0', '-i'], SESSION)
    check_session(changed)
    path.write_text(SOURCE.replace('[|40|]', '[|41|]'))
    changed = run(path, cache, [*flags, '-i'], 'print `answer={add 2}\\n`;\n%quit\n')
    assert 'answer=43' in changed.stdout, changed.stdout

    # Diagnostic modes retain their normal compilation path.
    for mode in ('--dump-ir-pre', '--dump-ir', '--dump-mir', '-g'):
        run(path, cache, [*flags, mode])

    path.write_text('print `verified\\n`;\n')
    for _ in range(2):
        result = run(path, cache, [*flags, '--verify-ir'])
        assert result.stdout == 'verified\n', result.stdout

    # Plugins and retained synth definitions survive later REPL submissions.
    path.write_text(f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.ylc-plugin.so";
open libs/audio_jit/DSP_common;
let tone = @Audio fn hz -> sin_osc hz;;
print `audio ready\\n`;
''')
    audio_session = 'let node = tone 220.;\nprint `constructed\\n`;\n%quit\n'
    for _ in range(2):
        result = run(path, cache, [*flags, '-i'], audio_session)
        assert result.stdout.count('audio ready\n') == 1, result.stdout
        assert 'constructed\n' in result.stdout, result.stdout

print('Source scripts and REPL startup passed')
