# YALCE Documentation Navigation

Complete documentation for YALCE (Yet Another Language & C Engine).

## Getting Started

### [Home](index.md)
Main documentation page with overview and quick start.

### [Getting Started](getting_started.md)
Installation and your first YALCE programs.

- [Installation](getting_started.md#installation)
  - [Homebrew Installation](getting_started.md#option-1-homebrew-macos)
  - [Build from Source](getting_started.md#option-2-build-from-source)
    - [Prerequisites](getting_started.md#prerequisites)
    - [Build Steps](getting_started.md#build-steps)
### [Core Concepts](core_concepts.md)

## Language Reference
### [Language Reference](reference.md)
Complete syntax and features reference.

### [REPL JIT Transaction Modules](repl_jit_transactions.md)
Design note for per-input JIT modules, MCJIT addModule, and ORC/LLJIT.

### [JIT Startup](jit_startup.md)
Object caching, generic specialization and lazy compilation.


## Examples and Tutorials

### [Examples](examples.md)
Practical code examples and patterns.

## Libraries
### [Std](std.md)

### [Audio Engine](audio_engine.md)
Real-time audio synthesis and processing.

### [Audio2 Oversampling Design](audio2_oversampling.md)
Fixed 2x synth compilation, nested rate boundaries and required checks.

### [Lazy Synth Compilation Design](lazy_synth_compilation.md)
Compile constructed synths and their dependencies on demand.

