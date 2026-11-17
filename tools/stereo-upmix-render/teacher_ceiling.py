#!/usr/bin/env python3
"""teacher_ceiling.py — the upper bound for the vocal row: a full-size separator (htdemucs_ft) on the very
windows the students are scored on (train()'s fixed rock_dev sets, seed 20261116), read as a vocal share per
cell at the car's 512/128 grid and scored with the students' own columns.  If even this misses the goal's
numbers, the information is not in the mixture at this grid and no student can pass.

  teacher_ceiling.py --cache CACHE
"""
import argparse, os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mask_net as mn

MERGE = "vocals=lead_vocal+other_vocal;drum_core=drum_core+cymbals+percussion;bass=bass;other=other"


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--cache", required=True); a = ap.parse_args()
    import torch, torchaudio
    from demucs.pretrained import get_model
    from demucs.apply import apply_model
    dev = "cuda"
    names, merge_idx = mn.parse_merge(MERGE); roles = mn.Roles(names)
    split = mn.load_split(a.cache)
    rd = np.random.default_rng(20261116)
    sets = [mn.rock_windows(torch, a.cache, split["dev"], 6.0, 24, rd, dev, merge_idx, vocal_p=p, unrelated_p=u)
            for p, u in ((0.0, 0.0), (1.0, 0.0), (0.0, 1.0), (1.0, 1.0))]
    model = get_model("htdemucs_ft").to(dev).eval()
    src = model.sources                                        # drums, bass, other, vocals
    order = [src.index("vocals"), src.index("drums"), src.index("bass"), src.index("other")]
    out = {}
    for tag, xs in zip(("wall", "wallv", "mix", "mixv"), sets):
        acc = {}
        for i in range(xs.shape[0]):
            x = xs[i:i + 1]
            mix = x.sum(1)                                     # [1,2,n] at 48 kHz, what the student hears (no mastering in eval)
            with torch.no_grad():
                est = apply_model(model, torchaudio.functional.resample(mix, mn.SR, 44100), shifts=1, split=True, overlap=0.25)[0]
                est = torchaudio.functional.resample(est, 44100, mn.SR)[..., :mix.shape[-1]]
                if est.shape[-1] < mix.shape[-1]:
                    est = torch.nn.functional.pad(est, (0, mix.shape[-1] - est.shape[-1]))
                f, irm, wt, P = mn.targets_and_features(torch, x, rd, augment=False, fine=False)
                ctr = mn.LAST["ctr"].clone()
                _, m, _, _ = mn.targets_and_features(torch, est[order][None], rd, augment=False, fine=False)   # the teacher's shares
                mn.LAST["ctr"] = ctr
                for k, v in mn.mask_space_metrics(torch, m, irm, wt, P, roles).items():
                    acc.setdefault(k, []).append(v)
                acc.setdefault("auc_voc_ctr", []).append(1.0 - mn.dev_auc_vo(torch, m[..., roles.vocals], irm, wt * ctr.float(), roles))
        out[tag] = {k: float(np.nanmedian(v)) for k, v in acc.items()}
    print(f"teacher htdemucs_ft: wall_voc={out['wall'].get('voc_on_other_ctr', float('nan')):.3f} "
          f"wallv_voc={out['wallv'].get('voc_on_voc_ctr', float('nan')):.3f} wallv_other={out['wallv'].get('voc_on_other_ctr', float('nan')):.3f} "
          f"wallv_auc={out['wallv'].get('auc_voc_ctr', float('nan')):.3f} mix_voc={out['mix'].get('voc_on_other_ctr', float('nan')):.3f} "
          f"mixv_voc={out['mixv'].get('voc_on_voc_ctr', float('nan')):.3f} mixv_other={out['mixv'].get('voc_on_other_ctr', float('nan')):.3f} "
          f"mixv_auc={out['mixv'].get('auc_voc_ctr', float('nan')):.3f}")


if __name__ == "__main__":
    main()
