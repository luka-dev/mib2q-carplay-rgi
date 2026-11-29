#!/usr/bin/env python3
"""Tiny CPU correctness checks for local_vocal.py; no cache, training, or dev data."""
import argparse
import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
import torch
import torch.nn.functional as F

import local_vocal as lv
import mask_net as mn
import native_vocal as nv
import transfer_vocal as tv

INIT = None
START = None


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
        },
    }, warm_path)
    return str(base_path), str(warm_path)


def _load_original_t4(base_path, warm_path, seed=9):
    torch_mod, net, head, roles, device = nv.load(base_path, True, seed)
    warm_ck = torch_mod.load(warm_path, map_location='cpu', weights_only=False)
    net.modules.load_state_dict({k: v.to(device) for k, v in warm_ck['state'].items()}, strict=True)
    net.modules.eval()
    return torch_mod, net, head, roles, device


class LocalTapTests(unittest.TestCase):
    def setUp(self):
        torch.manual_seed(193)

    def test_zero_tap_parity_with_original_t4_and_tap_off_parity(self):
        with tempfile.TemporaryDirectory(prefix='local-test-') as tmp:
            base_path, warm_path = _ensure_paths(tmp)
            with patch.object(torch.cuda, 'is_available', return_value=False):
                _, _, t4_head, roles, _ = _load_original_t4(base_path, warm_path, 9)
                _, net_off, head_off, _, _ = lv.load_warm(base_path, warm_path, False, 9)
                _, net_on, head_on, _, _ = lv.load_warm(base_path, warm_path, True, 9)
                net_off.modules.eval()
                net_on.modules.eval()

                for n_samples in (8192, 16384):
                    stems = torch.randn(1, len(roles.names), 2, n_samples) * 0.03
                    f, _, _, _, _ = nv.targets(torch, stems)
                    z_t4, trunk_t4 = t4_head.logits(f)
                    z_off, trunk_off = head_off.logits(f)
                    z_on, trunk_on = head_on.logits(f)
                    torch.testing.assert_close(z_off, z_t4, atol=0, rtol=0)
                    torch.testing.assert_close(z_on, z_t4, atol=0, rtol=0)
                    torch.testing.assert_close(trunk_off, trunk_t4, atol=0, rtol=0)
                    torch.testing.assert_close(trunk_on, trunk_t4, atol=0, rtol=0)

                # Even with nonzero projection weights, tap-off remains bit-identical to original T4.
                with torch.no_grad():
                    net_off.local_proj.weight.normal_(std=0.25)
                stems = torch.randn(1, len(roles.names), 2, 8192) * 0.03
                f, _, _, _, _ = nv.targets(torch, stems)
                z_t4, _ = t4_head.logits(f)
                z_off_nz, _ = head_off.logits(f)
                torch.testing.assert_close(z_off_nz, z_t4, atol=0, rtol=0)

    def test_even_delta_zero_odd_lanes_crop_support_and_dense_equivalence(self):
        with tempfile.TemporaryDirectory(prefix='local-test-') as tmp:
            base_path, warm_path = _ensure_paths(tmp)
            with patch.object(torch.cuda, 'is_available', return_value=False):
                _, net_off, head_off, roles, _ = lv.load_warm(base_path, warm_path, False, 9)
                _, net_on, head_on, _, _ = lv.load_warm(base_path, warm_path, True, 9)
                net_off.modules.eval()
                net_on.modules.eval()
                with torch.no_grad():
                    w = torch.randn_like(net_on.local_proj.weight) * 0.25
                    net_off.local_proj.weight.copy_(w)
                    net_on.local_proj.weight.copy_(w)

                self.assertEqual(head_on.lanes[[1, 3, 5, 7, 125, 127]].tolist(), [2, 0, 2, 0, 2, 0])
                self.assertEqual(head_on.odd_lanes.tolist(), head_on.lanes[1::2].tolist())

                for n_samples in (8192, 16384):
                    stems = torch.randn(1, len(roles.names), 2, n_samples) * 0.03
                    f, _, _, _, _ = nv.targets(torch, stems)
                    z_off, _ = head_off.logits(f)
                    z_on, _ = head_on.logits(f)
                    self.assertTrue(torch.equal(z_on[..., 0::2], z_off[..., 0::2]))
                    self.assertGreater(float((z_on[..., 1::2] - z_off[..., 1::2]).detach().abs().max()), 1e-4)

                # Explicit crop support test (260 fine bins -> 129 native bins, no zero-pad interior).
                with torch.no_grad():
                    f_std = mn.standardize(torch, f).clamp(-6, 6)
                    B, T = f_std.shape[:2]
                    v_in = f_std.reshape(B * T, mn.N_BINS_FINE, 4).transpose(1, 2)
                    fine_crop = F.conv1d(v_in[:, :, :260], net_on.v1.weight, net_on.v1.bias, stride=2, padding=4)[:, :, :129]
                    fine_full = F.conv1d(v_in, net_on.v1.weight, net_on.v1.bias, stride=2, padding=4)[:, :, :129]
                    # Different input lengths may choose different float32
                    # convolution kernels. Check arithmetic against double,
                    # then prove support by a same-shape perturbation below.
                    fine_reference = F.conv1d(v_in.double(), net_on.v1.weight.double(),
                                              net_on.v1.bias.double(), stride=2, padding=4)[:, :, :129]
                    torch.testing.assert_close(fine_crop.double(), fine_reference, atol=1e-6, rtol=2e-6)
                    torch.testing.assert_close(fine_full.double(), fine_reference, atol=1e-6, rtol=2e-6)

                    v_pert_257 = v_in.clone()
                    v_pert_257[:, :, 257] += 1.5
                    p257 = F.conv1d(v_pert_257[:, :, :260], net_on.v1.weight, net_on.v1.bias, stride=2, padding=4)[:, :, :129]
                    self.assertGreater(float((p257[:, :, 127] - fine_crop[:, :, 127]).abs().max()), 1e-4)

                    v_pert_259 = v_in.clone()
                    v_pert_259[:, :, 259] += 1.5
                    p259 = F.conv1d(v_pert_259[:, :, :260], net_on.v1.weight, net_on.v1.bias, stride=2, padding=4)[:, :, :129]
                    self.assertGreater(float((p259[:, :, 128] - fine_crop[:, :, 128]).abs().max()), 1e-4)
                    torch.testing.assert_close(p259[:, :, :128], fine_crop[:, :, :128], atol=0, rtol=0)

                    v_pert_260 = v_in.clone()
                    v_pert_260[:, :, 260:] += 2.0
                    p260 = F.conv1d(v_pert_260[:, :, :260], net_on.v1.weight, net_on.v1.bias, stride=2, padding=4)[:, :, :129]
                    torch.testing.assert_close(p260, fine_crop, atol=0, rtol=0)
                    full260 = F.conv1d(v_pert_260, net_on.v1.weight, net_on.v1.bias, stride=2, padding=4)[:, :, :129]
                    torch.testing.assert_close(full260, fine_full, atol=0, rtol=0)

                # Independent pre-tanh dense formula verification on odd positions.
                with torch.no_grad():
                    x, tm, _ = net_on.trunk(f_std)
                    hs = torch.cat([x, tm], -1)
                    v_raw = net_on.v1(v_in)[:, :, :mn.N_BINS]
                    v = torch.tanh(v_raw)
                    v = torch.tanh(net_on.v2(v) + v)
                    v = torch.tanh(net_on.v3(v) + v)
                    v = v.transpose(1, 2).reshape(B, T, mn.N_BINS, net_on.uch)
                    vt, _ = net_on.vtime(v.permute(0, 2, 1, 3).reshape(B * mn.N_BINS, T, net_on.uch))
                    vt = vt.reshape(B, mn.N_BINS, T, net_on.uhid).permute(0, 2, 1, 3)
                    h = torch.cat([v, vt], -1) + net_on.skip(hs)
                    src, _ = net_on.fgru(h[:, :, :net_on.FB].reshape(B * T, net_on.FB, -1))
                    src = src.reshape(B, T, net_on.FB, 2 * net_on.fh)
                    pooled = torch.cat([
                        src.reshape(B, T, net_on.FB // net_on.GB, net_on.GB, -1).mean(3).reshape(B, T, -1),
                        h[:, :, net_on.FB:mn.N_BINS - 1].reshape(
                            B, T, (mn.N_BINS - 1 - net_on.FB) // net_on.GB, net_on.GB, -1
                        ).mean(3).reshape(B, T, -1),
                    ], -1)
                    g, _ = net_on.ggru(pooled)
                    voc_in = torch.cat([h[:, :, :net_on.MB], src[:, :, :net_on.MB], g[:, :, None, :].expand(B, T, net_on.MB, net_on.gh)], -1)
                    pre_odd = net_on.voc[0](voc_in)[..., head_on.odd_mapping, :]
                    delta_ref = (torch.tanh(fine_crop[:, :, 1::2]) - torch.tanh(v_raw[:, :, head_on.odd_mapping])).reshape(B, T, net_on.uch, 64).transpose(-1, -2)
                    voc_post = torch.tanh(pre_odd + net_on.local_proj(delta_ref))
                    voc_out = F.linear(voc_post, net_on.voc[2].weight, net_on.voc[2].bias)
                    vh_out = net_on.vhead(h[:, :, :net_on.MB])[..., head_on.odd_mapping, :]
                    odd_idx = torch.arange(64)
                    expected_odd = (vh_out + voc_out)[..., odd_idx, head_on.odd_lanes]
                    torch.testing.assert_close(z_on[..., 1::2], expected_odd, atol=1e-6, rtol=1e-5)

    def test_gradients_finite_diff_frozen_trunk_and_rng(self):
        with tempfile.TemporaryDirectory(prefix='local-test-') as tmp:
            base_path, warm_path = _ensure_paths(tmp)
            with patch.object(torch.cuda, 'is_available', return_value=False):
                _, net_off, head_off, roles, _ = lv.load_warm(base_path, warm_path, False, 9)
                gain_off = torch.empty(2, len(roles.names), 1, 1).uniform_(-6, 6)
                _, net_on, head_on, _, _ = lv.load_warm(base_path, warm_path, True, 9)
                gain_on = torch.empty(2, len(roles.names), 1, 1).uniform_(-6, 6)
                torch.testing.assert_close(gain_off, gain_on, atol=0, rtol=0)

                stems = torch.randn(1, len(roles.names), 2, 8192) * 0.03
                native = nv.targets(torch, stems)
                target = tv.source_targets(stems, roles.vocals, native[0].shape[1])

                # Tap-off: projection grad is None; trunk 0..4 frozen; RNG untouched.
                rng_before = torch.random.get_rng_state().clone()
                z_off, _ = head_off.logits(native[0])
                loss_off = tv.objective('transfer', z_off, native, target, roles.vocals)
                loss_off.backward()
                self.assertTrue(torch.equal(rng_before, torch.random.get_rng_state()))
                self.assertIsNone(net_off.local_proj.weight.grad)
                self.assertTrue(all(p.grad is None and not p.requires_grad for layer in list(net_off.modules)[:5] for p in layer.parameters()))

                # Tap-on at zero-init: projection and v1 gradients are nonzero; trunk 0..4 frozen; RNG untouched.
                rng_before = torch.random.get_rng_state().clone()
                z_on, _ = head_on.logits(native[0])
                loss_on = tv.objective('transfer', z_on, native, target, roles.vocals)
                loss_on.backward()
                self.assertTrue(torch.equal(rng_before, torch.random.get_rng_state()))
                self.assertIsNotNone(net_on.local_proj.weight.grad)
                self.assertGreater(float(net_on.local_proj.weight.grad.abs().sum()), 0.0)
                self.assertIsNotNone(net_on.v1.weight.grad)
                self.assertGreater(float(net_on.v1.weight.grad.abs().sum()), 0.0)
                self.assertTrue(all(p.grad is None and not p.requires_grad for layer in list(net_on.modules)[:5] for p in layer.parameters()))

                # Float64 finite-difference verification on local_proj.weight and v1.weight.
                _, net_fd, head_fd, _, _ = lv.load_warm(base_path, warm_path, True, 9)
                with torch.no_grad():
                    net_fd.local_proj.weight.normal_(std=0.1)
                net_fd.modules.double()
                net_fd.modules.eval()
                head_fd.odd_mapping = head_fd.odd_mapping.long()
                head_fd.odd_lanes = head_fd.odd_lanes.long()
                f64 = native[0][:, :2].double()
                weights = torch.randn(1, 2, lv.NATIVE_BINS, dtype=torch.double)

                net_fd.modules.zero_grad(set_to_none=True)
                z_fd, _ = head_fd.logits(f64)
                (z_fd * weights).sum().backward()
                grad_proj = net_fd.local_proj.weight.grad.detach().clone()
                grad_v1 = net_fd.v1.weight.grad.detach().clone()

                eps = 1e-6
                for idx in ((0, 0), (15, 7), (31, 15)):
                    with torch.no_grad():
                        orig = float(net_fd.local_proj.weight[idx])
                        net_fd.local_proj.weight[idx] = orig + eps
                        lp = float((head_fd.logits(f64)[0] * weights).sum())
                        net_fd.local_proj.weight[idx] = orig - eps
                        lm = float((head_fd.logits(f64)[0] * weights).sum())
                        net_fd.local_proj.weight[idx] = orig
                    fd = (lp - lm) / (2 * eps)
                    self.assertAlmostEqual(fd, float(grad_proj[idx]), delta=1e-7)

                for idx in ((0, 0, 0), (8, 2, 4), (15, 3, 7)):
                    with torch.no_grad():
                        orig = float(net_fd.v1.weight[idx])
                        net_fd.v1.weight[idx] = orig + eps
                        lp = float((head_fd.logits(f64)[0] * weights).sum())
                        net_fd.v1.weight[idx] = orig - eps
                        lm = float((head_fd.logits(f64)[0] * weights).sum())
                        net_fd.v1.weight[idx] = orig
                    fd = (lp - lm) / (2 * eps)
                    self.assertAlmostEqual(fd, float(grad_v1[idx]), delta=1e-7)

    def test_checkpoint_roundtrip_and_rejections(self):
        with tempfile.TemporaryDirectory(prefix='local-test-') as tmp:
            base_path, warm_path = _ensure_paths(tmp)
            tmp_dir = Path(tmp)
            with patch.object(torch.cuda, 'is_available', return_value=False):
                base_ck = torch.load(base_path, map_location='cpu', weights_only=False)
                base_sha = lv.sha(base_path)
                stems = torch.randn(1, 4, 2, 8192) * 0.03
                f, _, _, _, _ = nv.targets(torch, stems)

                for tap_enabled in (False, True):
                    _, net, head, _, _ = lv.load_warm(base_path, warm_path, tap_enabled, 9)
                    if tap_enabled:
                        with torch.no_grad():
                            net.local_proj.weight.normal_(std=0.2)
                    net.modules.eval()
                    expected_z, expected_trunk = head.logits(f)

                    ckpt_path = tmp_dir / f'ckpt_{"on" if tap_enabled else "off"}.pt'
                    payload = {
                        **base_ck,
                        'arch': lv.ARCH,
                        'state': net.modules.state_dict(),
                        'native_grid_manifest': {'native': True, 'init_sha256': base_sha},
                        'local_tap_manifest': lv._build_local_tap_manifest(net, tap_enabled, base_sha, lv.sha(warm_path)),
                    }
                    torch.save(payload, ckpt_path)

                    _, _, reloaded_head, _, _ = lv.load_checkpoint(base_path, str(ckpt_path), seed=9)
                    self.assertEqual(reloaded_head.tap_enabled, tap_enabled)
                    got_z, got_trunk = reloaded_head.logits(f)
                    torch.testing.assert_close(got_z, expected_z, atol=0, rtol=0)
                    torch.testing.assert_close(got_trunk, expected_trunk, atol=0, rtol=0)

                # Reject wrong base_init.
                wrong_base = tmp_dir / 'wrong_base.pt'
                wrong_ck = copy.deepcopy(base_ck)
                wrong_ck['state']['0.bias'] = wrong_ck['state']['0.bias'] + 0.01
                torch.save(wrong_ck, wrong_base)
                with self.assertRaises(ValueError):
                    lv.load_checkpoint(str(wrong_base), str(tmp_dir / 'ckpt_on.pt'))

                # Reject T4 warm checkpoint passed to strict load_checkpoint.
                with self.assertRaises(ValueError):
                    lv.load_checkpoint(base_path, warm_path)

                # Reject missing state key ('14.weight').
                bad_state = torch.load(tmp_dir / 'ckpt_on.pt', map_location='cpu', weights_only=False)
                bad_state['state'].pop('14.weight')
                bad_state_path = tmp_dir / 'missing_proj.pt'
                torch.save(bad_state, bad_state_path)
                with self.assertRaises(RuntimeError):
                    lv.load_checkpoint(base_path, str(bad_state_path))

                # Reject extra unexpected state key.
                extra_state = torch.load(tmp_dir / 'ckpt_on.pt', map_location='cpu', weights_only=False)
                extra_state['state']['99.weight'] = torch.zeros(1)
                extra_state_path = tmp_dir / 'extra_key.pt'
                torch.save(extra_state, extra_state_path)
                with self.assertRaises(RuntimeError):
                    lv.load_checkpoint(base_path, str(extra_state_path))

                # Reject unsupported / missing local_tap_manifest.
                no_manifest = torch.load(tmp_dir / 'ckpt_on.pt', map_location='cpu', weights_only=False)
                no_manifest.pop('local_tap_manifest')
                no_manifest_path = tmp_dir / 'no_manifest.pt'
                torch.save(no_manifest, no_manifest_path)
                with self.assertRaises(ValueError):
                    lv.load_checkpoint(base_path, str(no_manifest_path))

                # Same-shaped weights must not silently select a different
                # declared stride, crop, lane layout or residual operator.
                for field, wrong in [('v1_fine_stride', 3), ('fine_bins_used', 256),
                                     ('native_bins', 127), ('residual_target', 'different'),
                                     ('tap_mode', 'off')]:
                    altered = torch.load(tmp_dir / 'ckpt_on.pt', map_location='cpu', weights_only=False)
                    altered['local_tap_manifest'][field] = wrong
                    altered_path = tmp_dir / (field + '.pt')
                    torch.save(altered, altered_path)
                    with self.assertRaises(ValueError, msg=field):
                        lv.load_checkpoint(base_path, str(altered_path))

                # Reject modified frozen trunk weight.
                bad_trunk = torch.load(tmp_dir / 'ckpt_on.pt', map_location='cpu', weights_only=False)
                bad_trunk['state']['0.bias'] = bad_trunk['state']['0.bias'] + 1.0
                bad_trunk_path = tmp_dir / 'bad_trunk.pt'
                torch.save(bad_trunk, bad_trunk_path)
                with self.assertRaises(ValueError):
                    lv.load_checkpoint(base_path, str(bad_trunk_path))

    def test_unique_hooks_no_output_leak_and_param_counts(self):
        with tempfile.TemporaryDirectory(prefix='local-test-') as tmp:
            base_path, warm_path = _ensure_paths(tmp)
            with patch.object(torch.cuda, 'is_available', return_value=False):
                for tap_enabled in (False, True):
                    _, net, head, roles, _ = lv.load_warm(base_path, warm_path, tap_enabled, 9)
                    self.assertEqual(len(net.vhead._forward_hooks), 1)
                    self.assertEqual(len(net.voc._forward_hooks), 1)
                    self.assertEqual(len(net.v1._forward_hooks), 1)
                    self.assertEqual(len(net.voc[0]._forward_hooks), 1)
                    self.assertIsNone(net.local_proj.bias)
                    self.assertEqual(sum(p.numel() for p in net.local_proj.parameters()), 512)
                    with self.assertRaises(RuntimeError):
                        lv.FineLocalHead(torch, net, tap_enabled)

                    stems = torch.randn(1, len(roles.names), 2, 8192) * 0.03
                    native = nv.targets(torch, stems)
                    target = tv.source_targets(stems, roles.vocals, native[0].shape[1])
                    for _ in range(4):
                        z, _ = head.logits(native[0])
                        self.assertEqual(head.outputs, {})
                        loss = tv.objective('transfer', z, native, target, roles.vocals)
                        net.modules.zero_grad(set_to_none=True)
                        loss.backward()
                        self.assertEqual(len(net.vhead._forward_hooks), 1)
                        self.assertEqual(len(net.voc._forward_hooks), 1)
                        self.assertEqual(len(net.v1._forward_hooks), 1)
                        self.assertEqual(len(net.voc[0]._forward_hooks), 1)

    def test_paired_runner_smoke_manifest_and_checkpoint(self):
        with tempfile.TemporaryDirectory(prefix='local-runner-') as tmp:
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
                for tap in ('off', 'on'):
                    args = argparse.Namespace(
                        init=base_path,
                        start=warm_path,
                        cache=str(cache_dir),
                        tap=tap,
                        out=str(tmp_dir / f'run_{tap}'),
                        steps=1,
                        batch=2,
                        seed=9,
                        lr=2e-4,
                        genres=None,
                        rock_dev=None,
                        skip_eval=True,
                        smoke=False,
                    )
                    lv.train(args)

            m_off = json.loads((tmp_dir / 'run_off' / 'manifest.json').read_text())
            m_on = json.loads((tmp_dir / 'run_on' / 'manifest.json').read_text())
            self.assertEqual(m_off['paired_config_sha256'], m_on['paired_config_sha256'])
            self.assertEqual(m_off['batch_fingerprints'], m_on['batch_fingerprints'])
            self.assertEqual(m_off['init_sha256'], lv.sha(base_path))
            self.assertEqual(m_off['warm_start_sha256'], lv.sha(warm_path))
            self.assertFalse(m_off['local_tap_manifest']['enabled'])
            self.assertTrue(m_on['local_tap_manifest']['enabled'])
            self.assertEqual(m_on['local_tap_manifest']['new_params'], 512)
            self.assertFalse(m_on['local_tap_manifest']['projection_bias'])
            self.assertTrue(m_on['local_tap_manifest']['native_head'])

            ck_off = torch.load(tmp_dir / 'run_off' / 'last.pt', map_location='cpu', weights_only=False)
            ck_on = torch.load(tmp_dir / 'run_on' / 'last.pt', map_location='cpu', weights_only=False)
            self.assertEqual(ck_off['arch'], lv.ARCH)
            self.assertEqual(ck_on['arch'], lv.ARCH)
            self.assertIn('14.weight', ck_off['state'])
            self.assertEqual(float(ck_off['state']['14.weight'].abs().sum()), 0.0)
            self.assertGreater(float(ck_on['state']['14.weight'].abs().sum()), 0.0)

            with patch.object(torch.cuda, 'is_available', return_value=False):
                _, _, head_off, _, _ = lv.load_checkpoint(base_path, str(tmp_dir / 'run_off' / 'last.pt'), seed=9)
                _, _, head_on, _, _ = lv.load_checkpoint(base_path, str(tmp_dir / 'run_on' / 'last.pt'), seed=9)
                self.assertFalse(head_off.tap_enabled)
                self.assertTrue(head_on.tap_enabled)
                stems = torch.randn(1, 4, 2, 8192) * 0.03
                f, _, _, _, _ = nv.targets(torch, stems)
                z_off, _ = head_off.logits(f)
                z_on, _ = head_on.logits(f)
                self.assertEqual(z_off.shape, z_on.shape)
                head_on.tap_enabled = False
                z_on_disabled, _ = head_on.logits(f)
                self.assertTrue(torch.equal(z_on[..., 0::2], z_on_disabled[..., 0::2]))
                self.assertGreater(float((z_on[..., 1::2] - z_on_disabled[..., 1::2]).detach().abs().max()), 1e-6)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--init')
    p.add_argument('--start')
    a = p.parse_args()
    INIT, START = a.init, a.start
    torch.set_num_threads(2)
    unittest.main(argv=[__file__], verbosity=2)
