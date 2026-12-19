"""Plugin-owned resource discovery and invalidation without audio dependencies."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 30

with tempfile.TemporaryDirectory(prefix='ylc-plugin-cache-') as directory:
    root = Path(directory)
    library = root / 'provider.so'
    resource = root / 'compiler.data'
    resource.write_text('first revision')
    command = ['cc', '-shared', '-fPIC', '-I', str(ROOT / 'lang'),
               str(ROOT / 'test/fixtures/module_cache/provider.c'),
               '-o', str(library)]
    if sys.platform == 'darwin':
        command.extend(['-undefined', 'dynamic_lookup'])
    subprocess.run(command, check=True, timeout=TIMEOUT)
    env = dict(os.environ, XDG_CACHE_HOME=str(root / 'cache'),
               YLC_TEST_PLUGIN=str(library), YLC_TEST_RESOURCE=str(resource))
    module = root / 'Provider.ylc'
    caller = root / 'caller.ylc'
    caller.write_text('import Provider; print `value={Provider.value}\\n`; ()')

    def declare(identity='cache_test v1'):
        module.write_text(f'# module-cache-plugin {identity}\n'
                          'let _ = dlopen "./provider.so";\nlet value = 42;\n')

    def run(status=None, environment=env):
        result = subprocess.run([ROOT / 'build/ylc', '--debug-cache', caller],
                                cwd=root, env=environment, capture_output=True,
                                text=True, timeout=TIMEOUT)
        assert result.returncode == 0, result.stdout + result.stderr
        assert result.stdout == 'value=42\n', result.stdout + result.stderr
        if status:
            assert f'module-cache {status} {module} ' in result.stderr, result.stderr
        else:
            assert 'module-cache hit ' not in result.stderr, result.stderr
            assert 'module-cache miss ' not in result.stderr, result.stderr
        return result.stderr

    module.write_text('# import Missing; open Missing; dlopen\n'
                      'let dlopen_count = "open file, import Missing, dlopen";\n'
                      'let value = 42;')
    run('miss')
    assert 'parse=0 infer=0 mir=0 native=0 decode=1' in run('hit')

    module.write_text('# module-cache-plugin cache_test v1\n'
                      '# dlopen is declared below\n'
                      '  let  _ =  dlopen  "./provider.so" ; # load once\n'
                      'let value = 42;')
    run('miss')
    run('hit')

    resource.write_text('updated resource')
    run('miss')

    module.write_text(module.read_text() + 'let _ = dlopen "./provider.so";\n')
    run()

    declare()
    run('miss')
    run('hit')
    resource.write_text('second revision')
    run('miss')
    run('hit')

    # Undeclared dlopen of a constructor-registering provider still caches,
    # keyed on the resources it contributes.
    module.write_text('let _ = dlopen "./provider.so";\nlet value = 42;\n')
    run('miss')
    run('hit')
    resource.write_text('plain revision')
    run('miss')
    run('hit')

    # A truly plain library contributes no providers and caches too.
    plain = root / 'plain.c'
    plain.write_text('int plain_value(void) { return 7; }\n')
    subprocess.run(['cc', '-shared', '-fPIC', str(plain), '-o', root / 'plain.so'],
                   check=True, timeout=TIMEOUT)
    module.write_text('let _ = dlopen "./plain.so";\nlet value = 42;\n')
    run('miss')
    run('hit')

    # A provider must accept the library and supply readable resources.
    declare()
    run(environment=dict(env, YLC_TEST_PLUGIN=str(root / 'wrong.so')))
    resource.unlink()
    run()
    resource.write_text('second revision')
    for identity in ('cache_test v2', 'missing v1', 'cache_test v0',
                     'cache_test v4294967296'):
        declare(identity)
        run()

    # Entry loads run on every invocation, even when imports hit.
    helper = root / 'helper.c'
    helper.write_text('''#include <stdio.h>
__attribute__((constructor)) static void loaded(void) { fputs("value=", stdout); }
int entry_value(void) { return 42; }
''')
    subprocess.run(['cc', '-shared', '-fPIC', helper, '-o', root / 'helper.so'],
                   check=True, timeout=TIMEOUT)
    module.write_text('let entry_value = extern fn () -> Int; '
                      'let value = entry_value ();')
    caller.write_text('let _ = dlopen "./provider.so";\n'
                      'let _ = dlopen "./helper.so";\n'
                      'import Provider; print `{Provider.value}\\n`; ()')
    run('miss')
    run('hit')
    resource.write_text('third revision')
    run('miss')
    run('hit')
    with (root / 'helper.so').open('ab') as stream:
        stream.write(b'\0')
    run('miss')
    run('hit')
    resource.unlink()
    assert 'unavailable compiler plugin resources' in run()

print('Generic plugin cache resources passed')
