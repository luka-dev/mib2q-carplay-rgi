#!/usr/bin/env python3
"""Experimental ConvNetSplit(16/8, stride 1) -> SCNSPLT1 and C parity.

splitnet_blob.py to-bin ckpt.pt out.bin [bias [scale]]
splitnet_blob.py parity ckpt.pt [song.wav]
splitnet_blob.py random out.pt [K]

One blob contains frozen net-c weights plus the learned room and tail.
The C bundle delays trunk outputs K controls, keeping all rows at t-K.
"""

import os, struct, subprocess, sys, tempfile
import numpy as np
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent))
import mask_net as mn
from masknet_blob import SHAPES, NAMES

CH, UH, FH, GH, VH, U, FB, MB = 16, 8, 32, 48, 32, 24, 96, 65
MLP = U + 2 * FH + GH + U


def tensors(ck):
    s = ck["state"]
    keys = []

    def conv(n, o, i, k):
        keys.extend([(f"{n}.weight", (o, i, k)), (f"{n}.bias", (o,))])

    def gru(n, i, h, suffix=""):
        keys.extend(
            [
                (f"{n}.weight_ih_l0{suffix}", (3 * h, i)),
                (f"{n}.weight_hh_l0{suffix}", (3 * h, h)),
                (f"{n}.bias_ih_l0{suffix}", (3 * h,)),
                (f"{n}.bias_hh_l0{suffix}", (3 * h,)),
            ]
        )

    conv(5, CH, 4, 8)
    conv(6, CH, CH, 5)
    conv(7, CH, CH, 5)
    gru(8, CH, UH)
    keys.extend(
        [
            ("9.weight", (U, 36)),
            ("9.bias", (U,)),
            ("10.weight", (1, U)),
            ("10.bias", (1,)),
        ]
    )
    gru(11, U, FH)
    gru(11, U, FH, "_reverse")
    gru(12, 6 * 2 * FH + 10 * U, GH)
    keys.extend(
        [
            (
                "13.0.weight",
                (VH, U + 2 * FH + GH + (U if ck.get("decide_late", 0) else 0)),
            ),
            ("13.0.bias", (VH,)),
            ("13.2.weight", (1, VH)),
            ("13.2.bias", (1,)),
        ]
    )
    for k, shape in keys:
        a = s[k].detach().cpu().numpy().astype("<f4")
        assert a.shape == shape, (k, a.shape, shape)
        if k == "13.0.weight" and a.shape[1] < MLP:
            a = np.pad(a, ((0, 0), (0, MLP - a.shape[1])))
        yield a.reshape(-1)


def to_bin(src, dst, bias=0.0, scale=1.0):
    import torch

    ck = torch.load(src, map_location="cpu", weights_only=False)
    assert ck["arch"] == "conv2048s" and ck["names"] == NAMES
    assert ck.get("oracle_manifest", {}).get("arm") != "oracle", (
        "privileged-memory pilot cannot be exported as a normal single net"
    )
    assert (
        ck["ctx"],
        ck["hidden"],
        ck["uch"],
        ck["uhid"],
        ck["tctx"],
        ck["proj"],
        ck["dec"],
        ck["tail_stride"],
    ) == (24, 12, CH, UH, FH, GH, VH, 1)
    K = ck.get("decide_late", 0)
    assert 0 <= K <= 8
    assert np.isfinite([bias, scale]).all() and float(scale) > 0
    # Scale the complete vocal logit, preserving the trunk's four weights.
    for key in ("10.weight", "10.bias", "13.2.weight", "13.2.bias"):
        ck["state"][key] = ck["state"][key] * float(scale)
    ck["state"]["13.2.bias"] += float(scale) * float(bias)
    fs = ck["feat_stats"]
    body = []
    for k, shape in SHAPES:
        a = ck["state"][k].detach().cpu().numpy().astype("<f4")
        assert a.shape == shape
        body.append(a.reshape(-1))
    body.extend(
        [
            np.asarray(fs["mean"], "<f4"),
            np.asarray(fs["std"], "<f4"),
            np.array([0, 0, 0, 1, 0, 0, 0], "<f4"),
        ]
    )
    vals = np.concatenate(body + list(tensors(ck))).astype("<f4")
    assert np.isfinite(vals).all() and np.all(np.array(fs["std"]) > 1e-12)
    trunk = b"SMSKNET1" + struct.pack("<III", 24, 12, 4) + vals[:8131].tobytes()
    # A split checkpoint may not silently replace the frozen rear trunk.
    shipped = ROOT / "models/scene-masknet-c/scene_masknet_c.bin"
    assert trunk == shipped.read_bytes(), "trunk differs from shipped net c"
    raw = (
        b"SCNSPLT1"
        + struct.pack("<7I", CH, UH, FH, GH, VH, 1, K)
        + trunk
        + vals[8131:].tobytes()
    )
    Path(dst).write_bytes(raw)
    return len(raw)


def random_ckpt(dst, K=0):
    import torch

    torch.manual_seed(3)
    net = mn.build_net(
        torch,
        "conv2048s",
        mn.bin_band(),
        ctx=24,
        hidden=12,
        n_out=4,
        uch=CH,
        uhid=UH,
        tctx=FH,
        proj=GH,
        dec=VH,
        tail_stride=1,
        late=int(K),
    )
    from masknet_blob import to_pt

    with tempfile.TemporaryDirectory() as d:
        to_pt(
            ROOT / "models/scene-masknet-c/scene_masknet_c.bin",
            str(Path(d) / "trunk.pt"),
        )
        trunk = torch.load(Path(d) / "trunk.pt", map_location="cpu", weights_only=False)
    net.modules.load_state_dict(trunk["state"], strict=False)
    torch.nn.init.normal_(net.voc[2].weight, std=0.3)
    torch.save(
        dict(
            state=net.modules.state_dict(),
            names=NAMES,
            arch="conv2048s",
            ctx=24,
            hidden=12,
            uch=CH,
            uhid=UH,
            tctx=FH,
            proj=GH,
            dec=VH,
            tail_stride=1,
            decide_late=int(K),
            ctl_stride=1,
            loss="vocsplit",
            feat_stats=trunk["feat_stats"],
        ),
        dst,
    )


def parity(ckpt, wav=None, bias=0.0, scale=1.0):
    import torch

    bias, scale = float(bias), float(scale)
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        exe = d / "split_dump"
        blob = d / "net.bin"
        subprocess.run(
            [
                "cc",
                "-std=gnu99",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-ffp-contract=off",
                "-I" + str(ROOT / "hook/audio"),
                str(HERE / "split_dump.c"),
                str(ROOT / "hook/audio/scene_mask.c"),
                str(ROOT / "hook/audio/scene_voc.c"),
                "-lm",
                "-o",
                str(exe),
            ],
            check=True,
        )
        to_bin(ckpt, blob, bias, scale)
        if wav:
            import soundfile as sf

            x, sr = sf.read(wav, dtype="float32", always_2d=True)
            assert sr == 48000 and x.shape[1] == 2
            x = x[: 48000 * 20].T.copy()
        else:
            x = (np.random.default_rng(1).standard_normal((2, 48000 * 4)) * 0.1).astype(
                "float32"
            )
        x = x[:, : x.shape[1] // 512 * 512]
        x.T.astype("<f4").tofile(d / "in.f32")
        subprocess.run(
            [
                str(exe),
                str(blob),
                str(d / "in.f32"),
                str(d / "rows.f32"),
                str(d / "features.f32"),
            ],
            check=True,
        )
        c = np.fromfile(d / "rows.f32", "<f4").reshape(-1, 6, 257)
        _, net, roles, dev = mn.load_model(ckpt)
        K = torch.load(ckpt, map_location="cpu", weights_only=False).get(
            "decide_late", 0
        )
        with torch.no_grad():
            X = mn.stft_fine(torch, torch.as_tensor(x[None], device=dev))
            f = mn.features(torch, X[:, 0], X[:, 1])[:, 1:]
            z = mn.standardize(torch, f).clamp(-6, 6)
            _, _, lg = net.trunk(z)
            trunk = torch.sigmoid(lg)[0].cpu().numpy()
            vocal = (
                torch.sigmoid(scale * (net._logits(f)[0, K:, :, 0] + bias))
                .cpu()
                .numpy()
            )
            t = trunk[: len(vocal)].copy()
            t[:, :MB, 0] = vocal[:, :MB]
            elig = trunk[: len(vocal), :, 3]
            prot = 1 - elig
            ref = np.concatenate(
                [t.transpose(0, 2, 1), elig[:, None], prot[:, None]], axis=1
            )
        n = min(len(c), len(ref))
        assert n > 8
        err = np.abs(c[:n] - ref[:n])
        print(
            f"{ckpt}: K={K}, rows={n}, vocal max={err[:, 0].max():.3e} mean={err[:, 0].mean():.3e}; frozen rows/elig/prot max={err[:, 1:].max():.3e}"
        )
        # Separate shared-analysis differences from the new inference kernels.
        cf = (
            np.fromfile(d / "features.f32", "<f4")
            .reshape(-1, 4, 1025)
            .transpose(0, 2, 1)
            .copy()
        )
        old_standardize = mn.standardize
        try:
            mn.standardize = lambda torch, f: f
            with torch.no_grad():
                own = (
                    torch.sigmoid(
                        scale
                        * (
                            net._logits(torch.as_tensor(cf[None], device=dev))[
                                0, K:, :MB, 0
                            ]
                            + bias
                        )
                    )
                    .cpu()
                    .numpy()
                )
        finally:
            mn.standardize = old_standardize
        kernel = np.abs(c[:n, 0, :MB] - own[:n])
        print(
            f"  same C features: vocal max={kernel.max():.3e} mean={kernel.mean():.3e}"
        )
        # Trunk preservation is checked bit for bit against the original C runtime
        # in stereo_upmix_test (all K). Its existing FFT/phase error vs torch is
        # reported above, separately from the new learned row's acceptance limit.
        return float(err[:, 0, :MB].max())


if __name__ == "__main__":
    a = sys.argv[1:]
    if a[0] == "to-bin":
        print(to_bin(a[1], a[2], *map(float, a[3:])), "bytes")
    elif a[0] == "random":
        random_ckpt(a[1], *map(int, a[2:]))
    elif a[0] == "parity":
        sys.exit(0 if parity(*a[1:]) < 1e-2 else 1)
    else:
        sys.exit(__doc__)
