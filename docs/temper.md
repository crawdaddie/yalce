# Temper

[Temper.ylc](../libs/audio_jit/Temper.ylc) ports Creative Intent's
[Temper DSP](https://github.com/creativeintent/temper/blob/3795450eef941a7cc6766c526c77a7b872fd2926/Dsp/temper.dsp)
to YLC. The effect runs at 8x; controls arrive at host rate.

```ylc
open libs/audio_jit/Temper;

let effect = @Audio fn input -> Temper.default input;;
let voice = @Audio fn hz ->
  saw_osc hz * 0.15
    |> Temper.process 4000. 2. 4. 1. 0.7 -36. -6.
;;

voice 110. |> play_node;
```

`Temper.process cutoff resonance drive curve saturation feedback level input`
accepts mono or expanded multichannel signals. Each channel has independent
filter, smoothing, envelope, resampler, and feedback state.

| Parameter | Range | Default | Meaning |
| --- | --- | --- | --- |
| cutoff | 100–20000 Hz | 20000 | Resonant prefilter cutoff |
| resonance | 1–8 | 1 | Prefilter Q |
| drive | -10–10 | 4 | Signed linear gain, **not dB** |
| curve | 0.1–4 | 1 | Rational waveshaper curvature |
| saturation | 0–1 | 1 | Mix before the modulated allpass |
| feedback | -60–-24 dB | -60 | Feedback gain after DC blocking |
| level | -24–24 dB | -3 | Output gain after the feedback tap |

Parameters clamp to these ranges. Saturation zero still applies phase
distortion. Feedback -60 dB retains the original small feedback signal.

```text
input -> upsample 8x -> resonant LP -> (+) -> shaper/allpass -> DC block -> gain -> downsample
                                      ^                         |
                                      +------ feedback gain <---+
```

The YLC core retains the original cotangent smoothing, 0.995 control
smoothing, peak follower with 40 ms release, rational transfer, 0.24 shaper
gain, modulated first-order allpass, DC blocker, and 4x output compensation.
`Temper.tick` is the implementation helper; `process` and `default` are the
intended entry points.

## Added UGen

YLC lacks a general oversampled callback. `fir8 phase input`, implemented in
[osc_kernels.c](../libs/audio_jit/osc_kernels.c), supplies one polyphase FIR
branch. Its 257-tap Blackman-windowed sinc has a cutoff of 0.45 times the
host sample rate and unity interpolation gain. Use phases 0–7 at separate,
fixed call sites, once per host sample. For decimation, sum reversed phases
and divide by eight. `Temper.process` uses a statically unrolled fold and
explicit shared core state to execute eight consecutive substeps.

Existing YLC arrays, arithmetic, and Math functions implement everything
else; no additional filter or waveshaper kernel is needed.

## Differences

- Resampling uses linear-phase FIR instead of JUCE's cascaded half-band IIR.
  The resampling pair introduces 31.125 host samples of delay, without
  automatic compensation. Parallel dry paths need alignment.
- The core uses the actual 8x sample rate. Upstream's generated Faust code
  caps its internal rate constants at 192 kHz, even when JUCE runs faster.
- Calculations use doubles rather than upstream's floats.
- This is a YLC effect, without the JUCE GUI, presets, or VST/AU packaging.

These differences prevent sample-identical output from the original plugin.

## Run and verify

```sh
make -C libs/audio_jit
./build/ylc --base . temper_demo.ylc
python3 test/test_temper.py
```

The headless test compares the core against the Faust equations and the
complete effect against independent convolution at 44.1, 48, and 96 kHz.
It also checks every FIR phase, resampling roundtrip, defaults, parameter
clamps, modulation, silence, and stereo isolation.

The port retains Creative Intent's copyright and GPL-3.0-or-later license;
see [the license](licenses/TEMPER-GPL-3.0.txt).
