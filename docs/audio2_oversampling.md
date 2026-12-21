# Audio2 oversampling design

Proposed change: `@Audio2 fn` compiles a synth for at least twice the host
sample rate. The whole function runs at that rate, including nested synths,
feedback, filters and nonlinear processing. Conversion happens only when
crossing a rate boundary. `@Audio` keeps its existing behavior at host rate.

This is a design, not an implemented API.

## Syntax and rate rules

```ylc
let oscillator = @Audio2 fn hz -> saw_osc hz;;

let bass = @Audio fn hz ->
  oscillator hz |> Filter.lpf 1200. 0.707
;;

let bass2 = @Audio2 fn hz ->
  oscillator hz |> Filter.lpf 1200. 0.707
;;
```

In `bass`, only the oscillator runs at 2x. Its output is downsampled before
entering the host-rate filter. In `bass2`, both oscillator and filter run at
2x, with one downsampling stage at the synth's output.

Treat the decorator as a minimum rate relative to the host:

```text
effective factor = max(parent factor, declared factor)

Caller         Child          Child execution     Conversion at child
@Audio         @Audio         1x                  None
@Audio         @Audio2        2x                  Up inputs, down output
@Audio2        @Audio         2x                  None
@Audio2        @Audio2        2x                  None
```

An unannotated child inherits its caller's rate. Nesting `@Audio2` never
creates 4x processing. Independently constructed and connected nodes each
keep their declared rate; connecting them does not pull upstream nodes into
the destination's rate domain.

```text
Host-rate synth                 Entire synth at 2x

Audio2 oscillator              oscillator -> filter -> drive
        |                                     |
  low-pass + downsample                 low-pass + downsample
        |                                     |
 host-rate filter                       host-rate output
```

## Existing compiler support

[audio_jit.c](../libs/audio_jit/audio_jit.c) already separates each synth into
construction, state initialization, a sample kernel and a frame adapter.
The kernel receives node, state, frame index, `spf` and its inputs. Nested
synth calls invoke child kernels directly and pass the parent's `spf`.

The frame adapter reads host-rate inlets, invokes the kernel and writes the
result into the node's output buffer. This is the natural conversion
boundary. [Node](../libs/engine/node.h) and the engine scheduler can retain their
host-rate frame callback and buffer layout.

The compiler also recognizes the name `Audio` explicitly. Supporting
`Audio2` requires updating decorator recognition and builtin registration,
not just declaring a second function in
[DSP_common.ylc](../libs/audio_jit/DSP_common.ylc). Check the existing generic
decorator grammar before changing the parser.

## Compilation and execution

Reuse the Audio compiler with a declared rate factor. Compile raw kernels
for the effective rate required by each caller. At a 1x-to-2x boundary,
generate an adapter that:

1. Produces two input samples for each external audio inlet.
2. Invokes the raw kernel twice with `spf / 2`, preserving its state.
3. Low-passes and downsamples each output channel to one host sample.

A source without audio inputs needs only output conversion. Children at the
same rate call raw kernels directly, avoiding intermediate converters.
An `@Audio2` child inside a 1x kernel needs the same adapter behavior as an
independently constructed Audio2 node.

Include the effective factor in specialization and state-layout cache keys.
A plain `@Audio` helper used by both rates may need two compiled variants:
its delay storage can differ even when its source is identical. Partial
applications, captured synths and module exports must retain rate metadata.

Keep converter history and scratch storage in each instance's state, with
separate history per channel and call site. Allocate and initialize it
before rendering. Do not allocate, lock or change the global audio context
inside a sample callback.

## Sample rate and state

Passing a smaller `spf` is necessary but insufficient. Some allocations use
`ctx_sample_rate()` during compilation. Audit delay lines, feedback networks,
pitch shifters and limiters so their capacities use the effective rate.
Propagate that rate through nested compilation and initialization.

Time in seconds must remain unchanged: a one-second delay needs twice the
samples at 2x. Envelopes, oscillators and smoothing coefficients must use the
effective `spf`. Audit sample playback and granular kernels against their
source-buffer sample rates so playback pitch remains unchanged.

Keep host buffer indices separate from internal sample positions. Two
substeps must not read or write adjacent host frames accidentally. Audit
frame-index users, completion flags and node lifetime changes before calling
an arbitrary kernel twice. A node must finish the current conversion safely
before the scheduler acts on completion.

## Input conversion

Audio inputs require a reconstruction filter when upsampling; repeating a
sample or averaging two output samples is not sufficient antialias filtering.
Use a tested 2x half-band design with documented passband, stopband and gain.
Verify interpolation gain and startup behavior separately from decimation.

Scalar controls can be held for both substeps. Gates and trigger pulses need
edge-preserving handling: interpolation must not introduce extra events or
change trigger counts. A one-host-sample gate should keep its duration across
two internal samples, rather than become two independent events.

The current numeric inlet type does not express audio versus gate semantics.
Before supporting arbitrary external gate inputs, define explicit inlet
metadata or another declared distinction; do not infer it from argument
names or sample values. Initially, synths can generate gates inside the
oversampled function and hold constructor scalar controls. Document which
external inlet kinds the implementation supports.

Resource arguments, such as sample buffers, pass through unchanged. Their
contents are not control signals to interpolate.

## Compatibility and limits

- Keep existing `@Audio` nodes unchanged at host rate.
- Preserve independent state for voices, stereo lanes and nested calls.
- Conversion adds latency and changes phase response. Parallel dry paths
  need alignment; automatic graph latency compensation is separate work.
- [Konsequent kernels](../libs/audio_jit/osc_kernels.c) already oversample VCOs
  and subs internally by 2x. Calling them inside Audio2 results in 4x internal
  oscillator processing. Preserve that behavior initially; a raw-core variant
  can later avoid the redundant conversion.
- Twice the kernel work plus conversion costs more CPU. Oversampling reduces
  aliasing but does not guarantee its removal.

## Implementation sequence

1. Register `Audio2`, carry its factor through synth metadata and compile
   effective-rate variants with correct state sizes.
2. Implement per-instance output decimation and test source-only synths.
3. Apply the same boundary handling to nested calls; verify inherited rates
   and prevent doubled conversion inside Audio2 parents.
4. Add filtered audio-input interpolation and explicit control/gate handling.
5. Document supported kernels and expose Audio2 only after the required
   timing, resource and lifecycle checks pass.

Keep the first change fixed at 2x. Runtime quality switching, Audio4,
automatic rate selection and graph latency compensation are outside scope.

## Required tests

Extend the existing offline audio-JIT render tests with:

- Unchanged pitch and envelope duration at multiple host sample rates.
- Correct delay duration and capacity at both rates, including nested helpers.
- A nonlinear oscillator/filter chain with less alias energy than its 1x
  version, checked against a higher-rate reference.
- Input/output gain, passband response and stopband rejection.
- The four caller/child combinations above, including the same helper used
  at both rates and partial applications.
- External audio, held controls, gate edges and trigger counts.
- Stereo isolation, independent voices and converter history across blocks.
- Correct sample playback pitch, node completion and reset behavior.
- No regression in existing Audio renders and no audio-thread allocation.

Measure converter latency and CPU cost before documenting performance.
