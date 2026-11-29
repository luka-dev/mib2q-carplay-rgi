#!/usr/bin/env python3
"""Tiny CPU correctness checks only; no cache, training or evaluation data.

Optional --init C26.pt checks the actual initialization; otherwise a temporary
random ConvNetSplit fixture checks the architecture. --c-reference also builds
the existing C centre replay in a temporary directory for operator parity.
"""
import argparse
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
import torch
import transfer_vocal as tv
import native_vocal as nv
import mask_net as mn

INIT = None
C_REFERENCE = False


def reference(x, attack, release, repeat=2, seed_first=False):
    """Independent ordinary Torch recurrence, including gradient graph."""
    prev = torch.zeros_like(x[:, 0])
    rows = []
    for h, value in enumerate(x.repeat_interleave(repeat, dim=1).unbind(1)):
        alpha = torch.ones_like(prev) if seed_first and h == 0 else torch.where(value > prev, attack, release)
        prev = prev + alpha*(value-prev)
        rows.append(prev)
    return torch.stack(rows, 1)


class TransferTests(unittest.TestCase):
    def setUp(self):
        torch.manual_seed(193)

    def test_ema_reference_backward_and_strides(self):
        for dtype in (torch.float32, torch.float64):
            for repeat, seeded, up, down in [(2, False, 30., 300.), (1, True, 43., 43.)]:
                x = torch.rand(2, 4, 5, dtype=dtype).transpose(1, 2).requires_grad_()
                ref_x = x.detach().clone().requires_grad_()
                alpha = [torch.tensor(tv.library().transfer_alpha(ms), dtype=dtype) for ms in (up, down)]
                expected = reference(ref_x, *alpha, repeat, seeded)
                actual = tv.ema(x, up, down, repeat, seeded)
                tol = 2e-7 if dtype == torch.float32 else 1e-14
                torch.testing.assert_close(actual, expected, atol=tol, rtol=tol)
                weights = torch.randn(actual.shape[::-1], dtype=dtype).permute(2, 1, 0)
                (actual*weights).sum().backward()
                (expected*weights).sum().backward()
                torch.testing.assert_close(x.grad, ref_x.grad, atol=tol, rtol=tol)

    def test_finite_difference_away_from_ties(self):
        x = torch.tensor([[[.8, .6], [.01, .02], [.9, .95]]], dtype=torch.double, requires_grad=True)
        self.assertTrue(torch.autograd.gradcheck(tv.ema, (x,), eps=1e-6, atol=1e-7, rtol=1e-5))
        target = tuple(torch.rand(1, 6, 2, dtype=torch.double) for _ in range(3))
        z = torch.tensor([[[-1., 1.], [2., -2.], [-3., 3.]]], dtype=torch.double, requires_grad=True)
        self.assertTrue(torch.autograd.gradcheck(lambda y: tv.allocation_loss(y, target)[0], (z,), eps=1e-6, atol=1e-7))

    def test_native_windows_and_complex_sources(self):
        for n_samples in (8192, 16384):
            stems = torch.randn(1, 4, 2, n_samples)*.02
            native = nv.targets(torch, stems)
            n = native[0].shape[1]
            G = tv.spectrum(stems)
            power = G.abs().square().sum(2).permute(0, 2, 3, 1)
            power = power[:, :2*n, :129].reshape(1, n, 2, 129, 4).mean(2)
            torch.testing.assert_close(power, native[3], atol=0, rtol=0)
            self.assertEqual(n, (n_samples-1024)//512)
            a, pv, po = tv.source_targets(stems, 0, n)
            torch.testing.assert_close(pv, G[:, 0, :, :2*n, :129].mean(1).abs().square())
            torch.testing.assert_close(po, G[:, 1:, :, :2*n, :129].sum(1).mean(1).abs().square(), atol=1e-6, rtol=1e-5)
            self.assertEqual(a.shape, (1, 2*n, 129))
        impulse = torch.zeros(1, 4, 2, 8192)
        impulse[0, 0, :, 0] = 1
        z = tv.spectrum(impulse)
        expected = torch.sin(torch.pi*(torch.tensor([256., 0.])+.5)/1024)
        torch.testing.assert_close(z[0, 0, 0, :2, 0].real, expected)
        impulse[:, 1] = impulse[:, 0]
        impulse[:, 2] = -impulse[:, 0]
        _, _, po = tv.source_targets(impulse, 0, 14)
        self.assertEqual(float(po.sum()), 0.)  # O cancellation before squaring
        impulse[:, 0, 1] = -impulse[:, 0, 0]
        _, pv, _ = tv.source_targets(impulse, 0, 14)
        self.assertEqual(float(pv.sum()), 0.)  # antiphase vocal has zero Mid

    def test_authority_reference_and_edges(self):
        X = torch.randn(1, 2, 8, 129, dtype=torch.complex64)
        X[:, 1] = .8*X[:, 0] + .1*X[:, 1]
        L, R = X[:, 0], X[:, 1]
        alpha = torch.tensor(tv.library().transfer_alpha(43.))
        pl = reference(L.abs().square(), alpha, alpha, 1, True)
        pr = reference(R.abs().square(), alpha, alpha, 1, True)
        cross = reference((L*R.conj()).real, alpha, alpha, 1, True)
        hz = torch.arange(129)*(48000/1024)
        expected = tv.smoothstep(2*cross/(pl+pr+1e-12), .6, .9)*tv.smoothstep(hz, 150, 250)*(1-tv.smoothstep(hz, 4000, 6000))
        torch.testing.assert_close(tv.authority(X), expected)
        self.assertTrue((expected[..., :4] == 0).all())
        self.assertTrue((expected[..., -1] == 0).all())
        X[:, 1] = 0
        self.assertEqual(float(tv.authority(X).sum()), 0.)

    def test_degenerate_loss_and_w_zero_gradient(self):
        for no_a, no_v, no_o in [(True, False, False), (False, True, False),
                                  (False, False, True), (True, True, True)]:
            z = torch.randn(2, 3, 5, requires_grad=True)
            target = [torch.rand(2, 6, 5) for _ in range(3)]
            for i, disabled in enumerate((no_a, no_v, no_o)):
                if disabled:
                    target[i].zero_()
            value, voice, other = tv.allocation_loss(z, target)
            value.backward()
            self.assertTrue(torch.isfinite(value))
            self.assertTrue(torch.isfinite(z.grad).all())
            if no_a:
                self.assertEqual(float(value.detach()), 0.)
                self.assertEqual(float(z.grad.abs().sum()), 0.)
            if no_v:
                self.assertEqual(float(voice.detach()), 0.)
            if no_o:
                self.assertEqual(float(other.detach()), 0.)
        # Power derivative is finite at w=0: q(0)=0, dq/dw=4 (no sqrt epsilon).
        w = torch.tensor(0., requires_grad=True)
        q = 2*w*(2-w)
        q.backward()
        self.assertEqual(float(q.detach()), 0.)
        self.assertEqual(float(w.grad), 4.)
        # Full anchored loss on actual no-voice, no-other and silent windows.
        for mode in ('no-voice', 'no-other', 'silent'):
            stems = torch.randn(1, 4, 2, 8192)*.02
            stems[:, :, 1] = stems[:, :, 0]  # nonzero centre authority
            if mode == 'no-voice':
                stems[:, 0].zero_()
            elif mode == 'no-other':
                stems[:, 1:].zero_()
            else:
                stems.zero_()
            native = nv.targets(torch, stems)
            z = torch.zeros_like(native[2], requires_grad=True)
            val = tv.objective('transfer', z, native, tv.source_targets(stems, 0, z.shape[1]), 0)
            val.backward()
            self.assertTrue(torch.isfinite(val))
            self.assertTrue(torch.isfinite(z.grad).all())
            if mode == 'silent':
                self.assertEqual(float(val.detach()), 0.)

    def test_native_init_gain_rng_and_frozen_trunk(self):
        with tempfile.TemporaryDirectory(prefix='transfer-test-') as tmp:
            path = INIT
            if path is None:
                net = mn.ConvNetSplit(torch, mn.bin_band(), tail_stride=1)
                path = Path(tmp)/'fixture.pt'
                torch.save(dict(arch='conv2048s', ctx=24, hidden=12, proj=48, tctx=32, dec=32,
                                tail_stride=1, uch=16, uhid=8, state=net.modules.state_dict()), path)
            # Enforce CPU even on the PC; this test does not train.
            with patch.object(torch.cuda, 'is_available', return_value=False):
                _, _, coarse, roles, _ = nv.load(path, False, 8)
                gain0 = torch.rand(2, 4, 1, 1)
                stems = torch.randn(1, len(roles.names), 2, 8192)*.02
                native = nv.targets(torch, stems)
                z0, trunk0 = coarse.logits(native[0])
                _, net, head, _, _ = nv.load(path, True, 8)
                gain1 = torch.rand(2, 4, 1, 1)
                torch.testing.assert_close(gain0, gain1, atol=0, rtol=0)
                z1, trunk1 = head.logits(native[0])
                torch.testing.assert_close(z0, z1, atol=1e-5, rtol=1e-5)
                torch.testing.assert_close(trunk0, trunk1, atol=0, rtol=0)
                control = tv.objective('control', z1, native, None, roles.vocals)
                torch.testing.assert_close(control, nv.objective(torch, z1, native[1], native[2], native[4], roles.vocals), atol=0, rtol=0)
                target = tv.source_targets(stems, roles.vocals, z1.shape[1])
                before = torch.random.get_rng_state().clone()
                value = tv.objective('transfer', z1, native, target, roles.vocals)
                value.backward()
                self.assertTrue(torch.equal(before, torch.random.get_rng_state()))
                self.assertTrue(all(p.grad is None and not p.requires_grad for layer in list(net.modules)[:5] for p in layer.parameters()))
                self.assertIsNotNone(net.vhead.weight.grad)
                self.assertTrue(torch.isfinite(net.vhead.weight.grad).all())
                self.assertGreater(float(net.vhead.weight.grad.abs().sum()), 0.)
                self.assertEqual(head.lanes[[3, 7, 127]].tolist(), [0, 0, 0])
                # The two loss arms instantiate exactly the same native weights/gains.
                _, paired, _, _, _ = nv.load(path, True, 8)
                for key, tensor in net.modules.state_dict().items():
                    torch.testing.assert_close(tensor, paired.modules.state_dict()[key], atol=0, rtol=0)
                torch.testing.assert_close(gain1, torch.rand(2, 4, 1, 1), atol=0, rtol=0)

    def test_c_subsystem_parity(self):
        if not C_REFERENCE:
            self.skipTest('enable --c-reference for compiled scene_engine parity')
        import centre_replay as cr
        with tempfile.TemporaryDirectory(prefix='transfer-reference-') as tmp:
            lib = cr.build(Path(__file__).resolve().parents[2]/'hook/audio', tmp)
            x = torch.randn(1, 2, 8192)*.03
            x[:, 1] = .7*x[:, 0] + .3*x[:, 1]
            X = tv.spectrum(x)[:, :, :8]
            # A decorrelated middle section exercises the 43ms memory as well.
            X[:, 1, 3:6] = -X[:, 0, 3:6]
            z = torch.randn(1, 4, 129)*2
            rows = np.zeros((4, 3, 129), np.float32)
            rows[:, 0] = z.sigmoid()[0].numpy()
            _, wg, _ = cr.run(lib, X[0].permute(1, 0, 2).contiguous().numpy(), rows, gate=False)
            expected_w = tv.authority(X[..., :129])*tv.ema(z.sigmoid())
            np.testing.assert_allclose(wg[:, 0, :129], expected_w[0].numpy(), atol=3e-7, rtol=2e-5)
            np.testing.assert_allclose(wg[:, 1, :129]**2, (2*expected_w*(2-expected_w))[0].numpy(), atol=8e-7, rtol=3e-5)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--init')
    p.add_argument('--c-reference', action='store_true')
    a = p.parse_args()
    INIT, C_REFERENCE = a.init, a.c_reference
    torch.set_num_threads(2)
    unittest.main(argv=[__file__], verbosity=2)
