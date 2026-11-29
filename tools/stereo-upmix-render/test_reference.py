#!/usr/bin/env python3
"""Small CPU unit tests for reference_vocal.py; no cache training or GPU runs."""
import argparse
import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
import torch

import local_vocal as lv
import mask_net as mn
import native_vocal as nv
import reference_vocal as rv
import transfer_vocal as tv
import vocal_checkpoint as vc

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_INIT = REPO_ROOT / 'build/splitnet/full_k0/selected.pt'
DEFAULT_START = REPO_ROOT / 'build/splitnet/transfer_s10/control/last.pt'
INIT = str(DEFAULT_INIT) if DEFAULT_INIT.exists() else None
START = str(DEFAULT_START) if DEFAULT_START.exists() else None


def _ensure_paths(tmp_dir):
    if INIT is not None and START is not None:
        return INIT, START
    tmp = Path(tmp_dir)
    torch.manual_seed(17)
    net = mn.ConvNetSplit(torch, mn.bin_band(), tail_stride=1)
    base_path = tmp / 'base_c26_fixture.pt'
    base_meta = dict(
        arch='conv2048s', ctx=24, hidden=12, proj=48, tctx=32, dec=32,
        tail_stride=1, uch=16, uhid=8, decide_late=0,
        names=['vocals', 'drum_core', 'bass', 'other'],
        merge=nv.MERGE,
        feat_stats={'mean': [0.0, 0.0, 0.0, 0.0], 'std': [1.0, 1.0, 1.0, 1.0]},
        desc_stats={'mean': [0.0], 'std': [1.0]},
    )
    torch.save({**base_meta, 'state': net.modules.state_dict()}, base_path)

    _, warm_net, _, _, _ = nv.load(str(base_path), True, 8)
    with torch.no_grad():
        for name, param in warm_net.modules.named_parameters():
            if not name.startswith(lv.TRUNK_PREFIXES):
                param.add_(torch.randn_like(param) * 0.05)
    warm_path = tmp / 'warm_t4_fixture.pt'
    torch.save({
        **base_meta,
        'arch': lv.WARM_ARCH,
        'state': warm_net.modules.state_dict(),
        'native_grid_manifest': {
            'native': True,
            'init_sha256': lv.sha(base_path),
            'seed': 8,
            'loss': 'control',
        },
    }, warm_path)
    return str(base_path), str(warm_path)


def _reference_ema(x, attack, release, repeat=2, seed_first=False):
    prev = torch.zeros_like(x[:, 0])
    rows = []
    for h, value in enumerate(x.repeat_interleave(repeat, dim=1).unbind(1)):
        alpha = torch.ones_like(prev) if seed_first and h == 0 else torch.where(value > prev, attack, release)
        prev = prev + alpha * (value - prev)
        rows.append(prev)
    return torch.stack(rows, 1)


class ReferenceVocalTests(unittest.TestCase):
    def setUp(self):
        torch.manual_seed(193)

    def test_operator_formula_against_direct_complex_three_channels_and_sensitivity(self):
        # Coherent mono, asymmetric stereo, and anti-phase vocal fixtures.
        B, H, K = 3, 6, 5
        a = torch.tensor([
            [[0.0, 0.25, 0.6, 0.95, 1.0]] * H,
            [[0.4, 0.8, 0.0, 1.0, 0.3]] * H,
            [[0.9, 0.7, 0.5, 0.2, 1.0]] * H,
        ], dtype=torch.float64)
        s = torch.linspace(0.05, 0.98, B * H * K, dtype=torch.float64).reshape(B, H, K)
        s_ref = torch.linspace(0.92, 0.08, B * H * K, dtype=torch.float64).reshape(B, H, K)
        w = a * s
        w_ref = a * s_ref

        V_L = torch.randn(B, H, K, dtype=torch.complex128)
        V_R = torch.randn(B, H, K, dtype=torch.complex128)
        # Example 0: coherent mono
        V_R[0] = V_L[0]
        # Example 1: asymmetric panned + phase-shifted
        V_R[1] = 0.35 * torch.exp(torch.tensor(0.7j, dtype=torch.complex128)) * V_L[1]
        # Example 2: anti-phase vocal (Mv == 0)
        V_R[2] = -V_L[2]

        Mv = 0.5 * (V_L + V_R)
        pv = Mv.abs().square()
        self.assertEqual(float(pv[2].abs().max()), 0.0)

        def front_operator(weight):
            g = torch.sqrt(2 * weight * (2 - weight))
            return torch.stack([V_L - weight * Mv, V_R - weight * Mv, g * Mv], dim=-1)

        direct_bin_norm = (front_operator(w) - front_operator(w_ref)).abs().square().sum(-1)
        D_fact = rv.factorized_operator_distance(s, s_ref, a)
        torch.testing.assert_close(pv * D_fact, direct_bin_norm, atol=1e-13, rtol=1e-12)

        # Positive-authority equivalence with direct unfactorized formula.
        pos = a > 0
        g_w = torch.sqrt(2 * w[pos] * (2 - w[pos]))
        g_ref = torch.sqrt(2 * w_ref[pos] * (2 - w_ref[pos]))
        D_direct_pos = 2 * (w[pos] - w_ref[pos]).square() + (g_w - g_ref).square()
        torch.testing.assert_close(D_fact[pos], D_direct_pos, atol=1e-13, rtol=1e-12)

        # Normalized Lref equivalence on complex fixtures (including anti-phase pv==0 example 2).
        expected_lref = (
            direct_bin_norm.sum((1, 2)) / (2 * pv.sum((1, 2))).clamp_min(1e-12)
        ).mean()
        actual_lref = ((pv * D_fact).sum((1, 2)) / (2 * pv.sum((1, 2))).clamp_min(1e-12)).mean()
        torch.testing.assert_close(actual_lref, expected_lref, atol=1e-14, rtol=1e-13)

        # Verify q(w) strict monotonicity on [0, 1] and sensitivity distinction near w=1.
        grid = torch.linspace(0.0, 1.0, 1001, dtype=torch.float64)
        q_grid = 2 * grid * (2 - grid)
        self.assertTrue((q_grid[1:] > q_grid[:-1]).all())
        dw = 1e-2
        w1 = torch.tensor(1.0, dtype=torch.float64)
        w0 = torch.tensor(1.0 - dw, dtype=torch.float64)
        q_err = (2 * w1 * (2 - w1) - 2 * w0 * (2 - w0)).square()
        d_full = rv.factorized_operator_distance(w1[None], w0[None], torch.ones(1, dtype=torch.float64))[0]
        self.assertLess(float(q_err), 1e-7)        # O(dw^4) = 1e-8
        self.assertGreater(float(d_full), 2 * dw * dw)  # retains 2*(dw)^2 quadratic term

    def test_teacher_equals_student_zero_loss_grad_and_analytic_derivative(self):
        B, T, K = 2, 4, 5
        z_teacher = torch.randn(B, T, K, dtype=torch.float64)
        z = z_teacher.detach().clone().requires_grad_(True)
        a = torch.rand(B, 2 * T, K, dtype=torch.float64) * 0.9 + 0.1
        pv = torch.rand(B, 2 * T, K, dtype=torch.float64) + 0.1
        po = torch.rand(B, 2 * T, K, dtype=torch.float64) + 0.1
        irm = torch.rand(B, T, K, 4, dtype=torch.float64)
        irm = irm / irm.sum(-1, keepdim=True)
        weight = torch.ones(B, T, K, dtype=torch.float64)
        ctr = torch.ones(B, T, K, dtype=torch.bool)
        native = (None, irm, weight, None, ctr)

        comp = rv.compute_components(z, z_teacher, native, (a, pv, po), 0)
        self.assertEqual(float(comp['lref'].detach()), 0.0)
        comp['lref'].backward()
        self.assertEqual(float(z.grad.abs().max()), 0.0)

        # Total reference loss preserves other + 0.05 BCE anchor even when z == z_teacher.
        z.grad = None
        total = rv.objective('reference', z, z_teacher, native, (a, pv, po), 0)
        expected_anchor = comp['other'].detach() + 0.05 * comp['bce'].detach()
        torch.testing.assert_close(total.detach(), expected_anchor, atol=1e-15, rtol=1e-14)
        total.backward()
        self.assertGreater(float(z.grad.abs().max()), 0.0)

        # Perturb student logits in both directions and verify analytic d[pv D]/dw.
        for sign in (-1.0, 1.0):
            z_pert = (z_teacher + sign * 0.25).requires_grad_(True)
            s_pert = tv.ema(z_pert.sigmoid())
            s_ref = tv.ema(z_teacher.sigmoid()).detach()
            s_pert.retain_grad()
            D = rv.factorized_operator_distance(s_pert, s_ref, a)
            loss_num = (pv * D).sum()
            loss_num.backward()

            with torch.no_grad():
                w = a * s_pert
                w_ref = a * s_ref
                g = torch.sqrt(2 * w * (2 - w))
                g_ref = torch.sqrt(2 * w_ref * (2 - w_ref))
                dL_dw = pv * (4 * (w - w_ref) + 4 * (1 - w) * (g - g_ref) / g)
                expected_ds = a * dL_dw
            torch.testing.assert_close(s_pert.grad, expected_ds, atol=1e-11, rtol=1e-11)

    def test_degenerate_a0_pv0_po0_silence_and_floor_counts(self):
        for no_a, no_pv, no_po in [
            (True, False, False),
            (False, True, False),
            (False, False, True),
            (True, True, True),
        ]:
            z = torch.randn(2, 3, 5, requires_grad=True)
            z_ref = torch.randn(2, 3, 5)
            a = torch.zeros(2, 6, 5) if no_a else torch.rand(2, 6, 5) * 0.9 + 0.1
            pv = torch.zeros(2, 6, 5) if no_pv else torch.rand(2, 6, 5) + 0.1
            po = torch.zeros(2, 6, 5) if no_po else torch.rand(2, 6, 5) + 0.1
            irm = torch.full((2, 3, 5, 4), 0.25)
            weight = torch.ones(2, 3, 5)
            ctr = torch.ones(2, 3, 5, dtype=torch.bool)
            comp = rv.compute_components(z, z_ref, (None, irm, weight, None, ctr), (a, pv, po), 0)
            loss = comp['lref'] + comp['other'] + 0.05 * comp['bce']
            loss.backward()
            self.assertTrue(torch.isfinite(loss))
            self.assertTrue(torch.isfinite(z.grad).all())
            if no_a:
                self.assertEqual(float(comp['lref'].detach()), 0.0)
                self.assertEqual(float(comp['other'].detach()), 0.0)
                self.assertEqual(comp['counts']['a_zero_examples'], 2)
                self.assertEqual(comp['counts']['a_zero_fraction'], 1.0)
                self.assertEqual(comp['counts']['voice_max_den_floor_examples'], 2)
                self.assertEqual(comp['counts']['other_den_floor_examples'], 2)
                # Verify zero gradient from lref alone when a == 0 everywhere.
                z_only = torch.randn(2, 3, 5, requires_grad=True)
                comp_only = rv.compute_components(z_only, z_ref, (None, irm, weight, None, ctr), (a, pv, po), 0)
                comp_only['lref'].backward()
                self.assertEqual(float(z_only.grad.abs().sum()), 0.0)
            if no_pv:
                self.assertEqual(float(comp['lref'].detach()), 0.0)
                self.assertEqual(comp['counts']['lref_den_floor_examples'], 2)
                self.assertEqual(comp['counts']['pv_zero_examples'], 2)
            if no_po:
                self.assertEqual(float(comp['other'].detach()), 0.0)
                self.assertEqual(comp['counts']['other_den_floor_examples'], 2)
                self.assertEqual(comp['counts']['po_zero_examples'], 2)

        # Real STFT/authority/native targets on silence, no-voice, and no-other windows.
        for mode in ('no-voice', 'no-other', 'silent'):
            stems = torch.randn(1, 4, 2, 8192) * 0.02
            stems[:, :, 1] = stems[:, :, 0]
            if mode == 'no-voice':
                stems[:, 0].zero_()
            elif mode == 'no-other':
                stems[:, 1:].zero_()
            else:
                stems.zero_()
            native = nv.targets(torch, stems)
            target = tv.source_targets(stems, 0, native[0].shape[1])
            z = torch.zeros_like(native[2], requires_grad=True)
            z_ref = torch.zeros_like(native[2])
            val = rv.objective('reference', z, z_ref, native, target, 0)
            val.backward()
            self.assertTrue(torch.isfinite(val))
            self.assertTrue(torch.isfinite(z.grad).all())
            if mode == 'silent':
                self.assertEqual(float(val.detach()), 0.0)

    def test_exact_underflow_raises_no_silent_clamp(self):
        # Float32: sigmoid(-89.0) == 0.0 -> s == 0.0; sigmoid(-88.0) > 0 (subnormal)
        self.assertEqual(float(torch.tensor(-89.0, dtype=torch.float32).sigmoid()), 0.0)
        self.assertGreater(float(torch.tensor(-88.0, dtype=torch.float32).sigmoid()), 0.0)
        self.assertEqual(float(torch.tensor(-750.0, dtype=torch.float64).sigmoid()), 0.0)

        a32 = torch.ones(1, 4, 2, dtype=torch.float32) * 0.5
        s_ok = tv.ema(torch.full((1, 2, 2), -50.0, dtype=torch.float32).sigmoid())
        s_ref_ok = tv.ema(torch.zeros((1, 2, 2), dtype=torch.float32).sigmoid())
        d_ok = rv.factorized_operator_distance(s_ok, s_ref_ok, a32)
        self.assertTrue(torch.isfinite(d_ok).all())

        # Student float32 underflow on positive authority must raise FloatingPointError.
        s_under = tv.ema(torch.full((1, 2, 2), -89.0, dtype=torch.float32).sigmoid())
        with self.assertRaises(FloatingPointError):
            rv.factorized_operator_distance(s_under, s_ref_ok, a32)

        # Teacher float32 underflow on positive authority must raise FloatingPointError.
        with self.assertRaises(FloatingPointError):
            rv.factorized_operator_distance(s_ref_ok, s_under, a32)

        # Float64 underflow on positive authority must raise FloatingPointError.
        a64 = torch.ones(1, 4, 2, dtype=torch.float64) * 0.5
        s64_under = tv.ema(torch.full((1, 2, 2), -750.0, dtype=torch.float64).sigmoid())
        s64_ok = tv.ema(torch.zeros((1, 2, 2), dtype=torch.float64).sigmoid())
        with self.assertRaises(FloatingPointError):
            rv.factorized_operator_distance(s64_under, s64_ok, a64)

        # a == 0 with s == s_ref == 0: all inactive -> exact zero loss and non-None zero grad.
        s_all_zero = torch.zeros(1, 4, 2, dtype=torch.float32, requires_grad=True)
        sr_all_zero = torch.zeros(1, 4, 2, dtype=torch.float32)
        d_zero = rv.factorized_operator_distance(s_all_zero, sr_all_zero, torch.zeros_like(a32))
        self.assertEqual(float(d_zero.abs().max().detach()), 0.0)
        d_zero.sum().backward()
        self.assertIsNotNone(s_all_zero.grad)
        self.assertEqual(float(s_all_zero.grad.abs().max()), 0.0)
        self.assertTrue(torch.isfinite(s_all_zero.grad).all())

        # Mixed a == 0 (with s == s_ref == 0) and a > 0 (with positive s, s_ref): exact zero on a==0, finite positive grad on a>0.
        s_mix = torch.tensor([[[0.0, 0.4], [0.0, 0.6]]], dtype=torch.float64, requires_grad=True)
        sr_mix = torch.tensor([[[0.0, 0.2], [0.0, 0.3]]], dtype=torch.float64)
        a_mix = torch.tensor([[[0.0, 0.8], [0.0, 0.5]]], dtype=torch.float64)
        d_mix = rv.factorized_operator_distance(s_mix, sr_mix, a_mix)
        self.assertEqual(float(d_mix[0, 0, 0].detach()), 0.0)
        self.assertEqual(float(d_mix[0, 1, 0].detach()), 0.0)
        d_mix.sum().backward()
        self.assertTrue(torch.isfinite(s_mix.grad).all())
        self.assertEqual(float(s_mix.grad[0, 0, 0]), 0.0)
        self.assertEqual(float(s_mix.grad[0, 1, 0]), 0.0)
        self.assertGreater(float(s_mix.grad[0, 0, 1].abs()), 0.0)
        self.assertGreater(float(s_mix.grad[0, 1, 1].abs()), 0.0)

    def test_float64_gradcheck_ema_regimes_ties_and_f32_precision(self):
        # Smooth attack/release, low positive posteriors, near w=1, and mixed a=0/a>0.
        regimes = {
            'smooth_attack_release': (
                torch.tensor([[[-1.5, 0.2], [2.5, -2.0], [-0.8, 1.8], [3.0, -3.5]]], dtype=torch.double),
                torch.tensor([[[0.0, 0.8], [0.5, 1.0], [0.9, 0.0], [0.4, 0.7],
                               [1.0, 0.3], [0.2, 0.9], [0.0, 0.6], [0.8, 1.0]]], dtype=torch.double),
            ),
            'low_positive': (
                torch.tensor([[[-8.0, -9.0], [-6.5, -10.0], [-7.0, -5.5]]], dtype=torch.double),
                torch.full((1, 6, 2), 0.7, dtype=torch.double),
            ),
            'near_one': (
                torch.tensor([[[5.0, 6.0], [7.0, 4.5], [4.0, 7.5]]], dtype=torch.double),
                torch.ones((1, 6, 2), dtype=torch.double),
            ),
        }
        f32_report = {}
        for name, (z_init, a64) in regimes.items():
            z_ref64 = z_init + torch.linspace(-0.6, 0.6, z_init.numel(), dtype=torch.double).reshape_as(z_init)
            pv64 = torch.linspace(0.2, 1.5, a64.numel(), dtype=torch.double).reshape_as(a64)

            def fn(z):
                s = tv.ema(z.sigmoid())
                s_ref = tv.ema(z_ref64.sigmoid()).detach()
                D = rv.factorized_operator_distance(s, s_ref, a64)
                return ((pv64 * D).sum((1, 2)) / (2 * pv64.sum((1, 2))).clamp_min(1e-12)).mean()

            z64 = z_init.clone().requires_grad_(True)
            self.assertTrue(torch.autograd.gradcheck(fn, (z64,), eps=1e-6, atol=1e-7, rtol=1e-5), msg=name)

            # Verify float32 C EMA backward vs float64 within precision-derived tolerance.
            z64_g = z_init.clone().requires_grad_(True)
            fn(z64_g).backward()
            z32 = z_init.float().requires_grad_(True)
            s32 = tv.ema(z32.sigmoid())
            s_ref32 = tv.ema(z_ref64.float().sigmoid()).detach()
            D32 = rv.factorized_operator_distance(s32, s_ref32, a64.float())
            pv32 = pv64.float()
            ((pv32 * D32).sum((1, 2)) / (2 * pv32.sum((1, 2))).clamp_min(1e-12)).mean().backward()

            abs_err = float((z32.grad.double() - z64_g.grad).abs().max())
            rel_err = float(((z32.grad.double() - z64_g.grad).abs() / z64_g.grad.abs().clamp_min(1e-12)).max())
            f32_report[name] = {'max_abs': abs_err, 'max_rel': rel_err}
            # Precision-derived tolerances: float32 machine eps (~1.2e-7) amplified by ~1/(1-p) near w=1.
            self.assertLess(abs_err, 5e-7, msg=f'{name} abs_err={abs_err}')
            self.assertLess(rel_err, 2e-3, msg=f'{name} rel_err={rel_err}')

        # Verify first-frame and repeated-hop timing gradients reach earlier controls.
        z_seq = torch.tensor([[[-2.0], [1.5], [-1.0]]], dtype=torch.double, requires_grad=True)
        s_seq = tv.ema(z_seq.sigmoid())
        # Target only the final hop h=5 -> depends on control 0 through EMA carry.
        mask_last = torch.zeros_like(s_seq)
        mask_last[:, -1] = 1.0
        D_seq = rv.factorized_operator_distance(s_seq, torch.full_like(s_seq, 0.2), torch.ones_like(s_seq))
        (mask_last * D_seq).sum().backward()
        self.assertGreater(float(z_seq.grad[0, 0, 0].abs()), 0.0)

        # Tie / one-sided branch test: at value == prev, transfer_ema.c takes release branch.
        alpha_att = float(tv.library().transfer_alpha(30.))
        alpha_rel = float(tv.library().transfer_alpha(300.))
        p0 = 0.6
        p1 = alpha_att * p0  # exact tie at h=1 when repeat=1
        x_tie = torch.tensor([[[p0], [p1]]], dtype=torch.double, requires_grad=True)
        y_tie = tv.ema(x_tie, repeat=1)
        y_tie[:, 1].sum().backward()
        self.assertAlmostEqual(float(x_tie.grad[0, 1, 0]), alpha_rel, places=12)

        # Compare left vs right finite-difference around the tie.
        eps = 1e-7
        with torch.no_grad():
            y_left = float(tv.ema(torch.tensor([[[p0], [p1 - eps]]], dtype=torch.double), repeat=1)[0, 1, 0])
            y_mid = float(tv.ema(torch.tensor([[[p0], [p1]]], dtype=torch.double), repeat=1)[0, 1, 0])
            y_right = float(tv.ema(torch.tensor([[[p0], [p1 + eps]]], dtype=torch.double), repeat=1)[0, 1, 0])
        self.assertAlmostEqual((y_mid - y_left) / eps, alpha_rel, places=7)
        self.assertAlmostEqual((y_right - y_mid) / eps, alpha_att, places=7)

    def test_real_checkpoints_immutability_rejections_rear_and_strict_roundtrip(self):
        with tempfile.TemporaryDirectory(prefix='ref-ckpt-') as tmp:
            base_path, warm_path = _ensure_paths(tmp)
            tmp_dir = Path(tmp)
            with patch.object(torch.cuda, 'is_available', return_value=False):
                torch_mod, net, head, roles, device, t_net, t_head, info = rv.load_student_and_teacher(
                    base_path, warm_path, warm_path, seed=9
                )
                self.assertFalse(head.tap_enabled)
                self.assertEqual(float(net.local_proj.weight.detach().abs().sum()), 0.0)
                self.assertTrue(all(not p.requires_grad for p in t_net.parameters()))
                self.assertTrue(all(not p.requires_grad for layer in list(net.modules)[:5] for p in layer.parameters()))

                # Initial student logits, teacher logits, and frozen rear outputs match within float32 1-2 ULP.
                stems = torch.randn(1, len(roles.names), 2, 8192) * 0.03
                native = nv.targets(torch_mod, stems)
                z_student, trunk_student = head.logits(native[0])
                z_teacher, trunk_teacher = t_head.logits(native[0])
                torch.testing.assert_close(z_student, z_teacher, atol=1e-6, rtol=1e-6)
                torch.testing.assert_close(trunk_student, trunk_teacher, atol=0, rtol=0)

                _, base_net, base_roles, _ = mn.load_model(base_path)
                self.assertEqual(list(base_roles.names), list(roles.names))
                with torch_mod.no_grad():
                    _, _, base_trunk = base_net.trunk(mn.standardize(torch_mod, native[0]).clamp(-6, 6))
                base_trunk_native = base_trunk[..., head.mapping, :]
                torch.testing.assert_close(trunk_student[..., 1:], base_trunk_native[..., 1:], atol=0, rtol=0)

                # Strict roundtrip with local_vocal.load_checkpoint and vocal_checkpoint.load.
                base_ck = torch_mod.load(base_path, map_location='cpu', weights_only=False)
                base_sha = lv.sha(base_path)
                ckpt_path = tmp_dir / 'student_off.pt'
                torch_mod.save({
                    **base_ck,
                    'arch': lv.ARCH,
                    'state': net.modules.state_dict(),
                    'native_grid_manifest': {'native': True, 'init_sha256': base_sha},
                    'local_tap_manifest': lv._build_local_tap_manifest(net, False, base_sha, lv.sha(warm_path)),
                }, ckpt_path)
                _, _, r_head, _, _ = lv.load_checkpoint(base_path, str(ckpt_path), seed=9)
                _, _, v_head, _, _ = vc.load(base_path, str(ckpt_path), seed=9)
                z_reloaded, tr_reloaded = r_head.logits(native[0])
                z_vc, tr_vc = v_head.logits(native[0])
                torch.testing.assert_close(z_reloaded, z_student, atol=0, rtol=0)
                torch.testing.assert_close(tr_reloaded, trunk_student, atol=0, rtol=0)
                torch.testing.assert_close(z_vc, z_student, atol=0, rtol=0)
                torch.testing.assert_close(tr_vc, trunk_student, atol=0, rtol=0)

                # Reject non-BCE transfer teacher, mismatched teacher != start, bad trunk, bad feat_stats.
                bad_teacher = tmp_dir / 'transfer_teacher.pt'
                wck = torch_mod.load(warm_path, map_location='cpu', weights_only=False)
                bad_t = copy.deepcopy(wck)
                bad_t['native_grid_manifest']['loss'] = 'transfer'
                torch_mod.save(bad_t, bad_teacher)
                with self.assertRaises(ValueError):
                    rv.load_student_and_teacher(base_path, warm_path, str(bad_teacher), seed=9)
                with self.assertRaises(ValueError):
                    rv.load_student_and_teacher(base_path, str(bad_teacher), str(bad_teacher), seed=9)

                bad_trunk = copy.deepcopy(wck)
                bad_trunk['state']['0.bias'] = bad_trunk['state']['0.bias'] + 0.1
                bad_trunk_path = tmp_dir / 'bad_trunk.pt'
                torch_mod.save(bad_trunk, bad_trunk_path)
                with self.assertRaises(ValueError):
                    rv.load_student_and_teacher(base_path, str(bad_trunk_path), str(bad_trunk_path), seed=9)

                bad_stats = copy.deepcopy(wck)
                bad_stats['feat_stats']['mean'][0] += 1.0
                bad_stats_path = tmp_dir / 'bad_stats.pt'
                torch_mod.save(bad_stats, bad_stats_path)
                with self.assertRaises(ValueError):
                    rv.load_student_and_teacher(base_path, str(bad_stats_path), str(bad_stats_path), seed=9)

                bad_roles = copy.deepcopy(wck)
                bad_roles['names'] = ['other', 'drum_core', 'bass', 'vocals']
                bad_roles_path = tmp_dir / 'bad_roles.pt'
                torch_mod.save(bad_roles, bad_roles_path)
                with self.assertRaises(ValueError):
                    rv.load_student_and_teacher(base_path, str(bad_roles_path), str(bad_roles_path), seed=9)

    def test_paired_two_step_synthetic_runner_and_invariants(self):
        with tempfile.TemporaryDirectory(prefix='ref-runner-') as tmp:
            tmp_dir = Path(tmp)
            base_path, warm_path = _ensure_paths(tmp)
            cache_dir = tmp_dir / 'cache'
            cache_dir.mkdir()
            n_samp = 6 * mn.SR + 1000
            rng = np.random.default_rng(123)
            for name in ('musdb_smoke', 'egdb_smoke'):
                arr = (rng.standard_normal((len(mn.GROUPS), 2, n_samp)) * 2000).clip(-32000, 32000).astype(np.int16)
                np.save(cache_dir / f'{name}.npy', arr)
            (cache_dir / 'split.json').write_text(json.dumps({'split': {'musdb_smoke': 'train', 'egdb_smoke': 'train'}}))

            with patch.object(torch.cuda, 'is_available', return_value=False):
                for loss_mode in ('control', 'reference'):
                    args = argparse.Namespace(
                        loss=loss_mode,
                        init=base_path,
                        start=warm_path,
                        teacher=warm_path,
                        cache=str(cache_dir),
                        out=str(tmp_dir / f'run_{loss_mode}'),
                        steps=2,
                        batch=2,
                        seed=9,
                        lr=2e-4,
                        genres=None,
                        rock_dev=None,
                        skip_eval=True,
                        smoke=False,
                    )
                    rv.train(args)

                # Verify grad-norm sampling leaves updated parameters bit-identical.
                args_nosample = argparse.Namespace(
                    loss='reference',
                    init=base_path,
                    start=warm_path,
                    teacher=warm_path,
                    cache=str(cache_dir),
                    out=str(tmp_dir / 'run_reference_nosample'),
                    steps=2,
                    batch=2,
                    seed=9,
                    lr=2e-4,
                    genres=None,
                    rock_dev=None,
                    skip_eval=True,
                    smoke=False,
                )
                rv.train(args_nosample, sample_grad_norms=False)

            m_ctl = json.loads((tmp_dir / 'run_control' / 'manifest.json').read_text())
            m_ref = json.loads((tmp_dir / 'run_reference' / 'manifest.json').read_text())
            self.assertEqual(m_ctl['paired_config_sha256'], m_ref['paired_config_sha256'])
            self.assertEqual(m_ctl['batch_fingerprints'], m_ref['batch_fingerprints'])
            self.assertEqual([s for s, _ in m_ref['batch_fingerprints']], [1, 2])
            self.assertEqual(m_ref['readout'], {'scale': 1.0, 'bias': 0.0, 'posthoc_calibration': False})
            self.assertEqual(m_ref['teacher_state_sha256'], m_ref['teacher_state_after_sha256'])
            self.assertEqual(m_ref['trunk_state_sha256'], m_ref['trunk_state_after_sha256'])
            self.assertEqual(m_ctl['teacher_state_sha256'], m_ref['teacher_state_sha256'])
            self.assertEqual(m_ctl['trunk_state_sha256'], m_ref['trunk_state_sha256'])
            self.assertLessEqual(m_ref['baselines']['step1_pre_update']['lref'], 1e-12)
            self.assertLessEqual(m_ref['baselines']['step1_pre_update']['grad_norm_primary'], 1e-10)
            self.assertGreater(m_ref['baselines']['step1_pre_update']['grad_norm_other'], 0.0)
            self.assertGreater(m_ref['baselines']['step1_pre_update']['grad_norm_bce_weighted'], 0.0)
            self.assertLessEqual(m_ctl['baselines']['step1_pre_update']['lref'], 1e-12)
            self.assertEqual(m_ref['floor_and_zero_totals']['total_examples'], 4)

            ck_ctl = torch.load(tmp_dir / 'run_control' / 'last.pt', map_location='cpu', weights_only=False)
            ck_ref = torch.load(tmp_dir / 'run_reference' / 'last.pt', map_location='cpu', weights_only=False)
            ck_nosample = torch.load(tmp_dir / 'run_reference_nosample' / 'last.pt', map_location='cpu', weights_only=False)
            self.assertEqual(ck_ctl['arch'], lv.ARCH)
            self.assertEqual(ck_ref['arch'], lv.ARCH)
            self.assertFalse(ck_ref['local_tap_manifest']['enabled'])
            self.assertEqual(float(ck_ctl['state']['14.weight'].abs().sum()), 0.0)
            self.assertEqual(float(ck_ref['state']['14.weight'].abs().sum()), 0.0)
            self.assertNotIn('teacher_state', ck_ref)

            # Bit-identical parameters with vs without sampled grad norms.
            for k in ck_ref['state']:
                torch.testing.assert_close(ck_ref['state'][k], ck_nosample['state'][k], atol=0, rtol=0)

            # Strict loading via local_vocal.load_checkpoint and frozen rear verification.
            with patch.object(torch.cuda, 'is_available', return_value=False):
                _, _, h_init, roles, _ = lv.load_warm(base_path, warm_path, tap_enabled=False, seed=9)
                _, _, h_ctl, _, _ = lv.load_checkpoint(base_path, str(tmp_dir / 'run_control' / 'last.pt'), seed=9)
                _, _, h_ref, _, _ = lv.load_checkpoint(base_path, str(tmp_dir / 'run_reference' / 'last.pt'), seed=9)
                _, _, h_vc, _, _ = vc.load(base_path, str(tmp_dir / 'run_reference' / 'last.pt'), seed=9)
                self.assertFalse(h_ctl.tap_enabled)
                self.assertFalse(h_ref.tap_enabled)
                stems = torch.randn(1, len(roles.names), 2, 8192) * 0.03
                f = nv.targets(torch, stems)[0]
                _, tr_init = h_init.logits(f)
                _, tr_ctl = h_ctl.logits(f)
                z_ref, tr_ref = h_ref.logits(f)
                z_vc, tr_vc = h_vc.logits(f)
                torch.testing.assert_close(tr_ctl[..., 1:], tr_init[..., 1:], atol=0, rtol=0)
                torch.testing.assert_close(tr_ref[..., 1:], tr_init[..., 1:], atol=0, rtol=0)
                torch.testing.assert_close(z_vc, z_ref, atol=0, rtol=0)
                torch.testing.assert_close(tr_vc, tr_ref, atol=0, rtol=0)

    def test_2000_step_fingerprint_schedule_predicate(self):
        steps = 2000
        sampled = [s for s in range(1, steps + 1) if s <= 2 or s % 500 == 0 or s == steps]
        self.assertEqual(sampled, [1, 2, 500, 1000, 1500, 2000])
        self.assertEqual(len(sampled), 6)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--init')
    p.add_argument('--start')
    a = p.parse_args()
    if a.init:
        INIT = a.init
    if a.start:
        START = a.start
    torch.set_num_threads(2)
    unittest.main(argv=[__file__], verbosity=2)
