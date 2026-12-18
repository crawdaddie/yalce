# Native full LTO implementation plan

Work on `native-lto`, based on `cache-jit` at `065516e3d`. Read
[AGENTS.md](../AGENTS.md). Keep the original checkout untouched.

## Goal

Add opt-in `ylc --exe --lto -O3 -o app script.ylc`. Optimize the generated
program and YLC runtime together. Keep ordinary native builds, JIT, REPL,
object output and shared libraries unchanged. Defer ThinLTO and static
linking of the engine, GUI and editor libraries.

```text
script + imports -> LLVM module + main -> bitcode --------+
                                                          +-> LLD full LTO -> app
runtime C -> matching Clang -> bitcode -> llvm-ar --------+
shared libraries -----------------------------------------> dynamic dependencies
```

## Steps

1. **Write tests first.** Extend [test_executable.py](../test/test_executable.py).
   Verify that an LTO request actually reaches the linker with bitcode.
   A successful launch alone cannot detect an ignored flag. Cover imports,
   arguments, paths with spaces, automatic shared library discovery and
   explicit `--link`. Reject `--lto` without `--exe`. Force a failed link and
   assert that an existing output survives. Record the initial failures.

2. **Build a separate runtime archive.** Follow the existing
   [runtime target](../Makefile#L241) and [frame rule](../libs/audio_jit/Makefile#L85).
   Add a `runtime-lto` target producing `build/libylc_runtime_lto.a`.
   Use Clang and llvm-ar from the selected LLVM toolchain. Compile
   `ylc_stdlib.c`, `cor.c`, `common.c`, `ylc_persist.c` and the runtime-only
   part of `audio_jit.c` with `-flto=full`. Preserve include paths, defines
   (especially `YLC_AUDIO_RUNTIME_ONLY`), PIC and header dependencies.
   Isolate objects from ordinary builds. Keep LTO tools optional.

3. **Wire the CLI.** Follow [main.c](../lang/main.c) and
   [config.h](../lang/config.h). Validate the flag before execution.
   Document setup, supported platforms, optimization levels and linker
   selection in [README.md](../README.md#L38). Report missing tools or
   archive with an actionable diagnostic. Never silently disable LTO.

4. **Preserve IR until link time.** Keep [ORC's native path](../lang/backend_llvm/orc.c#L487)
   and its existing internalization, optimization and verification.
   In [executable.c](../lang/backend_llvm/executable.c#L160), add `main`
   before writing bitcode with `LLVMWriteBitcodeToFile`. Check its return
   status separately from native emission. Reuse temporary file cleanup
   and atomic output publication.

5. **Link with the matching toolchain.** On Linux use Clang with
   `-flto=full -fuse-ld=lld` and the requested optimization level. Use the
   LTO archive in both existing archive positions. Preserve argument-vector
   execution, library discovery, rpaths, callback retention, user link
   arguments and failure diagnostics. Keep ordinary `CC` behavior intact.
   Check platform support before selecting linker flags.

## Verification

Run from the worktree root. These commands assume the proposed target and flag.

```sh
make -j4
python3 test/test_executable.py
make -j4 runtime-lto
python3 test/test_executable.py
make -C examples/audio_edit native
build/ylc --exe --lto -O3 --verify-ir -o examples/audio_edit/build/editor-lto examples/audio_edit/editor.ylc
```

Ensure the second test run exercises LTO. Check archive members with
`llvm-ar` and `llvm-dis`. Confirm cross-module optimization with saved linker
IR or disassembly. Verify the executable runs without YLC or LLVM on PATH.
Use [the editor tests](../examples/audio_edit/test.py#L23) to compare
playback and exported samples. The native Make target rebuilds the ordinary
editor, so point the test at the separate LTO binary explicitly.

Report commands, failures and platform coverage. Compare matched Clang/LLD
builds at O3. Measure `.text` with `size -A` and startup through the
[first-present hook](../examples/audio_edit/test_keys.c#L79). Keep timing
out of pass/fail assertions.

## Prior experiment

Temporary Linux LLVM 21 builds passed headless playback and export checks.
Full LTO reduced editor `.text` from 67,102 to 59,694 bytes. Median empty
startup over 40 launches per build was 8.18 ms ordinary and 8.39 ms with
LTO. No startup gain established. macOS and hardware audio remain unverified.
