# Overwitch audio nodes

Build with `make -C libs/overwitch`. Requires liboverwitch, libsamplerate and
JACK ring buffers; no JACK server is needed.

The capture driver accepts devices supported by the installed liboverwitch.
Channel counts and labels come from its device descriptors. Models with mono
tracks are supported alongside models with stereo tracks. Enable Overbridge
USB mode and close other clients using the device.

```ylc
open libs/audio_jit/DSP;
import libs/overwitch/Overwitch;

Overwitch.list_devices ();
let device = Overwitch.open_device "Digitone II";
Overwitch.list_channels device;

let track = Overwitch.channel device 2;
let main = Overwitch.stereo device 0;
```

Use the exact model name printed by `list_devices`. Opening selects the first
matching device; multiple units of the same model cannot yet be selected
individually. Different models can be open together. Repeated opens share
capture and nodes; reopening after close creates a new handle.

`open_device` blocks the control thread until capture is running, usually after
about seven seconds of clock calibration. An internal silent node keeps capture
advancing on the audio thread before you route any channels. A failed open or
calibration returns `Ptr 0`; no separate startup `wait` call is required.

`channel device index` returns a mono node. `stereo device first` combines
two adjacent channels into a stereo node; it does not infer track boundaries.
Indices start at zero and follow the device's printed channel layout. Route
these nodes with `~>` into ordinary effects. Create devices and channel nodes
on the control thread before starting musical patterns.

| Call | Result |
| --- | --- |
| `list_devices ()` | Print connected model names/channel counts; return count, or -1 on discovery failure. |
| `open_device name` | Wait for calibration; return a running device handle, or `Ptr 0` on failure. |
| `channels device` | Capture channel count; zero for an invalid handle. |
| `list_channels device` | Print capture channel indices and labels. |
| `channel device index` | Mono node; `Ptr 0` for invalid indices or allocation failure. |
| `stereo device first` | Stereo node; `Ptr 0` unless both channels exist. |
| `level device index` | Latest captured mono-channel peak. |
| `status device` | `closed`, `tuning`, `running`, `retuning`, or `failed`. |
| `wait device` | Optional wait for recovery after retuning; return running, closed, or failed. |
| `calibrate device midi channel first width note` | Send 16 timestamped notes at 16 Hz; return the rounded mean offset in samples, or -1 on failure. |
| `latency_samples device` | Last measured offset; -1 when unavailable or the latest calibration failed. |
| `close device` | Release USB; existing nodes become silent after buffered audio drains. |

Existing `libs/overwitch/DN2` imports and `DN2.track0`…`track15` remain available.
Its model-specific mapping lives in `DN2.ylc`, using the generic `Overwitch`
module. Both modules load `liboverwitch_ylc.so`.
`DN2.digitone_midi` exposes the device from `libs/midi/dn2_midi`; zero means
unavailable. That module opens MIDI through `engine/bindings/MIDI` without
initializing audio or loading Overwitch. Set its `port_name` if the ALSA port
name differs. Capture uses liboverwitch; calibration MIDI uses the engine's
existing MIDI backend.
`DN2` initializes its MIDI module after opening USB capture, because USB
configuration invalidates MIDI subscriptions established beforehand.

After clock calibration and MIDI connection, `DN2` automatically measures note
latency on hardware track 16 (`DN2.track15`), using receive channel 16 and note
60. The 16 Hz burst adds about 1.2 seconds. Set `calibration_track`,
`calibration_channel`, and `calibration_note` in `DN2.ylc` for another setup.
Put B:173 on hardware track 16 in reserved pattern H16. Calibration selects
H16 through MIDI Program Change, then restores the previous pattern even when
measurement fails. A read-only SysEx settings query supplies the previous
pattern and Program Change receive channel. If unavailable, it returns to A01.
Pattern changes use MIDI channel 16. Enable Program Change receive and set
Program Change IN CH to 16 (independent of track 16's note receive channel),
stop the hardware transport, and disable Perform Kit mode before startup.
Keep Auto channel different from 16 (e.g. 10), so calibration notes address
track 16 rather than the selected track.
No presets or patterns are written. `calibration_preset` only labels the sound.
Normal process exit retries a pending restoration; forced termination cannot.

`DN2.latency_samples ()` returns the measured offset. `DN2.calibrate ()` reruns
the measurement; successful startup results are reused on module lookups.
The C diagnostic reports mean, median, range, and maximum deviation from the
median. Measurement compares scheduled MIDI ticks with returned audio samples
before effects, independent of the configured audio message offset.

The detector uses 10% of each hit's peak, a 2 ms quiet gap, and an onset delay below 62.5 ms.
Missing hits, clipping, clock changes, or overlapping sustained notes
invalidate the result. Patch attack contributes to the measured delay.
Calibration capture storage is retained per device, including after close.

Calibration does not set engine compensation globally. `dn2_latency.ylc`
uses the measured value with `set_audio_offset` before its verification capture.

For MIDI without Overwitch:

```ylc
import libs/midi/dn2_midi;
import engine/bindings/MIDI;

let device = dn2_midi.device;
```

Timestamped notes still require an audio clock, e.g. from `libs/audio_jit/DSP`.

Device support and layouts depend on the installed Overwitch version. Closed graph
handles/nodes remain allocated until process exit, as before.

Run `make -C libs/overwitch test` for mock-device graph, resampler and YLC tests.
Other physical models still need hardware validation.
