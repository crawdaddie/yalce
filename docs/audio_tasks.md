# Audio tasks in YLC

A `Task` is a handle to a coroutine running on the audio scheduler.
Evaluate these examples in a persistent YLC session from the repository root.

## Start a task

```ylc
open libs/audio_jit/DSP;

let beat = fn () ->
  print "tick\n";
  yield 0.5;
  yield beat ()
;;

let t = beat () |> play_pattern 0.;
```

`beat ()` creates the coroutine. `play_pattern 0.` schedules it immediately
and returns a handle. Each `yield 0.5` waits half a second on the audio
clock. `yield beat ()` repeats the pattern.

## Control a task

```ylc
mute_task t;
task_is_muted t;
unmute_task t;
cancel_task t;
```

Mute suppresses new audio actions. Timing, prints and other side effects
continue. Already queued actions can still play. Unmuting keeps the current
pattern position. Cancellation stops the task and its children.

## Quantize the start

```ylc
let q = 60. / 120.;

let a = beat () |> play_pattern 0.;
let b = beat () |> play_pattern q;
let c = beat () |> play_pattern (4. * q);
```

At 120 BPM in 4/4, `a` starts immediately, `b` on the next beat and `c` on
the next bar. Positive values specify a grid in seconds measured from
engine startup. Only the first step is quantized. Subsequent waits come
from the coroutine.

Stop all three before continuing.

```ylc
cancel_task a;
cancel_task b;
cancel_task c;
```

## Replace a running task live

Keep the current handle in a mutable slot, as in [task_test.ylc](../task_test.ylc).
Evaluate this setup **once**. Recreating the slot loses the old handle.

```ylc
let task_ref = array_fill_const 1 (Ptr 0);

let task = fn t ->
  task_ref[0] |> cancel_task;
  task_ref[0] := t
;;
```

Start the original pattern.

```ylc
beat () |> play_pattern 0. |> task;
```

Now evaluate the new definition and the start expression together.

```ylc
let beat = fn () ->
  print "tock\n";
  yield 0.25;
  yield beat ()
;;

beat () |> play_pattern 0. |> task;
```

Redefining `beat` alone leaves the original coroutine running.
The pipeline schedules a fresh coroutine, then `task` cancels the previous
handle and stores the new one. This restarts the pattern from the beginning.

```ylc
cancel_task (task_ref[0]);
```

## Replace independent tasks

Use one slot per pattern. Keep this array alive across evaluations too.

```ylc
let tasks = array_fill_const 8 (Ptr 0);

let replace = fn idx t ->
  tasks[idx] |> cancel_task;
  tasks[idx] := t
;;

let stop = fn idx ->
  tasks[idx] |> cancel_task
;;

let slow = fn () ->
  print "slow\n";
  yield 0.5;
  yield slow ()
;;

let fast = fn () ->
  print "fast\n";
  yield 0.125;
  yield fast ()
;;

slow () |> play_pattern 0. |> replace 0;
fast () |> play_pattern 0. |> replace 1;
```

Replace slot 0 while slot 1 keeps running.

```ylc
fast () |> play_pattern 0. |> replace 0;
```

### Quantized replacement

```ylc
fast () |> play_pattern (4. * q) |> replace 0;
```

**This can leave a gap.** The helper cancels slot 0 immediately.
The replacement waits until the next bar. For a seamless handoff,
schedule both cancellation and startup at the same boundary.

Control each slot independently.

```ylc
mute_task (tasks[0]);
unmute_task (tasks[0]);
stop 0;
stop 1;
```

## Parent and child tasks

Calling `play_pattern` inside a running task creates a child. Both children
below inherit the parent's logical event time.

```ylc
let section = fn () ->
  slow () |> play_pattern 0.;
  fast () |> play_pattern 0.;
  yield 8.
;;

let performance = section () |> play_pattern 0.;
```

Cancel the parent while it waits to stop both children recursively.

```ylc
cancel_task performance;
```

See [fm_hmm_dn2.ylc](../fm_hmm_dn2.ylc) for nested patterns in use.

## Implementation

- [Task controls](../libs/audio_jit/Task.ylc)
- [DSP and play_pattern](../libs/audio_jit/DSP.ylc)
- [Scheduler, quantization and child tasks](../libs/engine/scheduling.c)
- [Audio action muting](../libs/engine/audio_instructions.c)
