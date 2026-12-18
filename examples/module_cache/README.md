# Module cache demo

From the repository root:

```sh
bash tools/demo_module_cache.sh
```

The runner copies these YLC scripts and Math into a temporary directory. It
shows cold/warm reuse, different generic types, repeated imports, caller/helper/
dependency edits, unchanged-content touches, and edits with preserved timestamps.
Finally it runs the YLC bundle inspector. Sources and artifacts remain in the
printed directory; repository sources and the normal cache are untouched.

Caching is on by default and quiet. Use `--no-cache` to disable both cache levels
or `--debug-cache` to see their events.

`recompile` starts source compilation; `stored` publishes a bundle; `hit` reuses
it. Warm imported stages report zero work. Caller compilation still runs.
Each process initializes Helpers once, at its first import.

Run a caller directly:

```sh
build/ylc --debug-cache --base "$PWD" examples/module_cache/integers.ylc
build/ylc --debug-cache --base "$PWD" examples/module_cache/doubles.ylc
```

The demo requires a current `build/ylc`, Bash, GNU `sed`/`touch`, and `rg`.
Arrays/Lists AST-backed exports, plugins and live REPL reuse remain unsupported.
