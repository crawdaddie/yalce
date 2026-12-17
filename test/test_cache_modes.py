"""Default caching, quiet output and explicit disable/debug controls."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='ylc-cache-modes-') as directory:
    root = Path(directory)
    source = root / 'caller.ylc'
    source.write_text('import std/Math; print `value={Math.clamp 0 10 12}\\n`; ()')

    def run(cache, *flags):
        result = subprocess.run(
            [str(ROOT / 'build/ylc'), '--base', str(ROOT), *flags, str(source)],
            env=dict(os.environ, XDG_CACHE_HOME=str(cache), YLC_MODULE_CACHE='debug'),
            capture_output=True, text=True, timeout=30)
        assert result.returncode == 0, result.stdout + result.stderr
        assert result.stdout == 'value=10\n', result.stdout
        return result.stderr

    cache = root / 'enabled'
    assert not run(cache)
    bundles = list((cache / 'ylc/modules').glob('*/manifest'))
    assert len(bundles) == 1, bundles
    assert not run(cache)
    assert 'module-cache hit ' in run(cache, '--debug-cache')
    assert 'module-cache hit ' in run(cache, '--cache-debug')

    before = {p: p.stat().st_mtime_ns for p in cache.rglob('*') if p.is_file()}
    assert not run(cache, '--no-cache')
    assert before == {p: p.stat().st_mtime_ns for p in cache.rglob('*') if p.is_file()}
    for flags in (('--no-cache',), ('--no-cache', '--debug-cache'),
                  ('--debug-cache', '--no-cache')):
        disabled = root / 'disabled'
        assert 'hit ' not in run(disabled, *flags)
        assert not disabled.exists()

    source.write_text('print "value=10\\n"; ()')
    cache = root / 'whole-script'
    assert not run(cache)
    assert list((cache / 'ylc/jit').glob('*.o'))
    assert not run(cache)
    assert 'cache hit ' in run(cache, '--debug-cache')

print('Cache mode controls passed')
