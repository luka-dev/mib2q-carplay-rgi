#!/usr/bin/env python3
"""Controlled privileged-prefix memory pilot; never a deployable model.

Both arms start from C26 and train identical vocal readout parameters. Oracle
arm adds a zero-initialised per-bin projection of the true nonvocal spectrum
from a disjoint preceding 12 seconds. No current-window stems enter that input.
Old frozen six-second windows have no prefix and test the cold fallback only.
"""

import argparse, csv, hashlib, json, os, time
from pathlib import Path
import numpy as np
import mask_net as mn
from genre_eval import MERGE, YT_GENRES


def prototype(torch, net, prefix):
    # Only preceding nonvocal stems. The last 100ms is excluded as a guard.
    bg = prefix[:, 1:].sum(1)
    X = mn.stft_fine(torch, bg)
    f = mn.standardize(torch, mn.features(torch, X[:, 0], X[:, 1])).clamp(-6, 6)[
        ..., :2
    ]
    mean = f.mean(1)
    std = f.std(1, unbiased=False)
    spec = torch.cat([mean, std], -1).transpose(1, 2)
    pooled = torch.nn.functional.avg_pool1d(spec, 8, stride=4, padding=4)[
        ..., : net.MB
    ].transpose(1, 2)
    return torch.cat([pooled, torch.ones_like(pooled[..., :1])], -1)


class MemoryHead:
    def __init__(self, torch, net, oracle):
        self.torch, self.net, self.oracle = torch, net, oracle
        self.proj = torch.nn.Linear(5, net.voc[0].out_features, bias=False).to(
            next(net.parameters()).device
        )
        torch.nn.init.zeros_(self.proj.weight)
        self.context = None
        self.hook = net.voc[0].register_forward_hook(self.add)

    def add(self, module, args, out):
        if not self.oracle or self.context is None:
            return out
        return out + self.proj(self.context)[:, None]


def load(a, oracle):
    torch = mn._torch()
    torch.manual_seed(a.seed)
    _, net, roles, dev = mn.load_model(a.init)
    for p in net.parameters():
        p.requires_grad_(False)
    for layer in (net.vhead, net.voc):
        for p in layer.parameters():
            p.requires_grad_(True)
    head = MemoryHead(torch, net, oracle)
    return torch, net, head, roles, dev


def loss(torch, z, irm, w, ctr, role):
    target = irm[..., :65, role]
    weight = w[..., :65]
    c = ctr[..., :65]
    valid = (weight > 0.15).float()
    b = torch.nn.functional.binary_cross_entropy_with_logits(
        z, target, reduction="none"
    )
    pos = (target > 0.6).float() * valid
    neg = (target < 0.2).float() * valid * (1 + c.float())
    amb = ((target >= 0.2) & (target <= 0.6)).float() * valid
    return (
        (b * pos).sum() / (pos.sum() + 1)
        + (b * neg).sum() / (neg.sum() + 1)
        + 0.25 * (b * amb).sum() / (amb.sum() + 1)
    )


def eval_arm(a, torch, net, head, roles, dev, label):
    ck = torch.load(a.init, map_location="cpu", weights_only=False)
    names = {
        "musdb_" + "".join(c if c.isalnum() else "_" for c in r["Track Name"]): r[
            "Genre"
        ]
        for r in csv.DictReader(open(a.genres, encoding="utf-8"))
    }
    tracks = [t for t in mn.load_split(a.cache)["dev"] if t in names]
    for t in mn.load_split(a.cache)["dev"]:
        if t.startswith("yt_"):
            names[t] = "yt:" + next(
                g
                for g in sorted(YT_GENRES, key=len, reverse=True)
                if t.startswith("yt_" + g + "_")
            )
            tracks.append(t)
    if a.smoke:
        tracks = tracks[:2]
    _, merge = mn.parse_merge(MERGE)
    n = 6 * mn.SR
    pfx = 12 * mn.SR
    guard = int(0.1 * mn.SR)
    reports = {}
    for mode in ("dev", "extra"):
        acc = {}
        cold = {}
        wrong = {}
        previous = None
        for t in tracks:
            path = os.path.join(a.cache, t + ".npy")
            N = mn.npy_header(path)[0][2]
            starts = (
                (mn.dev_excerpt(path, n), N // 4, N // 2)
                if mode == "dev"
                else (N // 10, N // 3, 2 * N // 3)
            )
            wrong_context = previous
            latest_context = None
            for start in starts:
                start = min(int(start), N - n)
                x = (
                    torch.as_tensor(
                        mn.merge_groups(
                            mn.expand_slots(mn.read_window(path, start, n)), merge
                        )[None],
                        device=dev,
                    )
                    / 32768
                )
                end = max(0, start - guard)
                begin = max(0, end - pfx)
                with torch.no_grad():
                    ctx = None
                    if end - begin >= 2048:
                        prefix = (
                            torch.as_tensor(
                                mn.merge_groups(
                                    mn.expand_slots(
                                        mn.read_window(path, begin, end - begin)
                                    ),
                                    merge,
                                )[None],
                                device=dev,
                            )
                            / 32768
                        )
                        ctx = prototype(torch, net, prefix)
                        ctx[..., -1] *= min(1.0, (end - begin) / pfx)
                    for store, context in (
                        (acc, ctx),
                        (cold, None),
                        (wrong, wrong_context),
                    ):
                        head.context = context
                        one = {}
                        mn._eval_one(
                            torch, net, x, np.random.default_rng(0), roles, one
                        )
                        for group in (names[t], "ALL"):
                            for key in (
                                "auc_voc_ctr",
                                "voc_on_voc_ctr",
                                "voc_on_other_ctr",
                            ):
                                if key in one:
                                    store.setdefault(group, {}).setdefault(
                                        key, []
                                    ).append(one[key][0])
                    latest_context = ctx
            previous = latest_context

        def med(store):
            return {
                g: {k: float(np.nanmedian(v)) for k, v in values.items()}
                for g, values in store.items()
            }

        reports[mode] = dict(
            correct_context=med(acc), cold=med(cold), wrong_context=med(wrong)
        )
        print(
            label, mode, json.dumps(reports[mode]["correct_context"]["ALL"]), flush=True
        )
    head.context = None
    frozen = []
    with torch.no_grad():
        for xs in torch.load(a.rock_dev, map_location="cpu", weights_only=False):
            if a.smoke:
                xs = xs[:2]
            frozen.append(mn.evaluate_x(torch, net, xs.to(dev), roles))
    reports["frozen_cold"] = frozen
    return reports


def train(a):
    torch, net, head, roles, dev = load(a, a.oracle)
    mn.CTL_STRIDE = 1
    mn.EVAL_LAG = 0
    _, merge = mn.parse_merge(MERGE)
    split = mn.load_split(a.cache)
    # A common long-track pool avoids silently zeroing short guitar/vocal clips.
    tracks = [
        t
        for t in split["train"]
        if mn.npy_header(os.path.join(a.cache, t + ".npy"))[0][2] > 18 * mn.SR
    ]
    real = [t for t in tracks if t.startswith(("musdb_", "nin_", "slakh_", "yt_"))]
    assert any(t.startswith(mn.ROCK_GTR) for t in tracks)
    rng = np.random.default_rng(a.seed)
    drop = np.random.default_rng(a.seed + 99173)
    params = [p for p in net.parameters() if p.requires_grad] + (
        list(head.proj.parameters()) if a.oracle else []
    )
    opt = torch.optim.AdamW(params, lr=a.lr, weight_decay=0)
    schedule = torch.optim.lr_scheduler.CosineAnnealingLR(opt, a.steps)
    n_prefix = 12 * mn.SR
    n_score = 6 * mn.SR
    guard = int(0.1 * mn.SR)

    def batch(index):
        rng = np.random.default_rng(np.random.SeedSequence([a.seed, index]))
        realx = mn.batch_windows(
            torch, a.cache, real, 18.0, a.batch // 2, rng, "cpu", merge
        )
        synth = mn.rock_windows(
            torch,
            a.cache,
            tracks,
            18.0,
            a.batch - a.batch // 2,
            rng,
            "cpu",
            merge,
            unrelated_p=0.5,
        )
        return torch.cat([realx, synth])

    # Seeds belong to submitted jobs, not shared worker timing. The original
    # generic prefetcher shares one Generator across threads, which cannot
    # guarantee paired batches between the two arms.
    from concurrent.futures import ThreadPoolExecutor

    executor = ThreadPoolExecutor(4)
    pending = [executor.submit(batch, index) for index in range(4)]
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    source = torch.load(a.init, map_location="cpu", weights_only=False)
    manifest = dict(
        arm="oracle" if a.oracle else "control",
        seed=a.seed,
        steps=a.steps,
        init=a.init,
        source_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        init_sha256=hashlib.sha256(Path(a.init).read_bytes()).hexdigest(),
        prefix_seconds=12,
        score_seconds=6,
        readout_only=True,
        context="isolated true nonvocal mixture strictly before score, 100ms gap",
        dropout=0.25 if a.oracle else 0,
        train_tracks=len(tracks),
    )
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    t0 = time.time()
    for step in range(1, a.steps + 1):
        future = pending.pop(0)
        pending.append(executor.submit(batch, step + 3))
        x = future.result().to(dev)
        with torch.no_grad():
            # Shared per-stem gains are constant across context and scored audio.
            gains = 10 ** (
                torch.empty(x.shape[0], x.shape[1], 1, 1, device=dev).uniform_(-6, 6)
                / 20
            )
            x = x * gains
            if step <= 2 or step % 1000 == 0:
                fingerprint = hashlib.sha256(
                    x[..., ::512].contiguous().cpu().numpy().tobytes()
                ).hexdigest()
                manifest.setdefault("batch_fingerprints", []).append(
                    [step, fingerprint]
                )
                (out / "manifest.json").write_text(
                    json.dumps(manifest, indent=2) + "\n"
                )
            prefix = x[..., : n_prefix - guard]
            score = x[..., n_prefix : n_prefix + n_score]
            f, irm, w, _ = mn.targets_and_features(
                torch, score, rng, augment=False, fine=True
            )
            ctr = mn.LAST["ctr"].clone()
            context = prototype(torch, net, prefix) if a.oracle else None
            if context is not None:
                keep = torch.as_tensor(
                    drop.random((x.shape[0], 1, 1)) >= 0.25,
                    device=dev,
                    dtype=context.dtype,
                )
                context = context * keep
        head.context = context
        z = net._logits(f)[..., : net.MB, roles.vocals]
        value = loss(torch, z, irm, w, ctr, roles.vocals)
        opt.zero_grad(set_to_none=True)
        value.backward()
        torch.nn.utils.clip_grad_norm_(params, 2)
        opt.step()
        schedule.step()
        if step % 1000 == 0 or step == a.steps:
            ck = {
                **source,
                "state": net.modules.state_dict(),
                "oracle_memory": head.proj.state_dict(),
                "oracle_manifest": manifest,
                "step": step,
                "opt": opt.state_dict(),
            }
            torch.save(ck, out / "last.pt")
            print(
                "step",
                step,
                "loss",
                round(float(value), 4),
                "seconds",
                round(time.time() - t0),
                flush=True,
            )
    net.modules.eval()
    result = eval_arm(a, torch, net, head, roles, dev, manifest["arm"])
    (out / "evaluation.json").write_text(json.dumps(result, indent=2) + "\n")
    (out / "DONE").write_text("complete\n")


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--cache", required=True)
    p.add_argument("--genres", required=True)
    p.add_argument("--rock-dev", required=True)
    p.add_argument("--init", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--steps", type=int, default=8000)
    p.add_argument("--batch", type=int, default=8)
    p.add_argument("--lr", type=float, default=4e-4)
    p.add_argument("--seed", type=int, default=7)
    p.add_argument("--oracle", action="store_true")
    p.add_argument("--smoke", action="store_true")
    a = p.parse_args()
    train(a)
