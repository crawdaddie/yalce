"""Native output embeds imports/runtime and never executes during compilation."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COMPILER = ROOT / "build/ylc"


def run(args, **kwargs):
    return subprocess.run([str(arg) for arg in args], text=True,
                          capture_output=True, timeout=60, **kwargs)


lto = sys.platform == "linux" and (ROOT / "build/libylc_runtime_lto.a").exists()
modes = [[], ["--lto"]] if lto else [[]]

with tempfile.TemporaryDirectory(prefix="ylc-executable-") as directory:
    root = Path(directory)
    source = root / "main.ylc"
    helper = root / "Helper.ylc"
    helper.write_text('print "import initialized\\n"; let value = 42;')
    source.write_text('import Helper; '
                      'let ylc_argc = extern fn () -> Int; '
                      'let ylc_argv = extern fn Int -> String; '
                      'print `value={Helper.value} argc={ylc_argc ()} arg={ylc_argv 0}\\n`; '
                      '(42, "aggregate result")')
    for flags in ([], ["-O0"], ["--cache", "--verify-ir"]):
        result = run([COMPILER, "--exe", *flags, source])
        assert result.returncode == 0, result.stderr
        assert not result.stdout, result.stdout
        result = run([root / "main", "hello"])
        assert result.returncode == 0, result.stderr
        assert result.stdout == "import initialized\nvalue=42 argc=1 arg=hello\n", result.stdout

    if lto:
        # LLD's reproducer captures the actual inputs, even after cleanup.
        archive = root / "link inputs.tar"
        result = run([COMPILER, "--exe", "--lto", "-O3", "--verify-ir", source,
                      "--link", f"-Wl,--reproduce={archive}"],
                     env=dict(os.environ, CC="/missing/native-cc"))
        assert result.returncode == 0, result.stderr
        with tarfile.open(archive) as inputs:
            program, = [f for f in inputs if Path(f.name).name.startswith("ylc-object-")]
            assert inputs.extractfile(program).read(4) == b"BC\xc0\xde"
            response, = [f for f in inputs if f.name.endswith("/response.txt")]
            args = inputs.extractfile(response).read()
            assert args.count(b"libylc_runtime_lto.a") == 2 and b"--lto-O3" in args
        result = run([root / "main", "hello"], env={"PATH": str(root)})
        assert result.returncode == 0, result.stderr
        assert result.stdout == "import initialized\nvalue=42 argc=1 arg=hello\n"

    # Copy the binary away and remove source/imports; no compiler is on PATH.
    output = root / "native output; literal"
    result = run([COMPILER, "--exe", "-o", output, source])
    assert result.returncode == 0, result.stderr
    standalone = root / "isolated"
    standalone.mkdir()
    binary = standalone / "program"
    shutil.copy2(output, binary)
    source.unlink()
    helper.unlink()
    result = run([binary, "independent"], cwd=standalone,
                 env={"PATH": str(standalone), "HOME": str(standalone)})
    assert result.returncode == 0, result.stderr
    assert result.stdout == "import initialized\nvalue=42 argc=1 arg=independent\n"

    source.write_text('print "ok\\n"; ()')
    for flags in (["--exe"], ["--exe", "-o"], ["--exe", "-i", source],
                  ["--exe", "--test", source], ["--exe", source, "--", "arg"], ["--exe", source, source],
                  ["--exe", "--emit-obj", root / "obj.o", source],
                  ["-o", output, source], ["--exe", "-o", source, source],
                  ["--exe", "-o", root / "missing/out", source]):
        result = run([COMPILER, *flags])
        assert result.returncode != 0, flags
        assert result.stderr, flags
    alias = root / "source-alias"
    alias.symlink_to(source)
    result = run([COMPILER, "--exe", "-o", alias, source])
    assert result.returncode != 0

    # Link a native dependency from a path containing spaces.
    native = root / "native helper.c"
    native.write_text("int native_value(void) { return 73; }")
    source.write_text('let native_value = extern fn () -> Int; print `{native_value ()}`; ()')
    for flags in modes:
        result = run([COMPILER, "--exe", *flags, source, "--link", native])
        assert result.returncode == 0, result.stderr
        assert run([root / "main"]).stdout == "73"
    assert run([COMPILER, "--exe", source, "--link"]).returncode != 0

    # Discover native symbols through an import, including a transitive library.
    libs = root / "native libs"
    libs.mkdir()
    leaf = libs / "libleaf.so"
    bridge = libs / "libbridge.so"
    subprocess.run(["cc", "-shared", "-fPIC", native, "-o", leaf], check=True)
    native.write_text("extern int native_value(void); int bridge(void) { return native_value(); }")
    soname = ["-Wl,-soname,libbridge.so"] if sys.platform == "linux" else []
    subprocess.run(["cc", "-shared", "-fPIC", native, leaf, *soname, "-o", bridge], check=True)
    (libs / "Helper.ylc").write_text('let _ = dlopen "./libbridge.so"; '
                                    'let native_value = extern fn () -> Int; '
                                    'let bridge = extern fn () -> Int;')
    caller = libs / "caller.ylc"
    caller.write_text('import Helper; print `{Helper.bridge () + Helper.native_value ()}`; ()')
    for flags in modes:
        result = run([COMPILER, "--exe", *flags, "-o", output, caller])
        assert result.returncode == 0, result.stderr
        result = run([output], cwd=standalone, env={"PATH": str(standalone)})
        assert result.returncode == 0 and result.stdout == "146", result.stderr

    # Failed compilation/linking must preserve an existing artifact.
    output.write_text("preserve")
    for flags in modes:
        result = run([COMPILER, "--exe", *flags, "-o", output, caller,
                      "--link", "-lmissing_ylc_library"])
        assert result.returncode != 0 and "Native linking failed" in result.stderr
        assert output.read_text() == "preserve"

    for content, environment in (
        ("let invalid = ;", os.environ),
        ('let missing_native_symbol = extern fn () -> (); missing_native_symbol ();', os.environ),
        ('print "ok"; ()', dict(os.environ, CC="/missing/native-cc")),
    ):
        source.write_text(content)
        result = run([COMPILER, "--exe", "-o", output, source], env=environment)
        assert result.returncode != 0, result.stdout + result.stderr
        assert output.read_text() == "preserve"
    assert not list(root.glob("*.??????")), "temporary output leaked"

    source = root / "extensionless"
    source.write_text('print "ok\\n"; ()')
    result = run([COMPILER, "--exe", source])
    assert result.returncode == 0, result.stderr
    assert run([root / "extensionless.out"]).stdout == "ok\n"

    result = run([COMPILER, "--lto", source])
    assert result.returncode != 0 and "--lto requires --exe" in result.stderr, result.stderr
    if sys.platform == "linux" and not lto:
        result = run([COMPILER, "--exe", "--lto", source])
        assert result.returncode != 0 and "make runtime-lto" in result.stderr

print("native executable tests passed", "(including LTO)" if lto else "(LTO skipped)")
