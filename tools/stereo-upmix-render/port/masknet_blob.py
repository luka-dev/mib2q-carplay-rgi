#!/usr/bin/env python3
"""masknet_blob.py — the shipped SMSKNET1 blob <-> a mask_net.py conv2048 checkpoint, so the net in
the car can be fine-tuned (`mask_net.py train --arch conv2048 --ctx 24 --hidden 12 --init X.pt`) and
the result put back with no change to the C runtime.  Layout: export_masknet_weights.py.

  masknet_blob.py to-pt  scene_masknet_c.bin shipped.pt
  masknet_blob.py to-bin runs/x/mask_net.pt  new.bin
  masknet_blob.py selftest scene_masknet_c.bin        # bin -> pt -> bin must be byte-identical
"""
import struct, sys, tempfile, os
import numpy as np

CH, HID, OUT, FEAT, K1, K2 = 24, 12, 4, 4, 8, 5
MAGIC = b"SMSKNET1"
NAMES = ["vocals", "drum_core", "bass", "other"]
SHAPES = [("0.weight", (CH, FEAT, K1)), ("0.bias", (CH,)), ("1.weight", (CH, CH, K2)), ("1.bias", (CH,)),
          ("2.weight", (CH, CH, K2)), ("2.bias", (CH,)), ("3.weight_ih_l0", (3 * HID, CH)),
          ("3.weight_hh_l0", (3 * HID, HID)), ("3.bias_ih_l0", (3 * HID,)), ("3.bias_hh_l0", (3 * HID,)),
          ("4.weight", (OUT, CH + HID)), ("4.bias", (OUT,))]
TAIL = FEAT + FEAT + OUT + 3          # feat_mean, feat_std, elig_w, has_calib/calib_a/calib_b


def to_pt(src, dst):
    import torch
    raw = open(src, "rb").read()
    assert raw[:8] == MAGIC and struct.unpack("<III", raw[8:20]) == (CH, HID, OUT), "not a 24/12/4 SMSKNET1 blob"
    v = np.frombuffer(raw[20:], "<f4")
    assert v.size == sum(int(np.prod(s)) for _, s in SHAPES) + TAIL, v.size
    state, o = {}, 0
    for k, s in SHAPES:
        n = int(np.prod(s)); state[k] = torch.tensor(v[o:o + n].reshape(s).copy()); o += n
    mean, std, elig, cal = v[o:o + 4], v[o + 4:o + 8], v[o + 8:o + 12], v[o + 12:o + 15]
    assert list(elig) == [0, 0, 0, 1] and cal[0] == 0, "expected other-only eligibility and no calibration"
    torch.save({"state": state, "names": NAMES, "arch": "conv2048", "ctx": CH, "proj": 8, "hidden": HID, "neigh": 0,
                "feat_stats": {"mean": [float(x) for x in mean], "std": [float(x) for x in std]}, "loss": "own"}, dst)


def to_bin(src, dst):
    import torch
    ck = torch.load(src, map_location="cpu")
    assert ck["arch"] == "conv2048" and ck["names"] == NAMES and ck.get("loss", "own") not in ("softmax", "softmax_ramp")
    parts = []
    for k, s in SHAPES:
        a = ck["state"][k].detach().cpu().numpy().astype("<f4")
        assert a.shape == s, (k, a.shape, s)
        parts.append(a.reshape(-1))
    fs = ck["feat_stats"]
    parts += [np.asarray(fs["mean"], "<f4"), np.asarray(fs["std"], "<f4"), np.array([0, 0, 0, 1, 0, 0, 0], "<f4")]
    body = np.concatenate(parts).astype("<f4").tobytes()
    assert len(body) == 4 * 8131
    open(dst, "wb").write(MAGIC + struct.pack("<III", CH, HID, OUT) + body)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] in ("to-pt", "to-bin"):
        (to_pt if sys.argv[1] == "to-pt" else to_bin)(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 3 and sys.argv[1] == "selftest":
        with tempfile.TemporaryDirectory() as d:
            to_pt(sys.argv[2], os.path.join(d, "a.pt")); to_bin(os.path.join(d, "a.pt"), os.path.join(d, "a.bin"))
            assert open(os.path.join(d, "a.bin"), "rb").read() == open(sys.argv[2], "rb").read()
        print("round trip byte-identical")
    else:
        sys.exit(__doc__)
