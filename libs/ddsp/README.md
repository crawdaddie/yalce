# DDSP for Yalce

Native array and autograd port of selected [Magenta DDSP](https://github.com/magenta/ddsp/tree/676aa9d) processors, adapted from Google LLC's Apache 2.0 release. See LICENSE.

Run from the repository root with a built Yalce compiler and audio plugin.

```sh
build/ylc --base "$PWD" examples/ddsp/voice.ylc
python test/test_ddsp.py
python test/test_ddsp.py --cuda
```

## Synthesis

Import `libs/ddsp/DDSP`. Each call renders a mono clip from scratch. Use double arrays with nonnegative frequencies and levels.

- `resample hop frames` linearly interpolates frame controls and holds the last frame for one hop.
- `harmonic rate hz amp weights` takes sample-rate pitch and amplitude envelopes plus one fixed partial distribution. It removes harmonics at or above Nyquist and renormalizes the remainder.
- `sinusoidal width freq amp` takes flattened [samples, oscillators] controls. Divide Hz by sample rate before passing frequencies. Phase advances before sampling.
- `wavetable rate hz amp table` uses periodic linear interpolation starting at phase zero.
- `frequency_ir magnitudes` converts DC through Nyquist bins into a Hann-windowed causal FIR. `filtered_noise n magnitudes` filters uniform white noise. For repeatable input use `fir taps x`.
- `reverb ir x` adds a same-length wet signal with tap zero muted. `exp_decay_ir length gain decay` creates a random decaying impulse response.
- `variable_delay max_samples phase x` accepts per-sample normalized delays. `mix level a b` uses equal-power gains, with level one selecting a.

Array synths return empty arrays on incompatible lengths. FIR uses direct convolution, so long reverbs are expensive. Filter responses are fixed per call.

## Training

Open `libs/ddsp/Train` for the existing Yalce tensor API. `oscillator freq amp` takes two [samples, oscillators] tensors and returns an optional mono tensor. `filter_signal taps x` supports gradients for both operands. `train_loss prediction target` takes a target array, accumulates gradients through the tensor tree and returns the pre-update loss. Rebuild the tree and clear parameter gradients between steps. See [the test](../../test/ddsp.ylc).

`Spectral.loss_grad` returns the loss and audio gradient for a fixed target. It sums mean absolute magnitude differences across six periodic Hann windows from 64 to 2048 samples, 75% overlap and zero padding at the end. Only the oscillator bank and FIR have tensor adapters.

## CUDA

The optional [CUDA example](../../examples/ddsp/Cuda.ylc) uses the Qwen example's driver, NVRTC compiler, stream and temporary buffers. It inherits Qwen's CUDA 13 paths, compute_120 target and kernel initialization. Only the FIR forward pass runs on the GPU. The CPU library runs independently.

This port omits TensorFlow models, checkpoints, data pipelines, processor DAGs, pretrained pitch extraction and the upstream training framework.
