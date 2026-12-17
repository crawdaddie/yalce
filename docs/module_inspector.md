# Inspect a module cache bundle

Build YLC, then pass the directory containing `manifest`, `module.mir` and
`module.o`. Cache bundles live under `$XDG_CACHE_HOME/ylc/modules` or
`$HOME/.cache/ylc/modules`.

```sh
build/ylc tools/inspect_module.ylc -- "$bundle"
build/ylc tools/inspect_module.ylc -- "$bundle" --verbose
```

The inspector checks the manifest, directory key and member checksums. It
prints the module identity, initializer, dependencies, export types, function
ownership, globals, native sections and symbols. Use `--verbose` for the
typed MIR and native relocations.

Inspection reads the stored artifacts without linking the object or running
the module initializer. Nested references are shown by module path and symbol
or function index. Dependency bundles and source files can be absent.
The inspector verifies the recorded key against the directory name.
Recomputing the key requires the original source and compiler settings.
Exit status is 1 for unreadable, invalid or unsupported bundles and 2 for
incorrect arguments.

Run the integration test with `python3 test/test_module_inspect.py`.
