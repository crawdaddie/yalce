# Neural waveshaping

PyTorch implementation of [Hayes, Saitis and Fazekas (2021)](https://arxiv.org/pdf/2107.05050).
Run from the repository root with PyTorch 2.x. Tests use
`OMP_NUM_THREADS=2 python -m unittest test.test_newt`.

## Train a transfer curve for Yalce

This small example fits a known curve. Replace x and target with aligned
input and output amplitudes to learn a memoryless distortion.

```python
import torch
from libs.newt import NEWT

torch.manual_seed(7)
bank = NEWT(1)
opt = torch.optim.Adam(bank.parameters(), lr=0.01)
x = torch.linspace(-3, 3, 1024).reshape(1, 1, -1)
target = 0.65 * (2 * x).sin()
for _ in range(350):
    opt.zero_grad()
    loss = (bank(x) - target).square().mean()
    loss.backward()
    opt.step()
bank.fast().export_ylc("Voice.ylc")
```

Save beside Voice.ylc and run with Yalce. The arguments are input gain,
input bias, output gain, output bias and signal.

```ocaml
open libs/audio_jit/DSP;
import Voice;
let demo = @Audio fn hz -> Voice.unit 2.5 0. 0.22 0. (sin_osc hz);;
demo 110. |> play_node;
```

Each module exports one learned transfer function. FastNEWT interpolates
4,096 samples over [-3, 3] and holds the endpoints outside that range.
The neural version extrapolates. Check the range of the driven signal.

## Train the full synth

Supply mono 16 kHz audio shaped [batch, frames × 128], raw pitch in Hz
[batch, frames] and standardized pitch and A-weighted loudness
[batch, frames, 2]. Use training-set statistics for both training and
inference. Feature extraction and dataset preparation are external.

```python
from libs.newt import Synth, spectral_loss
import torch

model = Synth()
opt = torch.optim.Adam(model.parameters(), lr=1e-3)
schedule = torch.optim.lr_scheduler.StepLR(opt, 10000, 0.9)
for hz, controls, target in batches:
    opt.zero_grad()
    loss = spectral_loss(model(hz, controls), target)
    loss.backward()
    torch.nn.utils.clip_grad_norm_(model.parameters(), 2.0)
    opt.step()
    schedule.step()

torch.save(model.state_dict(), "synth.pt")
fast = model.fast()
with torch.no_grad():
    audio = fast(hz, controls)
```

The paper used 120,000 updates with eight four-second clips per batch.
Start with short clips on CPU. The grouped sine layers retain audio-rate
activations during training.

Each call starts a new clip. Pass the same white noise tensor as the third
argument for repeatable comparisons. This implementation averages the 64
shapers, ramps controls from the previous frame, uses softplus for noise
magnitudes and uses quarter-window STFT hops. The full controller, noise
and reverb run in PyTorch. Yalce exports only the selected shaper.
