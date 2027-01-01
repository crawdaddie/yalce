"""Run from the repository root with python -m unittest test.test_newt."""

import unittest
import torch

from libs.newt import HOP, LIMIT, NEWT, Synth, spectral_loss


class TestNewt(unittest.TestCase):
    def setUp(self):
        torch.manual_seed(7)

    def test_tables(self):
        bank = NEWT(3)
        x = torch.linspace(-4, 4, 501).expand(2, 3, -1)
        torch.testing.assert_close(bank.fast()(x), bank(x.clamp(-LIMIT, LIMIT)),
                                   atol=1e-6, rtol=1e-5)

    def test_synthesis(self):
        model = Synth()
        hz = torch.full((2, 16), 220.)
        controls = torch.randn(2, 16, 2)
        noise = torch.randn(2, 16 * HOP)
        audio = model(hz, controls, noise)
        self.assertEqual(audio.shape, noise.shape)
        self.assertEqual(spectral_loss(audio, audio).item(), 0.)
        spectral_loss(audio, noise).backward()
        for name, p in model.named_parameters():
            self.assertTrue(torch.isfinite(p.grad).all(), name)
        with torch.no_grad():
            fast = model.fast()
            torch.testing.assert_close(fast(hz, controls, noise), audio, atol=1e-5, rtol=1e-5)
            prefix = model(hz[:, :8], controls[:, :8], noise[:, :8 * HOP])
            torch.testing.assert_close(prefix, audio[:, :8 * HOP], atol=1e-5, rtol=1e-5)
