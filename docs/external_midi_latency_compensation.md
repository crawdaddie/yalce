# External MIDI latency compensation

Proposed design for aligning local synths with MIDI instruments returned through
Overwitch or Scarlett inputs. Start with measured audio delays. Early MIDI
delivery can later preserve the original audible deadlines.

This extends the [external MIDI plan](external_midi_implementation_plan.md) and
[Overwitch integration plan](liboverwitch_digitone2_plan.md). Their requirement
for sample-accurate external onset remains a hardware feasibility question.

## Return paths

| Instrument | Audio return | Timing contributors |
| --- | --- | --- |
| Digitone II through Overwitch | Shared capture source and individual track nodes | MIDI delivery, synth response, USB transfers, buffering, resampling, host playback scheduling. |
| Plain MIDI instrument | Analog outputs into configured Scarlett input channels | MIDI delivery, synth response, Scarlett conversion, capture buffering, host playback scheduling. |

Both paths need the same instrument timing abstraction. The return adapter
changes; note scheduling and compensation rules stay shared. Mono and stereo
Scarlett returns should remain ordinary audio nodes, like DN2 track nodes.

Select the Scarlett with `Config.set_input_device` before audio initialization.
`HwIO.input index` exposes one mono hardware channel, starting at zero.
Capture starts on the first channel request; stereo pairing belongs in synths. A MIDI channel and an audio input channel are
independent selections.

## Timing reference

Use the playback sample timeline as the common reference. The existing
`audio_clock` maps sample ticks to monotonic presentation times, including
reported output latency. ALSA currently schedules MIDI for that presentation
time. Running a callback early does not itself send its timestamped MIDI early.

For instrument `i`, measure `L_i`: its returned onset minus a local reference
onset scheduled at the same logical tick. Express the offset in playback
samples. Positive values mean the instrument arrives late.

Overwitch's latency reports describe parts of its audio path. They do not
measure complete MIDI delivery and synth response. The Scarlett capture ring
also contributes delay and currently lacks per-buffer capture timestamps.
Measure through the actual return routing; do not infer compensation from
buffer capacity alone.

## Calibration

Run `ylc dn2_latency.ylc` alone with a dry, sharp preset on DN2 track2
(receive channel 3). Wait for `Capture complete`, then stop YLC. The script
records 32 paired hits to `dn2_latency.wav`: local reference left, return right.
It currently applies `compensation_samples = 1981`, measuring the residual
offset. Set that constant to zero to measure the uncompensated delay.
Run `python3 tools/midi_latency.py dn2_latency.wav` (NumPy and SciPy required).
It reports the median offset and per-hit variation, searching within 250 ms of
each reference. `--threshold 0.05` sets onset detection to 5% of each hit's peak;
repeat with nearby thresholds to check sensitivity. Patch attack contributes
to the result. No compensation is applied automatically.
Missing returns produce partial statistics and a failing exit status; repeat
the capture before using those statistics for compensation.

1. Fix the MIDI endpoint, patch, return channels, sample rate, buffer settings,
   and monitoring route. Disable compensation and direct monitoring that
   bypasses Yalce.
2. Wait for capture readiness. Use a sharp, dry instrument sound so an envelope
   or effect does not obscure the onset.
3. Schedule repeated MIDI notes and local reference clicks at equal ticks.
   Record the reference and return separately in the same host audio timeline.
4. Detect each onset and calculate its offset in samples. Use the median as
   the initial fixed correction; retain the spread, percentiles, and maximum
   residual error.
5. Repeat across callback phases, simultaneous notes, CPU load, and long runs.
   Check mono or stereo returns independently if their routes differ.

Measure at a common mix boundary before effects. A loopback recording of the
monitored output can additionally verify the complete audible path. Do not add
Scarlett output latency again to an offset that already includes it.

Store each result against its MIDI endpoint, channel group, return adapter and
channels, patch, sample rate, buffer configuration, and clock generation.
Recalibrate after routing changes, reconnects, underruns, or Overwitch retuning.

## Audio message offset

The engine exposes `set_audio_offset : Int -> Int` through
`libs/audio_jit/DSP` and the `Synth`/`SynthEngine` bindings:

```ylc
set_audio_offset 1981;
```

Positive values delay newly queued audio operations by that many playback
samples. The default is zero; `set_audio_offset 0` disables compensation.
The setter returns zero on success or -1 for a negative value, leaving the
previous offset unchanged. Values use the current engine sample rate.

Configure capture and persistent effects first, then set the offset before
starting musical patterns. It applies to queued node activation, routing,
parameter changes, triggers, and releases. Scheduler logical ticks and MIDI
deadlines stay unchanged. Task cancellation bypasses the offset. Already
queued messages retain their timestamps, so change the offset while stopped
and after pending audio events have drained.

This shifts event-driven audio; it does not delay an already running stream,
or align several hardware returns with different latencies. Changes on live
return effects are also delayed. Graph compensation below remains a proposal.

## Proposed implementation with audio delays

Use an engine-owned compensation bus: an intermediate audio buffer on the
default output path. Local synths, sample players, and other generated audio
should enter it automatically. Scripts should keep using `play_node` and
`play_into` without routing every voice through a special user-created node.

Choose a common delay `D = max(0, L_1, L_2, ...)`:

```text
Event at logical tick t
    |
    +-- All local engine audio ----- delay D -----------+
    |                                                   |
    +-- MIDI -> DN2 -> Overwitch ---- delay D - L_DN2 ----+--> Mix -> Scarlett
    |                                                   |
    +-- MIDI -> Synth -> Scarlett -- delay D - L_synth ---+
```

Every path reaches the mix at `t + D`, subject to measured timing variation.
Compensation covers every path into the main engine output. Local audio gets
delay `D`; external returns get their own `D - L_i` before joining that output.
A delay after the combined mix preserves any existing misalignment.

For example, if measured offsets are 18 ms for DN2 and 10 ms for another synth,
delay local audio by 18 ms, the other synth by 8 ms, and DN2 by zero. These
numbers illustrate the rule; they are not measurements of this setup.

Allocate bounded delay buffers before playback. Capacity reserves storage;
the configured read position determines delay. Keep stereo channels and all
tracks from one device aligned. Changing compensation during playback needs a
controlled transition; initially, change it while stopped.

This adds monitoring latency to local instruments. Effects with their own
processing latency need separate accounting; musical predelay and attack
envelopes should retain their intended timing.

## Automatic graph compensation

The distinction follows signal provenance. An `@Audio` effect processing a
DN2 return is still on the external path; it must not receive the full local
delay again. Likewise, a processor that mixes a local synth with an external
return needs aligned inputs before processing them together.

Propagate latency through the graph:

1. Local generators start at zero; each external source starts at its measured
   return offset.
2. Effects inherit input latency and add any declared processing latency.
3. At each mixing point, delay earlier inputs to match the latest input.
4. Align all branches entering the final engine output to the common delay.

The local bus is the simple case where local and external paths first meet at
the final mix. Graph compensation extends that rule to arbitrary `play_into`
routing and shared effects, without requiring users to label individual voices.

Currently, `render_plan_execute_op` accumulates output nodes directly into
`ctx.output_buf`. Compensation must happen before those contributions merge.
Delaying that finished buffer would delay local and external audio equally.
Build the required routing and bounded delay storage into the render plan;
keep allocation and graph changes off the audio callback.

## Later implementation with early MIDI

To retain an intended audible deadline `T`, schedule instrument MIDI at
`T - L_i` and local audio at `T`, using the same calibrated timeline mapping.
The instrument return should then reach the mix alongside the local event.
Recompute effective graph latencies when enabling MIDI advance so the same
offset is not also compensated by an audio delay.

The scheduler must dispatch far enough ahead to submit those earlier MIDI
deadlines. Yalce already has scheduler lookahead; the MIDI backend currently
keeps the nominal tick as its delivery deadline. Increasing lookahead alone
therefore does not compensate the return path.

Prime playback sufficiently far into the future for the first corrected event.
Apply the offset to both note-on and note-off, preserving gate duration. Clock
and transport need a coherent device timeline too. MIDI clock and transport
are endpoint-wide, so channel-specific profiles must not duplicate them.

Stop and restart must handle MIDI already submitted to ALSA. Cancelling a
Yalce task currently leaves queued MIDI packets intact; an immediate panic can
precede a queued attack. Reliable compensated transport needs cancellation or
flushing of owned queued events before silencing the device.

A larger playback buffer can provide this scheduling horizon. Increasing the
Overwitch capture queue instead increases return latency. One buffer on the
finished mix cannot advance MIDI or repair relative timing.

## Shared engine boundary

Keep the instrument association above the return drivers:

```text
Yalce patterns and audio graph
              |
External instrument timing service
              |
MIDI and audio return adapters
              |
ALSA MIDI / liboverwitch / SoundIo capture
```

An instrument profile associates its MIDI destination and channel group with
its return nodes, measured offset, measurement spread, and calibration
validity. Overwitch and Scarlett adapters supply audio and discontinuity
information. The timing service owns compensation; patterns keep scheduling
musical events at ordinary logical ticks.

Expose measured return latency separately from configured compensation.
Publish Scarlett capture timing and discontinuities before relying on precise
buffer accounting. Existing input routing alone is not a capture timing
contract.

## Validation and implementation order

First establish calibration and residual timing error for both return paths.
Then implement per-path audio delays and verify alignment. Add early MIDI
deadlines only when their scheduling and cancellation behavior can be tested.

Deterministic tests should cover compensation signs, sample-rate conversion,
multiple return latencies, stereo alignment, first-event lookahead, preserved
gates, automatic main-output routing, mixed local/external effects, prevention
of duplicate compensation, stop/restart, and invalidated calibration. Hardware
tests must measure the residual onset error after one fixed correction,
including worst cases.

A fixed offset corrects systematic delay. It cannot remove MIDI delivery
jitter, variable synth response, or clock drift. Meeting the companion plan's
one-sample requirement requires measured evidence; average alignment is not
sufficient.

## Implementation references

- [Audio clock mapping](../libs/engine/audio_clock.c)
- [Scheduler lookahead](../libs/engine/scheduling.c)
- [ALSA timestamp conversion](../libs/engine/midi_linux.c)
- [MIDI note API](../libs/engine/midi_output.c)
- [Overwitch return adapter](../libs/overwitch/stream.c)
- [Scarlett input routing](../libs/engine/audio_routing.c)
- [Capture and playback callbacks](../libs/engine/audio_loop.c)
- [Graph rendering and main output accumulation](../libs/engine/engine_core.c)
- [Overwitch public latency API](https://github.com/dagargo/overwitch/blob/master/src/overwitch.h)
