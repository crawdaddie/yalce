"""Measure a left reference against a right MIDI return; requires NumPy/SciPy."""

import argparse

import numpy as np
from scipy.io import wavfile

MIN_LEVEL = 1e-5
HIT_SPACING = 0.5
SEARCH_SECONDS = 0.25
NOISE_MULTIPLIER = 8


def measure(rate, audio, fraction=0.05, expected=32):
    if rate <= 0 or audio.ndim != 2 or audio.shape[1] != 2:
        raise ValueError("Expected a stereo recording")
    if not 0 < fraction < 1 or expected < 1:
        raise ValueError("Threshold must be between 0 and 1; expected hits positive")

    if np.issubdtype(audio.dtype, np.integer):
        info = np.iinfo(audio.dtype)
        midpoint = (info.max + 1) / 2 if info.min == 0 else 0
        scale = midpoint if midpoint else -float(info.min)
        audio = (audio.astype(float) - midpoint) / scale
    if not np.isfinite(audio).all() or not len(audio):
        raise ValueError("Recording is empty or contains non-finite samples")
    if np.max(np.abs(audio)) >= 1:
        raise ValueError("Recording clips; lower levels and repeat")

    reference, returned = np.abs(audio).T
    threshold = max(MIN_LEVEL, float(reference.max()) * fraction)
    candidates = np.flatnonzero(reference > threshold)
    references = []
    spacing = round(rate * HIT_SPACING)
    for sample in candidates:
        if not references or sample - references[-1] >= spacing:
            references.append(int(sample))
    if len(references) != expected:
        raise ValueError(f"Expected {expected} reference hits, found {len(references)}")

    radius = round(rate * SEARCH_SECONDS)
    offsets = []
    for index, reference_at in enumerate(references):
        start = max(0, reference_at - radius)
        end = min(len(returned), reference_at + radius)
        window = returned[start:end]
        # Pre-trigger silence supplies a noise floor; use a short, dry patch.
        baseline = returned[start:max(start, reference_at - radius // 2)]
        noise = float(np.median(baseline)) if len(baseline) else 0
        threshold = max(MIN_LEVEL, float(window.max()) * fraction,
                        NOISE_MULTIPLIER * noise)
        crossings = np.flatnonzero(window > threshold)
        if not len(crossings):
            offsets.append(np.nan)
            continue
        offsets.append(start + int(crossings[0]) - reference_at)
    offsets = np.array(offsets)
    if not np.isfinite(offsets).any():
        raise ValueError("No clear hardware onset for any hit")
    return offsets


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wav")
    parser.add_argument("--expected", type=int, default=32)
    parser.add_argument("--threshold", type=float, default=0.05,
                        help="onset fraction of each hit's peak (default: 0.05)")
    args = parser.parse_args()
    try:
        rate, audio = wavfile.read(args.wav)
        offsets = measure(rate, audio, args.threshold, args.expected)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")

    missing = np.flatnonzero(~np.isfinite(offsets)) + 1
    valid = offsets[np.isfinite(offsets)]
    mean = float(np.mean(valid))
    median = float(np.median(valid))
    residual = valid - median
    print(f"{len(valid)}/{len(offsets)} hardware hits detected at {rate} Hz; positive = hardware late")
    if len(missing):
        print("Missing hardware hits: " + ", ".join(map(str, missing)))
        print("Incomplete capture: statistics cover detected hits only; repeat before compensating.")
    print(f"Median offset: {median:g} samples ({median * 1000 / rate:.3f} ms)")
    print(f"Mean offset: {mean:g} samples ({mean * 1000 / rate:.3f} ms)")
    print(f"Range: {valid.min():g}..{valid.max():g} samples")
    print(f"95th percentile absolute residual: {np.percentile(abs(residual), 95):.1f} samples")
    print(f"Maximum absolute residual: {abs(residual).max():g} samples")
    print("Per-hit offsets: " + ", ".join(
        f"{value:g}" if np.isfinite(value) else "missing" for value in offsets))
    print("Includes patch attack; onset threshold affects the result.")
    return 1 if len(missing) else 0


if __name__ == "__main__":
    raise SystemExit(main())
