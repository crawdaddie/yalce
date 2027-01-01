"""Neural Waveshaping Synthesis (Hayes, Saitis and Fazekas, 2021)."""

import math
from copy import deepcopy
from pathlib import Path

import torch
from torch import nn
from torch.nn import functional as F

RATE = 16000
HOP = 128
TAPS = 256
WIDTH = 128
CHANNELS = 64
LIMIT = 3.0
POINTS = 4096


def _controls(outputs):
    layers = []
    for _ in range(3):
        layers.extend((nn.Linear(WIDTH, WIDTH), nn.LayerNorm(WIDTH), nn.ReLU()))
    return nn.Sequential(*layers, nn.Linear(WIDTH, outputs))


class NEWT(nn.Module):
    """Independent sine MLPs. Input and output are [batch, channels, samples]."""

    def __init__(self, channels=CHANNELS):
        super().__init__()
        self.channels = channels
        hidden = channels * 8
        self.layers = nn.ModuleList(
            nn.Conv1d(i, o, 1, groups=channels)
            for i, o in ((channels, hidden), (hidden, hidden),
                         (hidden, hidden), (hidden, channels))
        )

    def forward(self, x):
        for layer in self.layers[:-1]:
            x = layer(x).sin()
        return self.layers[-1](x)

    @torch.no_grad()
    def fast(self):
        grid = self.layers[0].weight.new_empty(POINTS)
        torch.linspace(-LIMIT, LIMIT, POINTS, out=grid)
        return FastNEWT(self(grid.expand(1, self.channels, -1))[0])


class FastNEWT(nn.Module):
    """Frozen transfer functions sampled on the paper's closed interval."""

    def __init__(self, tables):
        super().__init__()
        self.register_buffer("tables", tables)

    def forward(self, x):
        if x.ndim != 3 or x.size(1) != self.tables.size(0):
            raise ValueError("Expected one input channel per table")
        last = self.tables.size(1) - 1
        pos = (x.clamp(-LIMIT, LIMIT) + LIMIT) * (last / (2 * LIMIT))
        left = pos.long().clamp_max(last - 1)
        bank = self.tables.expand(x.size(0), -1, -1)
        return torch.lerp(bank.gather(2, left), bank.gather(2, left + 1), pos - left)

    def export_ylc(self, path, channel=0):
        """Export one curve for Yalce's native shaper."""
        values = self.tables[channel].tolist()
        if not all(map(math.isfinite, values)):
            raise ValueError("Cannot export non-finite weights")
        data = ", ".join(f"{v:.12f}" for v in values)
        Path(path).write_text(
            "open libs/audio_jit/DSP_common;\n"
            f"let curve = [| {data} |];\n"
            "let unit = @Audio fn gain bias scale offset x ->\n"
            f"  scale * shaper curve ((gain * x + bias) / {LIMIT}) + offset\n;;\n"
        )


def _upsample(frames):
    # Ramp from the last frame to the current one without looking ahead.
    prev = torch.cat((frames[:, :1], frames[:, :-1]), dim=1)
    t = torch.arange(1, HOP + 1, device=frames.device, dtype=frames.dtype) / HOP
    return torch.lerp(prev.unsqueeze(-1), frames.unsqueeze(-1), t).flatten(1)


def _filtered_noise(noise, magnitudes):
    ir = torch.fft.irfft(magnitudes).roll(TAPS // 2, -1)
    ir = ir * torch.hann_window(TAPS, device=ir.device, dtype=ir.dtype)
    # Overlap-save keeps the previous block's noise across filter changes.
    blocks = F.pad(noise, (TAPS - 1, 0)).unfold(1, TAPS + HOP - 1, HOP)
    n = blocks.size(-1)
    filtered = torch.fft.irfft(torch.fft.rfft(blocks) * torch.fft.rfft(ir, n), n)
    return filtered[..., -HOP:].flatten(1)


class Synth(nn.Module):
    """16 kHz mono synth. Supply raw Hz separately from standardized controls."""

    def __init__(self):
        super().__init__()
        self.encoder = nn.GRU(2, WIDTH, batch_first=True)
        self.project = nn.Linear(WIDTH, WIDTH)
        self.affine = _controls(4 * CHANNELS)
        self.noise = _controls(TAPS // 2 + 1)
        self.register_buffer("partials", torch.arange(1, 102))
        self.mixer = nn.Linear(len(self.partials), CHANNELS)
        self.shaper = NEWT()
        self.tail = nn.Parameter(torch.randn(2 * RATE - 1) * 1e-3)

    def fast(self):
        result = deepcopy(self).eval()
        result.shaper = self.shaper.fast()
        return result

    def forward(self, hz, controls, noise=None):
        if hz.ndim != 2 or not hz.size(1) or controls.shape != (*hz.shape, 2):
            raise ValueError("Expected Hz [B,F] and controls [B,F,2]")
        z = self.project(self.encoder(controls)[0])
        freq = _upsample(hz)
        # Accumulate in double precision to avoid drift in high partials.
        phase = freq.double().cumsum(1) * (math.tau / RATE)
        osc = (phase.unsqueeze(-1) * self.partials).cos().to(z.dtype)
        mask = (freq.unsqueeze(-1) * self.partials < RATE / 2) & (freq.unsqueeze(-1) > 0)
        x = self.mixer(osc * mask).transpose(1, 2)
        params = self.affine(z).transpose(1, 2)
        gain, bias, scale, offset = (
            _upsample(p.flatten(0, 1)).reshape_as(x) for p in params.chunk(4, dim=1)
        )
        shaped = scale * self.shaper(gain * x + bias) + offset
        if noise is None:
            noise = torch.randn_like(freq)
        if noise.shape != freq.shape:
            raise ValueError("Expected noise [B,F*128]")
        dry = shaped.mean(1) + _filtered_noise(noise, F.softplus(self.noise(z)))

        # Pad for linear convolution and fix the first wet tap at zero.
        n = dry.size(1) + self.tail.numel()
        wet = torch.fft.rfft(dry, n) * torch.fft.rfft(F.pad(self.tail, (1, 0)), n)
        return dry + torch.fft.irfft(wet, n)[:, :dry.size(1)]


def spectral_loss(audio, target):
    """Mean spectral convergence plus log-magnitude distance (eqs. 5–6)."""
    if audio.shape != target.shape or audio.ndim != 2:
        raise ValueError("Expected matching [batch, samples] tensors")
    losses = []
    for size in (512, 1024, 2048):
        window = torch.hann_window(size, device=audio.device, dtype=audio.dtype)
        spec = torch.stft(torch.cat((audio, target)), size, size // 4,
                          window=window, pad_mode="constant", return_complex=True)
        pred, ref = spec.abs().clamp_min(1e-7).flatten(1).chunk(2)
        convergence = (pred - ref).norm(dim=1) / ref.norm(dim=1)
        losses.append(convergence.mean() + F.l1_loss(pred.log(), ref.log()))
    return torch.stack(losses).mean()
