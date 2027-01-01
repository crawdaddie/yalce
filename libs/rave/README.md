# RAVE audio effect

Build with a Python environment containing PyTorch 2.x and with libsamplerate
development headers installed. The native library links LibTorch directly.

```sh
make -C libs/audio_jit
make -C libs/rave PYTHON=/path/to/venv/bin/python
./build/ylc rave.ylc
```

Load trusted TorchScript exports after starting the audio engine.

```ocaml
open libs/audio_jit/DSP;
import libs/rave/Rave;

let model = Rave.load "/path/to/percussion.ts";
let transfer = @Audio fn id input ->
  Rave.fx id 0. 0. 0.5 0.5 input
;;
```

Use one handle per live signal chain. A failed load returns zero. The first
16 loads stay resident until exit. The UGen accepts mono input and emits
stereo, duplicating mono output. It needs real-time pacing. Offline renders
can outrun the inference worker.

For cached RAVE exports the four controls are chaos, latent dimension,
scale and offset, each from 0 to 1. Scale and offset are neutral at 0.5.
The worker converts sample rates and runs 2,048-sample model blocks.
For [Neutone FX](https://github.com/Neutone/neutone_sdk) SampleQueueWrapper
exports the four controls follow the model's parameter order. The SDK
handles resampling. Controls are sampled at the end of each input block.

Output starts after at least 4,096 buffered samples plus inference and
model delay. Underruns produce silence while the queue refills. If the
worker falls behind, the full input queue drops new samples.

Run the stereo test from the repository root with
`python3 test/test_rave.py /path/to/percussion.ts`. Add `--live` to
exercise audio device startup and shutdown.
