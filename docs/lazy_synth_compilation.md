# Lazy synth compilation design

Proposed change: declaring an `@Audio` function registers its definition without
building its executable synth bundle. Compile it when YLC needs to construct a
node, or when it is needed inside another synth being constructed. Unused
synth definitions in imported modules should generate no synth code.

This is a design exploration, not an implemented feature. It also applies to
the proposed [Audio2 decorator](audio2_oversampling.md).

## Intended behavior

```ylc
let tone = @Audio fn hz -> sin_osc hz;;
let unused = @Audio fn hz -> saw_osc hz;;
let voice = @Audio fn hz -> tone hz * 0.2;;

let node = voice 110.;
```

Register all three definitions. Constructing `voice` requires its constructor,
frame adapter, kernel and state initializer. Its kernel needs `tone`'s kernel
and state initializer. `unused` needs none of those functions. A separate
constructor and frame adapter for `tone` are unnecessary until YLC constructs
it as an independent node.

```text
Definitions registered               Demand from voice 110.

  tone ------------------------------> kernel + initializer
    ^                                           ^
    |                                           |
  voice -----------------------------> constructor + frame adapter
                                       kernel + initializer
  unused                               no generated functions
```

Compilation is per definition and specialization; state remains per instance.
Constructing a second identical voice reuses code and allocates fresh state.

## Meaning of lazy

Two implementations have different guarantees:

| Approach | Compilation trigger | Unexecuted runtime branch |
| --- | --- | --- |
| Compile on demand during lowering | A constructor call in reachable lowered code | May compile both branches |
| Compile on first execution | The constructor actually executes | Uncalled constructor remains uncompiled |

Start with compilation on demand during lowering. It removes eager library
synth compilation without putting a compiler on a node-construction path.
This does not promise that only constructors executed at runtime are compiled.
A call inside an ordinary function can demand compilation when that function
is lowered, even if execution never reaches it.

Strict first-execution behavior needs a stable constructor thunk, retained
compiler state, synchronization, failure propagation and code publication.
It must finish compilation before a node reaches the audio callback. A
constructor invoked by sample-accurate scheduling must never trigger JIT work
on that callback. Explore runtime thunks separately if static demand does not
remove enough work.

## Current eager path

In [audio_jit.c](../libs/audio_jit/audio_jit.c), `MirCompileAudioHandler`
currently builds synth functions, emits their bodies, binds the synth symbol
and returns a constructor function reference while lowering the decorator.
`audio_mir_emit_synth_stubs` emits real kernel, initializer, frame-adapter and
constructor bodies despite its name. Local synth creation also emits bodies
immediately.

`MirAudioSynthSymbol` currently carries generated function pointers, output
lanes and state size. Symbol creation and several handlers require those
functions to exist. Deferring LLVM machine-code emission alone would leave
this MIR construction and state-layout work eager.

## Separate definitions from generated code

Register a lightweight synth definition containing:

- Stable identity and definition version, source location and typed lambda.
- Lexical module bindings, captures, parameter types, names and resource kinds.
- Declared rate policy and specialization metadata.
- Generated variants and their compilation status, initially empty.

Keep the declaration's type available without an executable constructor.
Aliases, module exports and partial synth applications must preserve synth
identity instead of forcing a constructor function reference.

Resolve free names in the definition's lexical environment. Do not retain a
pointer to a temporary `MirCtx` or caller stack frame. Retain the source and
bindings in a lifetime that survives later REPL submissions. Avoid reusing a
transient or mutated AST as the sole record of the definition.

Typecheck declarations as today. Audio-specific lowering errors may move to
the first use; report both the definition location and the demanding call.

## Demand and dependencies

Use one demand path for all callers, with two requirements:

- **Kernel use:** emit the kernel, initializer and state layout needed by an
  enclosing synth. Local capture handling remains intact.
- **Node construction:** also emit the constructor and frame adapter. Upgrade
  an existing kernel-only variant without rebuilding it.

Lowering a demanded kernel discovers its child synth calls and demands those
children recursively. Finish child layout before reserving its storage in the
parent. Calls through known aliases, curried synth values and supported audio
callbacks must use the same path. Do not treat unknown indirect targets as
statically known dependencies.

Track each variant with an enum such as declared, compiling, ready or failed.
Encountering a compiling variant through a dependency cycle must produce a
clear diagnostic unless that recursion already has a supported bounded state
model. This change must not silently introduce recursive synth support.
Publish ready metadata only after generation succeeds; cache failure within
the compilation transaction and keep failed functions out of executable code.

Key generated variants by stable definition identity/version and the existing
specialization requirements. Include effective sample rate, channel shape and
capture layout where they affect generated code or state size. With Audio2,
plain Audio helpers may need distinct layouts at 1x and 2x.

## Constructor and metadata callers

Audit these paths in the Audio compiler:

| Use | Required behavior |
| --- | --- |
| Direct YLC constructor call | Demand a complete node variant before emitting the call |
| Nested synth application | Demand kernel/state only |
| `synth` and voice allocation | Demand the executable variant they instantiate |
| `synth_default` | Preserve synth identity; demand when its constructor-calling wrapper is emitted |
| `pmap` | Read parameter metadata without demanding DSP code |
| Alias, export or partial synth value | Retain a definition reference until executable use |
| Constructor address escaping to ordinary code | Materialize its callable implementation before escape |

Today, `pmap` and `synth_default` also carry constructor references in some
closure paths. Remove those incidental dependencies where only metadata is
needed. Under compilation on demand during lowering, emitting a default
constructor wrapper may compile its target even if the wrapper never runs.

An actual function pointer needs an executable address. The initial design
can conservatively compile an escaping constructor; keeping that case lazy
requires the runtime thunk approach. Preserve existing restrictions on host
partial application and local synth escape.

## JIT and REPL lifetime

Keep definitions independent of the current submission's temporary arena.
Later REPL inputs must be able to demand an earlier definition whose code has
never been generated. Generated functions must be owned and published through
the existing JIT lifetime machinery; declaration laziness does not require
switching JIT backends.

On redefinition, new construction uses the new definition identity/version.
Already playing nodes retain their old code and state layout. Do not patch
function bodies or reclaim code still referenced by live nodes. Follow the
ownership concerns in [REPL JIT transactions](repl_jit_transactions.md).

Use a new transaction for a later demand when required by the backend. Do not
assume that adding bodies to an already finalized LLVM module is safe.

## Implementation sequence

1. Split declaration metadata from generated variants while retaining current
   eager behavior. Audit every caller that assumes function pointers exist.
2. Add the common demand path and route construction, nested calls, wrappers
   and voice allocation through it.
3. Stop emitting bundles at declaration. Preserve non-executable synth symbols
   across aliases, imports and REPL submissions.
4. Emit only kernel/state functions for nested use; upgrade on independent
   node construction. Keep `pmap` independent of DSP code generation.
5. Measure import latency, generated MIR/LLVM function counts, memory and first
   construction latency. Consider runtime thunks only against those results.

Avoid a separate dependency graph or background compilation service initially:
recursive demand during existing lowering can discover dependencies. LLVM
pruning alone is insufficient because the work should be skipped before MIR
bundle construction.

## Required tests

- Import a module containing unused Audio definitions: none emits a bundle.
- Construct one synth: emit only its required dependency closure.
- Use a nested helper, then construct it independently: reuse its kernel and
  add the missing constructor/frame adapter once.
- Construct multiple instances: reuse code while keeping state independent.
- Exercise aliases, exports, audio partial applications, defaults, `synth`,
  voice allocation and metadata-only `pmap`.
- Cover captures, local synth restrictions, stereo and rate specializations.
- Declare in one REPL input and construct in another; repeat after redefining
  the name while an old node is still playing.
- Preserve declaration type errors; diagnose deferred lowering failures and
  dependency cycles without publishing incomplete code.
- Verify documented conservative behavior for runtime branches and escaped
  constructor addresses. Add no audio-thread compilation or allocation.
- Compare rendered audio with the eager path; compilation policy must not
  change DSP behavior.
