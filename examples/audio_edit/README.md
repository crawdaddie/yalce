# YLC audio editor

For fast startup, build the native editor from the repository root.
Install the libsoxr development files for sample rate conversion.

```sh
make -C examples/audio_edit native
examples/audio_edit/build/editor "path/to/audio file.wav"
```

Omit the file to start empty. Rebuild after changing YLC code.
The native build uses `ylc -O3 --exe` to discover the editor and engine libraries.
The executable needs the editor, engine and ImGui shared libraries in their
build locations. It runs without YLC or LLVM.

To run directly from source, use the launcher or invoke YLC.

```sh
make build/ylc
make -C examples/audio_edit
examples/audio_edit/edit "path/to/audio file.wav"
ylc examples/audio_edit/editor.ylc -- "path/to/audio file.wav"
ylc examples/audio_edit/editor.ylc
```

Open one mono or stereo file supported by libsndfile. Omit the path to record.
`ylc_args ()` returns arguments after `--` as an `Array of String`.
Without arguments the array is empty. `ylc_argc ()` returns the count.
`ylc_argv i` returns a `String` or `""` for an out-of-range index.
The optional `edit` launcher uses `-O0` and works from other directories.

| Key | Action |
| --- | --- |
| `h` / `l` | Back / forward 1% of the visible waveform, minimum one frame |
| `j` / `k` | Back / forward one second |
| `g` or `0` / `G` | Start / end |
| `w` / `b` | Next / previous breakpoint |
| `Ngg` | Jump to breakpoint N, counting from 1. Esc cancels the count |
| `+` / `-` | Zoom in / out. Hold to repeat on the keyboard or keypad |
| Mouse wheel | Zoom in / out around the pointer over the waveform |
| `v` | Start or clear a selection |
| `vw` | Select the entire slice containing the cursor or playhead |
| `Esc` | Clear selection |
| `p` or `Space` | Play / pause |
| `P` | Replay from the range start |
| `B` or `:loop` | Toggle looping; enabling copies the selection into loop points |
| `H` / `L` | Extend a selection left / right by one fine step |
| `J` / `K` | Extend a selection left / right by one second |
| Shift + left drag | Create a selection in either direction |
| Left drag | Move a pink breakpoint or resize an existing selection edge |
| Orange bottom handles | Drag the loop start or end independently |
| Double-click | Select the whole slice under the pointer |
| `:?` | Show all bindings and commands over the waveform and print them to the terminal |
| `:` | Open the command line. Enter runs the command, Esc cancels |
| `y` | Copy an `SF.load_ref_sel` expression |
| `Y` | Copy `SF.load_ref_sel_opt` for an optional result |
| `m` | Toggle live input monitoring, including during recording |
| `r` | Record from the cursor / stop |
| `u` | Undo one recording, including its breakpoint changes |
| `q` | Finalize any recording and quit |

In help, scroll with `j`/`k` or the wheel. Esc or Enter returns to the waveform.
Press `:` to start another command.

`:e ~/Sounds/field recording.wav` opens a file.
`:w clips/take one.wav` writes the selection or cursor through EOF to a new WAV.
At EOF with no selection it writes the whole timeline.
`:'<,'>w clips/take one.wav` requires a selection, like Vim's visual range.
Existing files are never overwritten. Type spaces without quotes.
Tap or hold Tab to cycle forward and Shift+Tab to cycle backward.
Type `:ch` then Tab to cycle through `:chop` and `:chopn`. After a space,
Tab completes paths or input names.
Directories end in `/`. Press Tab again to complete inside one.
`:cd ~/Sounds` sets the working directory for this session. Tab completes
directories. Use `:cd` to show the current directory. Relative paths in
`:e`, `:w` and new recordings use it.

In the `:` prompt, use Up/Down to recall commands matching what you typed.
For example, type `:e ` and press Up to recall the last file you opened.
Ctrl+P/Ctrl+N browse all commands. Going past the newest match restores your
draft. Edit a recalled command before pressing Enter, or cancel with Esc.

Both builds share the last 100 distinct submitted commands, including paths,
in `$XDG_STATE_HOME/ylc/audio_edit_history` (default
`~/.local/state/ylc/audio_edit_history`). Empty and canceled lines are skipped.

## Recording

Start with `ylc examples/audio_edit/editor.ylc`. Monitoring defaults to **on**.
Use headphones to avoid feedback. Launching the editor leaves the input closed.

- `:inputs` lists sources. `:input` shows the current choice.
- Type `:input ` and tap or hold Tab or Shift+Tab. Enter selects and auditions
  the source through the engine output. A prefix like `:input sca` filters names.
- `:input scarlett` selects channels 1 and 2, the startup default.
  `:input scarlett 3` records channel 3 in mono and monitors it on both sides.
  `:input scarlett 1-3` records 1 left and 3 right. Tab lists single channels
  and pairs exposed by the current audio profile. Numbers start at 1.
- An unknown input disables recording until you select a valid one.
- `:input dn2` selects Digitone II Main L/R. `:input dn2 3` selects track 3.
  Tracks 1–16 appear when Overwitch detects the device. Enable Overbridge
  mode and close other clients using the USB audio interface.
- `m` or `:monitor` toggles monitoring. Use `:monitor off` before selecting an
  input for silent recording. `:monitor on` resumes auditioning.
- Press `r` at the cursor to replace audio, or `Gr` to append. The incoming
  waveform appears in red. `m` toggles monitoring without affecting the take.
- Press `r` again to stop at the new cursor position. Audio after the take
  stays in place. Recording past EOF extends the timeline.
- Each take replaces markers inside its range with boundaries at its start
  and end. EOF is an implicit boundary. Use `bvw` to select the last take.
- `u` restores the previous audio, markers and selection. Repeat to undo
  earlier takes. The original file and recorded WAVs stay on disk.

The arrangement and undo history last until `:e` opens another file or you
quit. Use `g` then `:w mix.wav` outside visual mode to save the whole edit.
`q` finalizes an active take and quits.

The capture callback feeds a stereo node in the engine audio callback.
Monitoring shares playback volume and device latency. Muting or resampling
the monitor leaves the WAV unchanged.

Takes are 48 kHz, 32-bit float `take-*.wav` files in the working directory.
The timeline keeps the original sample rate. Stereo input promotes a mono
timeline to stereo. Mono material plays on both sides of a stereo timeline.
The Scarlett uses libsoundio. The DN2 uses Overwitch. SDL handles the UI.
Use `:w name.wav` to save a selection separately.

The build enables DN2 support when the Overwitch development header is
installed in `/usr/local/include` or `/usr/include`.

## Breakpoints

- `:break` marks the current playhead or cursor.
- `:chop [ratio]` detects attacks on either channel. A positive ratio sets
  the required peak relative to the recent level. Try `:chop 1.5` for more
  cuts or `:chop 3` for fewer. Bare `:chop` uses 2 every time. The detector
  spaces cuts at least 50 ms apart.
- `:chopn 8` divides the whole file into exactly eight slices. Lengths differ
  by at most one frame. The count cannot exceed 65,536 or the frame count.

Each chop replaces the pink markers. `breakpoints[0]` holds a sorted YLC
list of timeline frame offsets. Chops include frame zero. EOF ends the last
slice. The list starts empty and resets when another file opens.
Markers stay in memory and leave the audio and selection unchanged.
Drag the pink handle at the top when a marker overlaps a selection edge.
Markers stop one frame before their neighbors.

After `:chopn 16`, type `12ggvw` to select the twelfth slice.
A breakpoint belongs to the slice starting there. File start and EOF
bound the outer slices. During playback, breakpoint jumps move the cursor and live playhead
without changing the selection or loop points.

## Registering commands

Add a handler beside the registrations at the bottom of `editor.ylc`.

```ylc
let echo = fn text: (String) -> clip_status text;;
let _ = register_command "echo" echo;
```

`:echo hello world` passes `"hello world"` to the handler. With no arguments
it receives `""`. Handlers return `()`. The last registration for a name wins.
Dispatch, Tab completion and `:?` share one alphabetized YLC registry.
Add an optional description in `command_help`.

## Editing

| Command | Action |
| --- | --- |
| `:normalize` | Set peak to 0 dBFS with one gain across channels |
| `:gain -3` | Apply a signed gain in dB |
| `:fadein 10ms` / `:fadeout 10ms` | Apply a linear fade over the given milliseconds, capped at the range length |
| `:reverse` | Reverse frames, keeping stereo channels paired |
| `:stats` | Show duration, linear peak and RMS, and samples at or above full scale |
| `:silence` | Mute the selection and remove its markers |
| `:trim` | Keep the selection and its markers, shifting both to frame zero |

Commands use the whole buffer without a selection, except `:silence` and
`:trim`, which require one. Edits clear recording undo history. Use `:w`
to save the result.

Seeks snap to the nearest zero crossing within 2 ms of the target,
limited to half the step so a one-frame seek stays exact.
Either channel can supply the crossing. Both move together. Without a
nearby crossing, the requested position stays unchanged.

`h/j/k/l` move the cursor without changing the selection. Hold Shift to
start a selection at the cursor or extend it. Selection edges remain draggable.
The selection is used by export and copy, independently of looping.

`B` toggles looping. Enabling it copies the selection into separate orange
loop markers. Drag their orange bottom handles to edit either loop point.
Moving, editing or clearing the selection leaves the loop unchanged. Without a selection, `B` reuses the saved loop, or the whole file.

`p` plays from the cursor. Before the loop, playback enters it; after it,
playback reaches EOF before returning to the loop. `P` restarts at the selection start.

Copy and export use the selection, or the cursor through EOF.
`:ref` copies `(SF.load_ref "path", [| breakpoints... |])` with the current
breakpoint frames as a YLC array.
Paste the expression into YLC with `libs/audio_jit/SF` imported.
For one source the snippet references its absolute path. With multiple
sources, copying renders that range to a new `clip-*.wav` in the working directory.
Stereo displays left above right. The end frame is exclusive.
First playback of an edited arrangement renders a temporary WAV. The engine
retains each played version in its buffer registry until exit.
All WAV output uses 32-bit float samples.

`editor.ylc` controls playback, mouse gestures, selection, zoom, recording
routes, commands, export and clipboard snippets. It rebuilds input choices
only when device channel counts change. `editor.cpp` handles ImGui, device
and file access, and cached waveform drawing.

Run `make -C examples/audio_edit test` on Linux for headless tests and
time to first frame with the launcher and native executable.
