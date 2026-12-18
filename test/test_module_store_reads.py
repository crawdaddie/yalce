"""Damaged bundle files must miss promptly and rebuild from source."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 5
MAX_BYTES = 64 * 1024 * 1024
MAX_MANIFEST = 1024
PRIVATE_FILE = 0o600
SHARED_FILE = 0o644
MEMBERS = ('manifest', 'module.mir', 'module.o')

with tempfile.TemporaryDirectory(prefix='ylc-store-reads-') as directory:
    root = Path(directory)
    env = dict(os.environ, XDG_CACHE_HOME=str(root / 'cache'))
    module = root / 'Leaf.ylc'
    module.write_text('let value = 42;')
    caller = root / 'caller.ylc'
    caller.write_text('import Leaf; print `value={Leaf.value}\\n`; ()')

    def run(status):
        result = subprocess.run([ROOT / 'build/ylc', '--debug-cache', caller],
                                env=env, capture_output=True, text=True,
                                timeout=TIMEOUT)
        assert result.returncode == 0, result.stdout + result.stderr
        assert result.stdout == 'value=42\n', result.stdout
        assert f'module-cache {status} {module} ' in result.stderr, result.stderr

    run('miss')
    entry, = (root / 'cache/ylc/modules').iterdir()
    run('hit')

    # Inspect before rebuilding: neither reader may block on special files.
    for member in MEMBERS:
        path = entry / member
        for kind in ('fifo', 'directory', 'symlink', 'oversized'):
            data = path.read_bytes()
            path.unlink()
            if kind == 'fifo':
                os.mkfifo(path, PRIVATE_FILE)
            elif kind == 'directory':
                path.mkdir()
            elif kind == 'symlink':
                target = root / 'target'
                target.write_bytes(data)
                path.symlink_to(target)
            else:
                limit = MAX_MANIFEST if member == 'manifest' else MAX_BYTES
                with path.open('wb') as stream:
                    stream.truncate(limit + 1)
                path.chmod(PRIVATE_FILE)
            result = subprocess.run([ROOT / 'build/ylc', '--no-cache',
                                     ROOT / 'tools/inspect_module.ylc', '--', entry],
                                    env=env, capture_output=True, text=True,
                                    timeout=TIMEOUT)
            assert result.returncode == 1, (member, kind, result.stdout, result.stderr)
            assert member in result.stderr, result.stderr
            try:
                run('miss')
            except subprocess.TimeoutExpired as error:
                raise AssertionError(f'module store blocked on {member}: {kind}') from error
            run('hit')

        # Executable cache files follow the JIT cache's private-file policy.
        path.chmod(SHARED_FILE)
        run('miss')
        assert path.stat().st_mode & 0o777 == PRIVATE_FILE
        run('hit')

print('Bounded module store reads passed')
