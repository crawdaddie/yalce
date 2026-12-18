"""Compare saved FP32 stages with an independent NumPy checkpoint forward pass."""
import argparse
import json
import mmap
from pathlib import Path
import struct

import numpy as np

ABS_TOL = 5e-4
REL_TOL = 5e-4
# IDs for loadqwen.ylc's default prompt: "blah blah blah...".
DEFAULT_TOKENS = [70614, 52561, 52561, 1112]


def compare(directory, name, expected):
    actual = np.fromfile(directory / (name + '.bin'), dtype='<f4').reshape(expected.shape)
    if not np.isfinite(actual).all() or not np.isfinite(expected).all():
        raise AssertionError(f'{name}: nonfinite activations')
    error = np.abs(actual - expected)
    print(f'{name}: max error {error.max():.3g}, RMS error {np.sqrt(np.mean(error**2)):.3g}', flush=True)
    np.testing.assert_allclose(actual, expected, rtol=REL_TOL, atol=ABS_TOL)
    return actual


def run(model_dir, snapshots, tokens):
    config = json.loads((model_dir / 'config.json').read_text())
    heads = config['num_attention_heads']
    kv_heads = config['num_key_value_heads']
    hidden = config['hidden_size']
    width = hidden // heads
    count = len(tokens)
    groups = heads // kv_heads
    positions = np.arange(count, dtype=np.float32)
    frequencies = config['rope_theta'] ** (-np.arange(0, width, 2, dtype=np.float32) / width)
    angles = positions[:, None, None] * frequencies[None, None, :]
    cosine, sine = np.cos(angles), np.sin(angles)
    mask = np.triu(np.ones((count, count), dtype=bool), k=1)

    with (model_dir / 'model.safetensors').open('rb') as file:
        with mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as mapped:
            header_size = struct.unpack_from('<Q', mapped)[0]
            header = json.loads(mapped[8:8 + header_size])
            data_start = 8 + header_size

            def weight(name):
                info = header[name]
                assert info['dtype'] == 'BF16', name
                raw = np.frombuffer(mapped, dtype='<u2', count=np.prod(info['shape']),
                                    offset=data_start + info['data_offsets'][0])
                return (raw.astype(np.uint32) << 16).view(np.float32).reshape(info['shape'])

            def norm(x, name):
                inverse = 1 / np.sqrt(np.mean(x * x, axis=-1, keepdims=True) + config['rms_norm_eps'])
                return x * inverse * weight(name)

            def linear(x, name):
                output = x @ weight(name + '.weight').T
                if name + '.bias' in header:
                    output += weight(name + '.bias')
                return output

            def rotate(x):
                halves = np.split(x, 2, axis=-1)
                return np.concatenate((halves[0] * cosine - halves[1] * sine,
                                       halves[1] * cosine + halves[0] * sine), axis=-1)

            embedding = weight('model.embed_tokens.weight')
            x = embedding[tokens]
            compare(snapshots, '01-embedding', x)
            for index in range(config['num_hidden_layers']):
                prefix = f'model.layers.{index}.'

                def stage(name, value):
                    if index == 0:
                        compare(snapshots, name, value)
                    return value

                normalized = stage('02-rmsnorm', norm(x, prefix + 'input_layernorm.weight'))
                q = stage('03-projection-q', linear(normalized, prefix + 'self_attn.q_proj'))
                k = stage('03-projection-k', linear(normalized, prefix + 'self_attn.k_proj'))
                v = stage('03-projection-v', linear(normalized, prefix + 'self_attn.v_proj'))
                q = rotate(q.reshape(count, heads, width))
                k = rotate(k.reshape(count, kv_heads, width))
                stage('04-rope-q', q.reshape(count, hidden))
                stage('04-rope-k', k.reshape(count, kv_heads * width))
                stage('04-rope-v', v)
                k = np.repeat(k, groups, axis=1)
                v = np.repeat(v.reshape(count, kv_heads, width), groups, axis=1)
                scores = np.einsum('thd,shd->hts', q, k) / np.sqrt(np.float32(width))
                scores[:, mask] = -np.inf
                probabilities = np.exp(scores - scores.max(axis=-1, keepdims=True))
                probabilities /= probabilities.sum(axis=-1, keepdims=True)
                attended = np.einsum('hts,shd->thd', probabilities, v).reshape(count, hidden)
                stage('05-attention', attended)
                output = stage('06-output', linear(attended, prefix + 'self_attn.o_proj'))
                x = stage('07-residual', x + output)
                normalized = stage('08-postnorm', norm(x, prefix + 'post_attention_layernorm.weight'))
                gate = linear(normalized, prefix + 'mlp.gate_proj')
                up = linear(normalized, prefix + 'mlp.up_proj')
                with np.errstate(over='ignore'):
                    expanded = stage('09-swiglu', (gate / (1 + np.exp(-gate))) * up)
                down = stage('10-down', linear(expanded, prefix + 'mlp.down_proj'))
                x = stage('11-block', x + down)
            final = norm(x, 'model.norm.weight')
            compare(snapshots, '12-finalnorm', final)
            logits = final[-1:] @ embedding.T
            actual = compare(snapshots, '13-logits', logits)
            expected_id = int(logits.argmax())
            assert int(actual.argmax()) == expected_id
            print(f'All 24 blocks agree; greedy next-token ID: {expected_id}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--model', type=Path, default=Path('Qwen2.5-0.5B'))
    parser.add_argument('--snapshots', type=Path, default=Path('build/qwen/plots'))
    parser.add_argument('--tokens', type=int, nargs='+', default=DEFAULT_TOKENS)
    args = parser.parse_args()
    run(args.model, args.snapshots, args.tokens)
