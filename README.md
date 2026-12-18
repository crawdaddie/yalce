**YALCE / YLC** (Yet Another Live-Coding Environment) is a functional programming language bundled with libraries for audio synthesis and OpenGL graphics.  
YLC aims to be small, simple and performant, with a minimal set of features and seamless C interoperability

## [Website](https://crawdaddie.github.io/yalce/)

## Key Features

- **Functional Programming** - OCaml-like syntax with first-class functions
- **Type Inference** - Hindley-Milner type system with polymorphism
- **LLVM JIT** - Compiles to native targets using the LLVM JIT backend
- **Interactive REPL** - Iterative development and live coding
- **Pattern Matching** - Algebraic data types
- **Coroutines** - Generators and async iteration

## Quick Start

### Install via Homebrew (macOS)
```bash
brew install crawdaddie/yalce/yalce
```
### Or build from source
```bash
git clone https://github.com/crawdaddie/yalce
cd yalce
./setup.sh
make

# replace the installation path below with anywhere you prefer that's on your $PATH
ln -s "$PWD/build/ylc" "$HOME/.local/bin/ylc"
```

- [Quick Start](docs/getting_started.md) - Installation and first steps
- [Core Concepts](docs/core_concepts.md) - main language features
- [Examples](docs/examples.md) 
- [Reference](docs/reference.md) - language reference 
- [JIT pipeline, module caching and native LTO](docs/jit_pipeline.md)

## Native executables

```bash
build/ylc --exe script.ylc          # writes ./script; does not run it
build/ylc --exe -O2 -o app script.ylc
./app argument
python3 test/test_executable.py
```

Place compiler flags before the script. `--exe` accepts one script;
`-o` selects its output. By default, the output replaces the `.ylc` suffix,
or appends `.out` to other filenames. Source files cannot be overwritten.
`-i`, `--test`, `--emit-obj`, and compiler-side `--` arguments are incompatible.
Pass runtime arguments directly to the executable.

Imports and the YLC runtime are compiled into the executable. Running it needs
neither YLC, LLVM, source files, nor compiler caches; system libraries remain
dynamic dependencies. Compilation requires `cc` (or `CC`, a single executable
name/path) and `build/libylc_runtime.a` at its original build location.
Optimization, debug, and IR flags also apply. Native builds bypass JIT caches.
`--exe` resolves used externs through libraries loaded by `dlopen` in the
script and its imports, including dependencies of those libraries. It records
absolute library search paths. Keep the shared libraries available at runtime.
For additional objects or linker flags, use `ylc --exe app.ylc --link -Llib -lfoo`.
Output targets the compiler's host.

### Full link-time optimization (Linux)

```bash
make -j4 runtime-lto
build/ylc --exe --lto -O3 -o app script.ylc
```

Install Clang, LLD and llvm-ar alongside the selected LLVM 21 tools
(`llvm-config --bindir`). Rebuild `runtime-lto` after runtime changes.
`--lto` requires `--exe` and uses that Clang and LLD instead of `CC`.
`-O0` through `-O3` select the script and link optimization level (default
`-O3`). The linker optimizes script and runtime bitcode together. Engine,
GUI and editor libraries remain dynamic.

## Examples

### Fibonacci with pattern matching
```ocaml
let fib = fn x ->
  match x with
  | 0 -> 0
  | 1 -> 1
  | _ -> (fib (x - 1)) + (fib (x - 2))
;;
```

### First-class functions
```ocaml
let list_rev = fn l ->
  let aux = fn l res ->
    match l with
    | [] -> res
    | x :: rest -> aux rest (x :: res)
  ;;
  aux l []
;;

let list_map = fn f l ->
  let aux = fn f l res -> 
    match l with
    | [] -> res
    | x :: rest -> aux f rest (f x :: res) 
  ;;
  aux f l [] |> list_rev
;;

let test = module () ->
  let test_map_plus = (list_map ((+) 1) [0,1,2,3]) == [1,2,3,4];
;
```


