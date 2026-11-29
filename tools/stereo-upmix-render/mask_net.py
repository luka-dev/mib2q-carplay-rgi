#!/usr/bin/env python3
"""Per-bin protect/rear mask network at the car's STFT geometry (Phase 0 of
docs/audio/UPMIX_SOURCE_SEPARATION_PLAN.md).

  cache   MoisesDB songs -> 48 kHz int16 waveforms of four groups
          (vocals / drums+percussion / bass / other) + the artist split
  train   per-band GRU context + per-bin MLP -> four sigmoid masks per bin,
          asymmetric loss (protected material sent rear costs 4x), CUDA
  eval    mask-space report on DEV: how much vocal energy the "other" mask
          would send rear vs how much rearable energy it keeps
  export  per-control masks of a DEV excerpt for the renderer's --protect-mask

STFT = FFT 512, hop 128, half-sine window, 48 kHz, exactly hook/audio/hssr_dsp.c,
so the mask never needs a second transform in the DSP.  Runs on the training
PC (Windows, RTX 5080); numpy/scipy/soundfile/torch only.
"""
import argparse
import json
import math
import os
import re
import sys
import time

import numpy as np

# Windows consoles default to cp1252: never let a song title kill a run.
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")

SR = 48000
N_FFT = 512
HOP = 128
N_BINS = N_FFT // 2 + 1
CONTROL = 4                                   # the DSP's control cadence, hops
# Cached groups (v2, 2026-09-25 after the Codex review): keep the musical roles
# apart in the cache and MERGE at training time, so a grouping change never
# rebuilds 65 GB.  The original (stemName, trackType) labels are kept per song.
GROUPS = ("lead_vocal", "other_vocal", "drum_core", "cymbals", "percussion", "bass", "other")
# First model (conservative): vocals whole and in front, percussion with the
# drum core in front (congas/claps anchor the foreground), only cymbals/hi-hat
# and "other" may go rear.
DEFAULT_MERGE = "vocals=lead_vocal+other_vocal;drum_core=drum_core+percussion;cymbals=cymbals;bass=bass;other=other"
PROTECT = ("vocals", "drum_core", "bass")          # never rear
ELIGIBLE = ("other", "cymbals")                     # rear candidates (the DSP's spatial gates decide how much)


def group_of(stem_name, track_type):
    t = (track_type or "").lower()
    if stem_name == "vocals":
        return 0 if "lead" in t else 1
    if stem_name == "drums":
        return 3 if any(k in t for k in ("hi_hat", "hihat", "cymbal", "ride", "crash", "overhead")) else 2
    if stem_name == "percussion":
        return 4
    if stem_name == "bass":
        return 5
    return 6


def parse_merge(spec):
    """'name=g1+g2;...' -> (names, index lists into GROUPS)."""
    names, idx = [], []
    for part in spec.split(";"):
        name, members = part.split("=")
        names.append(name)
        idx.append([GROUPS.index(m) for m in members.split("+")])
    return names, idx
BAND_EDGES_HZ = [0, 60, 90, 125, 170, 220, 280, 350, 440, 550, 680, 830, 1000, 1200, 1450, 1750,
                 2100, 2500, 3000, 3600, 4300, 5100, 6000, 7000, 8200, 9600, 11200, 13000, 15000,
                 17500, 20000, 22000, 24001]
N_BANDS = 32


def bin_band():
    """Same rounding as hssr_dsp.c: bin frequency = (bin*48000 + 256) // 512."""
    band = np.zeros(N_BINS, np.int64)
    for b in range(N_BINS):
        hz = (b * SR + N_FFT // 2) // N_FFT
        k = 0
        while k + 1 < N_BANDS and hz >= BAND_EDGES_HZ[k + 1]:
            k += 1
        band[b] = k
    return band


# ---------------------------------------------------------------- cache
def cache(a):
    import soundfile as sf
    from scipy.signal import resample_poly
    from concurrent.futures import ProcessPoolExecutor
    os.makedirs(a.out, exist_ok=True)
    tracks = sorted(d for d in os.listdir(a.moisesdb) if os.path.isdir(os.path.join(a.moisesdb, d)))
    # artist-disjoint split, seeded like the q6d one (181/40/19 on 240 songs)
    metas = {t: json.load(open(os.path.join(a.moisesdb, t, "data.json"))) for t in tracks}
    artists = sorted({m["artist"] for m in metas.values()})
    rng = np.random.default_rng(20260911)
    rng.shuffle(artists)
    n = len(artists)
    dev_a = set(artists[: max(1, round(n * 0.17))])
    test_a = set(artists[len(dev_a): len(dev_a) + max(1, round(n * 0.12))])
    split = {t: ("dev" if metas[t]["artist"] in dev_a else "test" if metas[t]["artist"] in test_a else "train")
             for t in tracks}
    json.dump({"split": split, "groups": GROUPS, "sr": SR}, open(os.path.join(a.out, "split.json"), "w"), indent=1)
    jobs = [(os.path.join(a.moisesdb, t), os.path.join(a.out, t + ".npy"), metas[t]) for t in tracks
            if not os.path.exists(os.path.join(a.out, t + ".npy"))]
    print(f"{len(tracks)} songs, {len(jobs)} to cache; split train/dev/test = "
          f"{sum(v == 'train' for v in split.values())}/{sum(v == 'dev' for v in split.values())}/"
          f"{sum(v == 'test' for v in split.values())}")
    with ProcessPoolExecutor(a.jobs) as ex:
        for i, r in enumerate(ex.map(_cache_one, jobs)):
            print(f"  [{i + 1}/{len(jobs)}] {r}", flush=True)


def _cache_one(job):
    import soundfile as sf
    from scipy.signal import resample_poly
    track_dir, out, meta = job
    groups = [None] * len(GROUPS)
    labels = []
    for stem in meta["stems"]:
        for t in stem["tracks"]:
            g = group_of(stem["stemName"], t.get("trackType"))
            p = os.path.join(track_dir, stem["stemName"], t["id"] + ".wav")
            if not os.path.exists(p):
                continue
            labels.append({"stem": stem["stemName"], "type": t.get("trackType"), "group": GROUPS[g]})
            x, sr = sf.read(p, dtype="float32", always_2d=True)
            if x.shape[1] == 1:
                x = np.repeat(x, 2, 1)
            x = x.T
            if groups[g] is None:
                groups[g] = x.copy()
            else:
                m = min(groups[g].shape[1], x.shape[1])
                groups[g] = groups[g][:, :m] + x[:, :m]
    n = min(g.shape[1] for g in groups if g is not None)
    stack = np.zeros((len(GROUPS), 2, n), np.float32)
    for gi, g in enumerate(groups):
        if g is not None:
            stack[gi] = g[:, :n]
    stack = resample_poly(stack, 160, 147, axis=2).astype(np.float32)
    peak = np.abs(stack.sum(0)).max() + 1e-9
    stack *= 0.7 / peak                                  # the harness level
    np.save(out, (np.clip(stack, -1, 1) * 32767).astype(np.int16))     # [7, 2, n] int16, mmap-able
    json.dump({"present": [g is not None for g in groups], "labels": labels, "artist": meta["artist"],
               "song": meta["song"], "genre": meta.get("genre")}, open(out[:-4] + ".json", "w"))
    return f"{meta['artist']} - {meta['song']}: {stack.shape[2] / SR:.0f} s"


# ---------------------------------------------------------------- torch side
def _torch():
    import torch
    return torch


def stft(torch, x):
    """x: [..., n] float -> complex [..., frames, 257] with the DSP's half-sine window."""
    win = torch.sin(math.pi * (torch.arange(N_FFT, device=x.device, dtype=x.dtype) + 0.5) / N_FFT)
    shp = x.shape
    X = torch.stft(x.reshape(-1, shp[-1]), N_FFT, HOP, N_FFT, win, center=False, return_complex=True)
    return X.reshape(*shp[:-1], N_BINS, -1).transpose(-1, -2)


N_FFT_FINE = 2048           # mask-net-only analysis: 23.4 Hz bins, hop 512 = the control cadence
N_BINS_FINE = N_FFT_FINE // 2 + 1


def stft_fine(torch, x):
    """x [..., n] -> complex [..., frames, 1025] at hop 512 (= one DSP control), Hann, centred."""
    win = torch.hann_window(N_FFT_FINE, device=x.device, dtype=x.dtype)
    shp = x.shape
    X = torch.stft(x.reshape(-1, shp[-1]), N_FFT_FINE, HOP * CONTROL, N_FFT_FINE, win, center=True, return_complex=True)
    return X.reshape(*shp[:-1], N_BINS_FINE, -1).transpose(-1, -2)


def features(torch, L, R):
    """Per-bin [log|L|^2, log|R|^2, cos IPD, sin IPD] and per-band context [32 x 5]."""
    pl = (L.real ** 2 + L.imag ** 2)
    pr = (R.real ** 2 + R.imag ** 2)
    cross = L * torch.conj(R)
    mag = torch.sqrt(pl * pr) + 1e-9
    f = torch.stack([torch.log(pl + 1e-7), torch.log(pr + 1e-7), cross.real / mag, cross.imag / mag], -1)
    return f


def out_act(net, torch, lg):
    """The sigmoid nets (mlp / tf / conv2048) trained under a softmax loss must be read
    through the softmax too, else evaluate() and the DSP see uncalibrated eligibilities."""
    return torch.softmax(lg, -1) if getattr(net, "softmax_out", False) else torch.sigmoid(lg)


class MaskNet:
    """Per-band GRU context + per-bin MLP.  ~0.18 M MAC per control."""

    def __init__(self, torch, band, ctx=64, proj=8, hidden=32, n_out=4, neigh=0, **_):
        nn = torch.nn
        self.torch = torch
        self.band = torch.as_tensor(band)
        bins_per_band = torch.zeros(N_BANDS).scatter_add_(0, self.band, torch.ones(N_BINS))
        self.pool = torch.zeros(N_BANDS, N_BINS).scatter_(0, self.band[None], torch.ones(1, N_BINS))
        self.pool = self.pool / bins_per_band.clamp(min=1)[:, None]
        self.gru = nn.GRU(N_BANDS * 5, ctx, batch_first=True)
        self.ctx_proj = nn.Linear(ctx, N_BANDS * proj)
        self.neigh = neigh                                   # +-neigh bins of per-bin features as extra inputs
        self.mlp = nn.Sequential(nn.Linear(4 * (1 + 2 * neigh) + proj + 1, hidden), nn.Tanh(), nn.Linear(hidden, n_out))
        self.n_out = n_out
        self.proj = proj
        self.modules = nn.ModuleList([self.gru, self.ctx_proj, self.mlp])
        self.pos = (torch.arange(N_BINS, dtype=torch.float32) / N_BINS)

    def to(self, dev):
        self.modules.to(dev); self.band = self.band.to(dev); self.pool = self.pool.to(dev); self.pos = self.pos.to(dev)
        return self

    def parameters(self):
        return self.modules.parameters()

    def forward(self, f):
        """f: [B, T, 257, 4] at control cadence -> masks [B, T, 257, n_out] in (0,1)."""
        torch = self.torch
        f = standardize(torch, f).clamp(-6, 6)
        B, T = f.shape[:2]
        e = f[..., :2].mean(-1)                                   # log energy per bin
        bandf = torch.einsum("kn,btnf->btkf", self.pool, f)       # [B,T,32,4]
        bande = torch.einsum("kn,btn->btk", self.pool, e)[..., None]
        ctx_in = torch.cat([bandf, bande], -1).reshape(B, T, -1)
        h, _ = self.gru(ctx_in)                                    # [B,T,ctx]
        c = self.ctx_proj(h).reshape(B, T, N_BANDS, self.proj)    # [B,T,32,proj]
        cb = c[:, :, self.band]                                   # [B,T,257,proj]
        parts = [f]
        for d in range(1, self.neigh + 1):                        # a partial's neighbours: frequency context
            parts.append(torch.cat([f[:, :, d:], f[:, :, -1:].expand(B, T, d, 4)], 2))
            parts.append(torch.cat([f[:, :, :1].expand(B, T, d, 4), f[:, :, :-d]], 2))
        x = torch.cat(parts + [cb, self.pos.expand(B, T, N_BINS)[..., None]], -1)
        return out_act(self, torch, self.mlp(x))

    def _logits(self, f):
        torch = self.torch
        f = standardize(torch, f).clamp(-6, 6)
        B, T = f.shape[:2]
        e = f[..., :2].mean(-1)
        bandf = torch.einsum("kn,btnf->btkf", self.pool, f)
        bande = torch.einsum("kn,btn->btk", self.pool, e)[..., None]
        h, _ = self.gru(torch.cat([bandf, bande], -1).reshape(B, T, -1))
        cb = self.ctx_proj(h).reshape(B, T, N_BANDS, self.proj)[:, :, self.band]
        parts = [f]
        for d in range(1, self.neigh + 1):
            parts.append(torch.cat([f[:, :, d:], f[:, :, -1:].expand(B, T, d, 4)], 2))
            parts.append(torch.cat([f[:, :, :1].expand(B, T, d, 4), f[:, :, :-d]], 2))
        return self.mlp(torch.cat(parts + [cb, self.pos.expand(B, T, N_BINS)[..., None]], -1))


class TFNet(MaskNet):
    """v5: the per-bin MLP cannot tell a vocal partial from a guitar partial
    from four numbers and a band context (v2-v4 protected everything).  Give
    every bin its own memory and its harmonic neighbourhood: a bidirectional
    GRU across the 257 bins per control (harmonic structure) and a causal GRU
    over time per bin (vibrato, syllables vs held partials), weights shared
    across bins.  ~1.9 M MAC per control at hidden 16 (Q3 was 3.9 M/frame at
    4x the frame rate)."""

    def __init__(self, torch, band, ctx=64, proj=8, hidden=16, n_out=4, neigh=2, **_):
        MaskNet.__init__(self, torch, band, ctx=ctx, proj=proj, hidden=hidden, n_out=n_out, neigh=neigh)
        nn = torch.nn
        n_in = 4 * (1 + 2 * neigh) + proj + 1
        self.inp = nn.Linear(n_in, 24)
        self.freq = nn.GRU(24, hidden, batch_first=True, bidirectional=True)
        self.time = nn.GRU(2 * hidden, hidden, batch_first=True)
        self.head = nn.Linear(3 * hidden, n_out)
        self.modules = nn.ModuleList([self.gru, self.ctx_proj, self.inp, self.freq, self.time, self.head])
        self.hidden = hidden

    def forward(self, f):
        return out_act(self, self.torch, self._logits(f))

    def _logits_tf(self, f):
        torch = self.torch
        f = standardize(torch, f).clamp(-6, 6)
        B, T = f.shape[:2]
        e = f[..., :2].mean(-1)
        bandf = torch.einsum("kn,btnf->btkf", self.pool, f)
        bande = torch.einsum("kn,btn->btk", self.pool, e)[..., None]
        h, _ = self.gru(torch.cat([bandf, bande], -1).reshape(B, T, -1))
        cb = self.ctx_proj(h).reshape(B, T, N_BANDS, self.proj)[:, :, self.band]
        parts = [f]
        for d in range(1, self.neigh + 1):
            parts.append(torch.cat([f[:, :, d:], f[:, :, -1:].expand(B, T, d, 4)], 2))
            parts.append(torch.cat([f[:, :, :1].expand(B, T, d, 4), f[:, :, :-d]], 2))
        x = torch.tanh(self.inp(torch.cat(parts + [cb, self.pos.expand(B, T, N_BINS)[..., None]], -1)))   # [B,T,257,24]
        fq, _ = self.freq(x.reshape(B * T, N_BINS, -1))                                   # over bins
        fq = fq.reshape(B, T, N_BINS, 2 * self.hidden)
        tm, _ = self.time(fq.permute(0, 2, 1, 3).reshape(B * N_BINS, T, 2 * self.hidden))  # over time, per bin
        tm = tm.reshape(B, N_BINS, T, self.hidden).permute(0, 2, 1, 3)
        return self.head(torch.cat([fq, tm], -1))

    def _logits(self, f):
        return self._logits_tf(f)


class ConvNet:
    """v8: the fine 2048-point analysis (23 Hz bins) seen through a frequency
    convolution with stride 4, so every DSP bin's decision is made from the
    harmonic structure of its 187 Hz neighbourhood at 23 Hz resolution, plus a
    small causal GRU per bin over time.  ~0.6 M MAC per control (~55 M MAC/s)
    on top of one 2048-point FFT per control."""

    FINE = True

    def __init__(self, torch, band, ch=16, hidden=8, n_out=5, **_):
        nn = torch.nn
        self.torch = torch
        self.c1 = nn.Conv1d(4, ch, kernel_size=8, stride=4, padding=4)    # 1025 -> 257
        self.c2 = nn.Conv1d(ch, ch, kernel_size=5, padding=2)
        self.c3 = nn.Conv1d(ch, ch, kernel_size=5, padding=2)
        self.time = nn.GRU(ch, hidden, batch_first=True)
        self.head = nn.Linear(ch + hidden, n_out)
        self.modules = nn.ModuleList([self.c1, self.c2, self.c3, self.time, self.head])
        self.hidden = hidden; self.n_out = n_out; self.ch = ch

    def to(self, dev):
        self.modules.to(dev); return self

    def parameters(self):
        return self.modules.parameters()

    def _logits(self, f):
        """f [B, T, 1025, 4] fine features -> logits [B, T, 257, n_out]."""
        torch = self.torch
        f = standardize(torch, f).clamp(-6, 6)
        B, T = f.shape[:2]
        x = f.reshape(B * T, N_BINS_FINE, 4).transpose(1, 2)              # [BT, 4, 1025]
        x = torch.tanh(self.c1(x))[:, :, :N_BINS]                          # [BT, ch, 257]
        x = torch.tanh(self.c2(x) + x)
        x = torch.tanh(self.c3(x) + x)
        x = x.transpose(1, 2).reshape(B, T, N_BINS, self.ch)               # [B, T, 257, ch]
        tm, _ = self.time(x.permute(0, 2, 1, 3).reshape(B * N_BINS, T, self.ch))
        tm = tm.reshape(B, N_BINS, T, self.hidden).permute(0, 2, 1, 3)
        return self.head(torch.cat([x, tm], -1))

    def forward(self, f):
        return out_act(self, self.torch, self._logits(f))


class ConvNetG(ConvNet):
    """conv2048 + a whole-spectrum view for the vocal row (2026-11-16).  The per-bin net sees 940 Hz around a cell
    and cannot know whether anyone is singing; the ladder's whole-spectrum net could (voice on a voiceless guitar
    wall 0.54 -> 0.02) but lost the fine cue.  Here the shipped body is kept as it is: its 24 features are pooled
    into 16 bands, a causal GRU over controls carries the frame's state, and a small per-bin MLP on [cell features,
    cell memory, frame state] ADDS to the vocal logit.  Its last layer starts at zero, so a warm start from the
    shipped checkpoint is the shipped net exactly, and with the body and the head frozen rows 1..3 stay bit-identical:
    the rear cannot move.  Extra cost per control: 16*24*gh*3 + gh*gh*3 for the GRU, 257*((36+gh)*vh + vh) for the MLP."""

    GB = 16

    def __init__(self, torch, band, ch=16, hidden=8, n_out=5, gh=32, vh=24, fh=0, tail_stride=1, **_):
        super().__init__(torch, band, ch=ch, hidden=hidden, n_out=n_out)
        nn = torch.nn
        # fh > 0: a GRU run ACROSS the bins of one control, both ways (causal in time, free in frequency).  A cell
        # then knows the harmonic series it belongs to; the September TF students were the only small ones at
        # AUC 0.87.  The frame state is then pooled from its output instead of from the body.
        self.fgru = nn.GRU(ch + hidden, fh, batch_first=True, bidirectional=True) if fh else None
        self.ggru = nn.GRU((2 * fh if fh else ch) * self.GB, gh, batch_first=True)
        self.voc = nn.Sequential(nn.Linear(ch + hidden + gh + 2 * fh, vh), nn.Tanh(), nn.Linear(vh, 1))
        nn.init.zeros_(self.voc[2].weight); nn.init.zeros_(self.voc[2].bias)
        self.modules = nn.ModuleList([self.c1, self.c2, self.c3, self.time, self.head, self.ggru, self.voc] + ([self.fgru] if fh else []))
        self.gh, self.fh = gh, fh
        # tail_stride > 1: ONE net for all four rows.  The body and its head run every control (the rear rows need
        # that cadence); the vocal tail runs on every tail_stride-th control's body features and its addition to
        # the vocal logit is held until its next run.  (CTL_STRIDE, the other way, thins the whole net.)
        self.tail_stride = tail_stride

    def _logits(self, f):
        torch = self.torch
        f = standardize(torch, f).clamp(-6, 6)
        B, T = f.shape[:2]
        x = f.reshape(B * T, N_BINS_FINE, 4).transpose(1, 2)
        x = torch.tanh(self.c1(x))[:, :, :N_BINS]
        x = torch.tanh(self.c2(x) + x)
        x = torch.tanh(self.c3(x) + x)
        x = x.transpose(1, 2).reshape(B, T, N_BINS, self.ch)
        tm, _ = self.time(x.permute(0, 2, 1, 3).reshape(B * N_BINS, T, self.ch))
        tm = tm.reshape(B, N_BINS, T, self.hidden).permute(0, 2, 1, 3)
        h = torch.cat([x, tm], -1)
        lg = self.head(h)
        S, T0 = self.tail_stride, T
        if S > 1:
            h, x = h[:, S - 1::S], x[:, S - 1::S]
            T = h.shape[1]
        loc, src = h, x
        if self.fgru is not None:
            src, _ = self.fgru(h.reshape(B * T, N_BINS, -1))
            src = src.reshape(B, T, N_BINS, 2 * self.fh)
            loc = torch.cat([h, src], -1)
        pooled = src[:, :, :N_BINS - 1].reshape(B, T, self.GB, (N_BINS - 1) // self.GB, src.shape[-1]).mean(3).reshape(B, T, -1)   # ponytail: 16 equal bands, ERB if it matters
        g, _ = self.ggru(pooled)                                                                                        # [B,T,gh]
        v = self.voc(torch.cat([loc, g[:, :, None, :].expand(B, T, N_BINS, self.gh)], -1))
        if S > 1:
            v = hold_rows(torch, v, S, T0)
        return torch.cat([lg[..., :1] + v, lg[..., 1:]], -1)       # row 0 = vocals in every merge this net is used with


class ConvNetSplit(ConvNet):
    """ONE net, two rooms (agy, 2026-11-16).  The trunk is net c exactly (24 / 12, every control, frozen): rows
    1..3 are its own, so what may go behind stays bit-identical.  The vocal room is small and its own: a
    conv2048 stack of `uch` channels on the SAME standardised features, a per-bin time GRU of `uhid`, both
    stepped every `tail_stride`-th control (a voice wants 43 ms steps and a comb-reading filter bank; net c's
    channels spend half their weight on phase, which is constant on centred cells), plus a linear tap on the
    trunk's features.  Then the tail as in ConvNetG, cut to what the engine reads: the GRU across the bins runs
    over bins 0..95 (to 9 kHz: every fundamental, harmonic and formant), the frame state pools those in six
    bands and the cells above in ten, and the MLP adds to the vocal logit on bins 0..64 only (centre_vocal's
    weight is zero above 6 kHz).  The row is held between runs; before the first run it is the trunk's row 0."""

    FB, MB, GB = 96, 65, 16

    def __init__(self, torch, band, ch=24, hidden=12, n_out=4, uch=16, uhid=8, fh=32, gh=48, vh=32, tail_stride=4, late=0, **_):
        if tail_stride < 1 or late < 0 or late % tail_stride:
            raise ValueError("decide-late must be nonnegative and a multiple of tail-stride")
        super().__init__(torch, band, ch=ch, hidden=hidden, n_out=n_out)
        # late K > 0 (--decide-late): the row given at control t answers for control t - K.  The cell under
        # judgement is then K controls old, and nothing in the net remembers a cell that long (the trunk's per-bin
        # memory is about one control), so the tail keeps a delay line: the MLP reads the cell's features and its
        # across-bin state AS THEY WERE at t - K, plus the same cell now and the frame state now.  "Now" is K
        # controls past the judged moment: that is the look-ahead.
        self.late = late // tail_stride
        nn = torch.nn
        # uch 0 (owner's question, 2026-11-16: "the net already runs on everything, why compute the voice apart?"):
        # no vocal room at all, the tail reads the trunk's own 36 features.  Whether the room earns its place is
        # an ablation, not a given.
        self.room = uch > 0
        u = uch + uhid if self.room else ch + hidden
        if self.room:
            self.v1 = nn.Conv1d(4, uch, kernel_size=8, stride=4, padding=4)
            self.v2 = nn.Conv1d(uch, uch, kernel_size=5, padding=2)
            self.v3 = nn.Conv1d(uch, uch, kernel_size=5, padding=2)
            self.vtime = nn.GRU(uch, uhid, batch_first=True)
            self.skip = nn.Linear(ch + hidden, u)
        self.vhead = nn.Linear(u, 1)
        self.fgru = nn.GRU(u, fh, batch_first=True, bidirectional=True)
        self.ggru = nn.GRU((self.FB // self.GB) * 2 * fh + ((N_BINS - 1 - self.FB) // self.GB) * u, gh, batch_first=True)
        self.voc = nn.Sequential(nn.Linear(u + 2 * fh + gh + (u if self.late else 0), vh), nn.Tanh(), nn.Linear(vh, 1))
        nn.init.zeros_(self.voc[2].weight); nn.init.zeros_(self.voc[2].bias)
        self.modules = nn.ModuleList([self.c1, self.c2, self.c3, self.time, self.head] +
                                     ([self.v1, self.v2, self.v3, self.vtime, self.skip] if self.room else []) +
                                     [self.vhead, self.fgru, self.ggru, self.voc])
        self.uch, self.uhid, self.fh, self.gh, self.tail_stride = uch, uhid, fh, gh, tail_stride

    def trunk(self, f):
        """f standardised [B,T,1025,4] -> conv features [B,T,257,ch], per-bin memory [B,T,257,hidden], logits [B,T,257,n_out]."""
        torch = self.torch
        B, T = f.shape[:2]
        x = f.reshape(B * T, N_BINS_FINE, 4).transpose(1, 2)
        x = torch.tanh(self.c1(x))[:, :, :N_BINS]
        x = torch.tanh(self.c2(x) + x)
        x = torch.tanh(self.c3(x) + x)
        x = x.transpose(1, 2).reshape(B, T, N_BINS, self.ch)
        tm, _ = self.time(x.permute(0, 2, 1, 3).reshape(B * N_BINS, T, self.ch))
        tm = tm.reshape(B, N_BINS, T, self.hidden).permute(0, 2, 1, 3)
        return x, tm, self.head(torch.cat([x, tm], -1))

    def vocal_runs(self, f, x, tm):
        """The vocal logit of every run on the bins the centre reads [B, runs, MB]: f, x, tm as trunk() takes and
        returns them (all controls).  Above MB there is no tail and nothing to learn: _logits() leaves the trunk's row."""
        torch = self.torch
        S = self.tail_stride
        fs, hs = f[:, S - 1::S], torch.cat([x, tm], -1)[:, S - 1::S]
        B, R = fs.shape[:2]
        if self.room:
            v = fs.reshape(B * R, N_BINS_FINE, 4).transpose(1, 2)
            v = torch.tanh(self.v1(v))[:, :, :N_BINS]
            v = torch.tanh(self.v2(v) + v)
            v = torch.tanh(self.v3(v) + v)
            v = v.transpose(1, 2).reshape(B, R, N_BINS, self.uch)
            vt, _ = self.vtime(v.permute(0, 2, 1, 3).reshape(B * N_BINS, R, self.uch))
            vt = vt.reshape(B, N_BINS, R, self.uhid).permute(0, 2, 1, 3)
            h = torch.cat([v, vt], -1) + self.skip(hs)                               # [B,R,257,u]
        else:
            h = hs                                                                   # the trunk's features as they are
        src, _ = self.fgru(h[:, :, :self.FB].reshape(B * R, self.FB, -1))
        src = src.reshape(B, R, self.FB, 2 * self.fh)
        pooled = torch.cat([src.reshape(B, R, self.FB // self.GB, self.GB, -1).mean(3).reshape(B, R, -1),
                            h[:, :, self.FB:N_BINS - 1].reshape(B, R, (N_BINS - 1 - self.FB) // self.GB, self.GB, -1).mean(3).reshape(B, R, -1)], -1)
        g, _ = self.ggru(pooled)
        hm, sm, gm = h[:, :, :self.MB], src[:, :, :self.MB], g[:, :, None, :].expand(B, R, self.MB, self.gh)
        if self.late:
            was = lambda q: torch.nn.functional.pad(q[:, :-self.late], (0, 0, 0, 0, self.late, 0))   # run r holds run r - late; zeros before
            hd = was(hm)
            return self.vhead(hd)[..., 0] + self.voc(torch.cat([hd, was(sm), gm, hm], -1))[..., 0]
        return self.vhead(hm)[..., 0] + self.voc(torch.cat([hm, sm, gm], -1))[..., 0]

    def _logits(self, f):
        torch = self.torch
        f = standardize(torch, f).clamp(-6, 6)
        x, tm, lg = self.trunk(f)
        S, T = self.tail_stride, f.shape[1]
        z = hold_rows(torch, self.vocal_runs(f, x, tm), S, T)                               # [B,T,MB]
        early = (torch.arange(T, device=f.device) < S - 1).to(lg.dtype).reshape(1, T, 1)   # no run yet: the trunk's own row
        row0 = torch.cat([z + early * lg[..., :self.MB, 0], lg[..., self.MB:, 0]], -1)
        return torch.cat([row0[..., None], lg[..., 1:]], -1)


def hold_rows(torch, v, S, T):
    """[B, runs, ...] computed on controls S-1, 2S-1, ... -> [B, T, ...]: each held until the next run, zero before the first."""
    idx = (torch.arange(T, device=v.device) - (S - 1)) // S
    out = v[:, idx.clamp(0, v.shape[1] - 1)]
    return out * (idx >= 0).to(v.dtype).reshape(1, T, *([1] * (v.dim() - 2)))


def probe_descriptor(torch, f, neigh=2):
    """The probe's per-bin descriptor from the 512 features [B,T,257,4]:
    log power (L+R) of the +-neigh bins relative to their local mean, the local
    mean, cos/sin IPD, bin position -> [B,T,257, 2*neigh+1 + 1 + 2 + 1]."""
    B, T = f.shape[:2]
    lp = torch.log(torch.exp(f[..., 0]) + torch.exp(f[..., 1]))                # [B,T,257]
    pad = torch.nn.functional.pad(lp, (neigh, neigh), mode="replicate")
    idx = torch.arange(N_BINS, device=f.device) + neigh
    offs = torch.arange(-neigh, neigh + 1, device=f.device)
    desc = pad[..., (idx[:, None] + offs[None])]                                # [B,T,257,2n+1]
    mean = desc.mean(-1, keepdim=True)
    pos = (torch.arange(N_BINS, device=f.device).float() / N_BINS).expand(B, T, N_BINS)[..., None]
    return torch.cat([desc - mean, mean, f[..., 2:4], pos], -1)


class ProbeCtxNet:
    """v13: the probe descriptor per bin PLUS a per-band GRU context (the band's
    recent history: is this register currently vocal-dominated?) projected to
    `proj` values per band and appended to every bin of the band.  The probe
    showed per-cell information is the limit (train AUC = DEV AUC); the band
    context is the cheapest evidence a single cell cannot see.  Stateful
    (GRU over controls): the streaming-state gate applies."""

    def __init__(self, torch, band, hidden=64, neigh=2, n_out=5, ctx=64, proj=8, tctx=0, **_):
        nn = torch.nn
        self.torch = torch
        self.neigh, self.tctx, self.proj = neigh, tctx, proj
        self.band = torch.as_tensor(band)
        bins_per_band = torch.zeros(N_BANDS).scatter_add_(0, self.band, torch.ones(N_BINS))
        self.pool = torch.zeros(N_BANDS, N_BINS).scatter_(0, self.band[None], torch.ones(1, N_BINS)) / bins_per_band.clamp(min=1)[:, None]
        n_desc = (2 * neigh + 1 + 1 + 2 + 1) * (1 + tctx)
        self.gru = nn.GRU(N_BANDS * 5, ctx, batch_first=True)
        self.ctx_proj = nn.Linear(ctx, N_BANDS * proj)
        self.mlp = nn.Sequential(nn.Linear(n_desc + proj, hidden), nn.Tanh(), nn.Linear(hidden, hidden), nn.Tanh(), nn.Linear(hidden, n_out))
        self.modules = nn.ModuleList([self.gru, self.ctx_proj, self.mlp])
        self.n_out = n_out

    def to(self, dev):
        self.modules.to(dev); self.band = self.band.to(dev); self.pool = self.pool.to(dev); return self

    def parameters(self):
        return self.modules.parameters()

    def _logits(self, f):
        torch = self.torch
        B, T = f.shape[:2]
        d = standardize(torch, probe_descriptor(torch, f, self.neigh)).clamp(-6, 6)
        if self.tctx:
            parts = [d]
            for k in range(1, self.tctx + 1):
                parts.append(torch.cat([torch.zeros_like(d[:, :k]), d[:, :-k]], 1))
            d = torch.cat(parts, -1)
        fs = f.clamp(-30, 30)
        e = fs[..., :2].mean(-1)
        bandf = torch.einsum("kn,btnf->btkf", self.pool, fs)
        bande = torch.einsum("kn,btn->btk", self.pool, e)[..., None]
        ctx_in = torch.cat([bandf, bande], -1).reshape(B, T, -1)
        ctx_in = (ctx_in - ctx_in.mean(-1, keepdim=True)) / (ctx_in.std(-1, keepdim=True) + 1e-3)
        h, _ = self.gru(ctx_in)
        cb = self.ctx_proj(h).reshape(B, T, N_BANDS, self.proj)[:, :, self.band]
        return self.mlp(torch.cat([d, cb], -1))

    def forward(self, f):
        return self.torch.softmax(self._logits(f), -1)


class ProbeNet:
    """v10: exactly the probe's recipe inside the training pipeline (astra
    review 3): the descriptor above, a 64-64 tanh MLP per bin, ONE eligibility
    logit, plain BCE on owned cells, no ambiguous term, no contamination
    penalty, no clamp.  Reproduce the probe's DEV AUC first; extend after."""

    SINGLE = True

    def __init__(self, torch, band, hidden=64, neigh=2, n_out=1, tctx=0, **_):
        nn = torch.nn
        self.torch = torch
        self.neigh = neigh
        self.tctx = tctx                                      # previous controls stacked (causal, stateless)
        n_in = (2 * neigh + 1 + 1 + 2 + 1) * (1 + tctx)
        self.mlp = nn.Sequential(nn.Linear(n_in, hidden), nn.Tanh(), nn.Linear(hidden, hidden), nn.Tanh(), nn.Linear(hidden, n_out))
        self.modules = nn.ModuleList([self.mlp])
        self.n_out = n_out
        self.SINGLE = n_out == 1

    def to(self, dev):
        self.modules.to(dev); return self

    def parameters(self):
        return self.modules.parameters()

    def _logits(self, f):
        torch = self.torch
        d = standardize(torch, probe_descriptor(torch, f, self.neigh)).clamp(-6, 6)
        if self.tctx:
            parts = [d]
            for k in range(1, self.tctx + 1):                 # frame t-k, zero-padded at the start
                parts.append(torch.cat([torch.zeros_like(d[:, :k]), d[:, :-k]], 1))
            d = torch.cat(parts, -1)
        return self.mlp(d)

    def forward(self, f):
        lg = self._logits(f)
        return self.torch.sigmoid(lg) if self.n_out == 1 else self.torch.softmax(lg, -1)


class FullNet:
    """v17 (astra review 4, point 1): the whole spectrum at once.  Every net so
    far decided a cell from its 5-bin neighbourhood (+ its own band's history)
    and sat on one frontier, guitars ~1.4 x voice: at that scale a vocal
    partial and a guitar partial are the same thing.  What tells them apart
    is spread over the spectrum (formants, the harmonic comb moving together)
    and over time (phrasing): a strided frequency conv over all 257 cells to a
    33-position map, flattened into a 64-wide causal GRU over controls, and a
    per-cell decoder fed by three things: the full-resolution stem output (the
    skip path that keeps localisation), the local 33-map context interpolated
    back to the cell, and the global GRU state.  ~0.92 M MAC per control
    (~86 M MAC/s), stateful."""

    def __init__(self, torch, band, n_out=5, ch=16, hidden=64, dec=24, probe=False, layers=1, bidir=False, **_):
        nn = torch.nn
        self.torch = torch
        self.layers, self.bidir = layers, bidir  # bidir = NON-causal: ceiling studies only, never the car
        self.probe = probe                       # full_probe: the proven per-cell descriptor joins the decoder input
        n_desc = 9 if probe else 0
        c1, c2, c3 = 2 * ch, 3 * ch, 4 * ch
        self.stem = nn.Sequential(nn.Conv1d(5, ch, 5, padding=2), nn.Tanh())
        self.down = nn.ModuleList([nn.Sequential(nn.Conv1d(ci, ci, 5, stride=2, padding=2, groups=ci), nn.Conv1d(ci, co, 1), nn.Tanh())
                                   for ci, co in ((ch, c1), (c1, c2), (c2, c3))])
        n_pos = (((N_BINS + 1) // 2 + 1) // 2 + 1) // 2                    # 257 -> 129 -> 65 -> 33
        self.flat = nn.Sequential(nn.Linear(n_pos * c3, hidden), nn.Tanh())
        self.gru = nn.GRU(hidden, hidden, num_layers=layers, batch_first=True, bidirectional=bidir)
        self.gproj = nn.Linear(hidden * (2 if bidir else 1), ch)
        self.lproj = nn.Conv1d(c3, ch, 1)
        self.dec = (nn.Sequential(nn.Linear(3 * ch + n_desc, dec), nn.Tanh(), nn.Linear(dec, dec), nn.Tanh(), nn.Linear(dec, n_out)) if probe
                    else nn.Sequential(nn.Linear(3 * ch, dec), nn.Tanh(), nn.Linear(dec, n_out)))
        # astra review 4, point 2: a band-level vocal PRESENCE head off the same state, applied at routing as
        # e * (1 - alpha * presence).  Listed before `dec` so load_model still reads n_out from the last Linear.
        self.pres = nn.Linear(hidden * (2 if bidir else 1), N_BANDS)
        self.modules = nn.ModuleList([self.stem, self.down, self.flat, self.gru, self.gproj, self.lproj, self.pres, self.dec])
        self.last_presence = None
        self.n_out, self.n_pos, self.ch = n_out, n_pos, ch
        self.pos = torch.arange(N_BINS, dtype=torch.float32) / N_BINS * 2 - 1
        self.macs = (5 * 5 * ch * N_BINS + (5 * ch + ch * c1) * 129 + (5 * c1 + c1 * c2) * 65 + (5 * c2 + c2 * c3) * 33
                     + n_pos * c3 * hidden + 3 * 2 * hidden * hidden + hidden * ch + c3 * ch * n_pos
                     + ((3 * ch + n_desc) * dec + (dec * dec if probe else 0) + dec * n_out) * N_BINS)

    def to(self, dev):
        self.modules.to(dev); self.pos = self.pos.to(dev); return self

    def parameters(self):
        return self.modules.parameters()

    def _logits(self, f):
        torch = self.torch
        B, T = f.shape[:2]
        s = standardize(torch, f).clamp(-6, 6)                                          # [B,T,257,4]
        x = torch.stack([s[..., 0] + s[..., 1], s[..., 0] - s[..., 1], s[..., 2], s[..., 3],
                         self.pos.expand(B, T, N_BINS)], -1)                            # level, ILD, IPD, position
        x = x.reshape(B * T, N_BINS, 5).transpose(1, 2)                                  # [BT,5,257]
        skip = self.stem(x)                                                             # [BT,ch,257]
        h = skip
        for d in self.down:
            h = d(h)                                                                    # [BT,c3,33]
        g = self.flat(h.reshape(B * T, -1)).reshape(B, T, -1)
        g, _ = self.gru(g)                                                              # [B,T,hidden] causal
        self.last_presence = self.pres(g)                                               # [B,T,32] logits
        g = self.gproj(g).reshape(B * T, self.ch, 1).expand(-1, -1, N_BINS)
        loc = torch.nn.functional.interpolate(self.lproj(h), size=N_BINS, mode="linear", align_corners=True)
        z = torch.cat([skip, loc, g], 1).transpose(1, 2)                                # [BT,257,3ch]
        if self.probe:
            d = standardize(torch, probe_descriptor(torch, f, 2), DESC_STATS).clamp(-6, 6)
            z = torch.cat([z, d.reshape(B * T, N_BINS, -1)], -1)
        return self.dec(z).reshape(B, T, N_BINS, self.n_out)

    def forward(self, f):
        return self.torch.softmax(self._logits(f), -1)


class FreqNet:
    """astra review 6, point 2 — the ~230 M MAC/s student built for FREQUENCY modelling, the one
    untested lever after every per-cell student sat on the same line: (1) strided frequency convs
    257 -> 129 -> 65 over the standardised cell features + the probe descriptor (12 inputs/cell);
    (2) a bidirectional GRU ACROSS the 65 bins per control (partial-level evidence across the
    spectrum, no future time needed); (3) a causal GRU over controls shared across bins (state per
    bin); (4) a full-resolution decoder: the 65-map interpolated back to 257 + the 12 local
    descriptors -> per-cell roles.  Stateful (65 x hidden_t per stream)."""

    def __init__(self, torch, band, n_out=5, c1=24, c2=32, hf=40, ht=16, dec=16, **_):
        nn = torch.nn
        self.torch = torch
        self.n_in = 4 + 9                                            # standardised f + descriptor
        self.conv1 = nn.Sequential(nn.Conv1d(self.n_in, c1, 5, stride=2, padding=2), nn.Tanh())     # 257 -> 129
        self.conv2 = nn.Sequential(nn.Conv1d(c1, c2, 3, stride=2, padding=1), nn.Tanh())            # 129 -> 65
        self.fgru = nn.GRU(c2, hf, batch_first=True, bidirectional=True)                            # across the 65 bins
        self.tgru = nn.GRU(2 * hf, ht, batch_first=True)                                            # over controls, per bin
        self.dec = nn.Sequential(nn.Linear(2 * hf + ht + self.n_in, dec), nn.Tanh(), nn.Linear(dec, n_out))
        self.pres = nn.Linear(2 * hf + ht, 1)                                                     # per-bin vocal logit (unused for now)
        self.modules = nn.ModuleList([self.conv1, self.conv2, self.fgru, self.tgru, self.pres, self.dec])
        self.n_out, self.c1, self.c2, self.hf, self.ht = n_out, c1, c2, hf, ht
        self.last_presence = None
        n65 = 65
        self.macs = (5 * self.n_in * c1 * 129 + 3 * c1 * c2 * n65 + 2 * 3 * (c2 * hf + hf * hf) * n65
                     + 3 * (2 * hf * ht + ht * ht) * n65 + ((2 * hf + ht + self.n_in) * dec + dec * n_out) * N_BINS)

    def to(self, dev):
        self.modules.to(dev); return self

    def parameters(self):
        return self.modules.parameters()

    def _logits(self, f):
        torch = self.torch
        B, T = f.shape[:2]
        s = standardize(torch, f).clamp(-6, 6)
        d = standardize(torch, probe_descriptor(torch, f, 2), DESC_STATS).clamp(-6, 6)
        x = torch.cat([s, d], -1)                                                  # [B,T,257,13]
        h = self.conv2(self.conv1(x.reshape(B * T, N_BINS, self.n_in).transpose(1, 2)))   # [BT,c2,65]
        fq, _ = self.fgru(h.transpose(1, 2))                                        # [BT,65,2hf]
        tm, _ = self.tgru(fq.reshape(B, T, 65, 2 * self.hf).permute(0, 2, 1, 3).reshape(B * 65, T, 2 * self.hf))
        tm = tm.reshape(B, 65, T, self.ht).permute(0, 2, 1, 3)                       # [B,T,65,ht]
        ctx = torch.cat([fq.reshape(B, T, 65, 2 * self.hf), tm], -1)                 # [B,T,65,2hf+ht]
        up = torch.nn.functional.interpolate(ctx.reshape(B * T, 65, -1).transpose(1, 2), size=N_BINS,
                                             mode="linear", align_corners=True).transpose(1, 2).reshape(B, T, N_BINS, -1)
        return self.dec(torch.cat([up, x], -1))

    def forward(self, f):
        return self.torch.softmax(self._logits(f), -1)


def build_net(torch, arch, band, **kw):
    if arch == "freq":
        return FreqNet(torch, band, n_out=kw.get("n_out", 5), hf=kw.get("hidden", 40), ht=kw.get("ctx", 16), dec=kw.get("dec", 16))
    if arch in ("full", "full_probe"):
        return FullNet(torch, band, n_out=kw.get("n_out", 5), ch=kw.get("proj", 16), hidden=kw.get("hidden", 64),
                       dec=kw.get("dec", 24), probe=arch == "full_probe", layers=kw.get("layers", 1), bidir=kw.get("bidir", False))
    if arch == "probe":
        return ProbeNet(torch, band, hidden=kw.get("hidden", 64), neigh=kw.get("neigh", 2), n_out=kw.get("n_out", 1), tctx=kw.get("tctx", 0))
    if arch == "probe_roles":
        return ProbeNet(torch, band, hidden=kw.get("hidden", 64), neigh=kw.get("neigh", 2), n_out=kw["n_out"], tctx=kw.get("tctx", 0))
    if arch == "probe_ctx":
        return ProbeCtxNet(torch, band, hidden=kw.get("hidden", 64), neigh=kw.get("neigh", 2), n_out=kw["n_out"],
                           ctx=kw.get("ctx", 64), proj=kw.get("proj", 8), tctx=kw.get("tctx", 0))
    if arch == "conv2048s":
        return ConvNetSplit(torch, band, ch=kw.get("ctx", 24), hidden=kw.get("hidden", 12), n_out=kw.get("n_out", 4),
                            uch=kw.get("uch", 16), uhid=kw.get("uhid", 8), fh=kw.get("tctx", 32) or 32, gh=kw.get("proj", 48),
                            vh=kw.get("dec", 32), tail_stride=kw.get("tail_stride", 4), late=kw.get("late", 0))
    if arch == "conv2048g":
        return ConvNetG(torch, band, ch=kw.get("ctx", 16), hidden=kw.get("hidden", 8), n_out=kw.get("n_out", 5),
                        gh=kw.get("proj", 32), vh=kw.get("dec", 24), fh=kw.get("tctx", 0),   # --tctx doubles as the frequency GRU's width here
                        tail_stride=kw.get("tail_stride", 1))
    if arch == "conv2048":
        return ConvNet(torch, band, ch=kw.get("ctx", 16), hidden=kw.get("hidden", 8), n_out=kw.get("n_out", 5))
    return (TFNet if arch == "tf" else MaskNet)(torch, band, **kw)


def net_is_fine(net):
    return getattr(net, "FINE", False)


def master(torch, mix, rng):
    """Cheap 'mastering': gain, tilt, soft limiter.  mix [B,2,n]."""
    B = mix.shape[0]
    g = 10 ** (torch.empty(B, 1, 1, device=mix.device).uniform_(0, 6) / 20)
    y = mix * g
    return torch.tanh(y * 1.2) / 1.2                              # soft knee near 0.8


def load_split(cache_dir):
    s = json.load(open(os.path.join(cache_dir, "split.json")))["split"]
    return {k: [t for t, v in s.items() if v == k and os.path.exists(os.path.join(cache_dir, t + ".npy"))]
            for k in ("train", "dev", "test")}


def npy_header(path):
    """(shape, dtype, data offset) of a .npy without touching its data."""
    with open(path, "rb") as f:
        version = np.lib.format.read_magic(f)
        shape, _, dtype = (np.lib.format.read_array_header_1_0 if version == (1, 0) else np.lib.format.read_array_header_2_0)(f)
        return shape, dtype, f.tell()


def read_window(path, s, n, slots=None):
    """[G,C,N] .npy -> [len(slots),C,n] for samples s..s+n with plain file reads.  No mmap: on the
    PC's WinBtrfs volume page-ins of a mmapped cache file fault under load (access violation in a
    prefetch thread, the second death of v20)."""
    shape, dtype, off = npy_header(path)
    G, C, N = shape
    slots = range(G) if slots is None else slots
    out = np.zeros((len(slots), C, n), dtype)
    isz = dtype.itemsize
    with open(path, "rb") as f:
        for i, g in enumerate(slots):
            for c in range(C):
                f.seek(off + ((g * C + c) * N + s) * isz)
                out[i, c] = np.frombuffer(f.read(n * isz), dtype)
    return out


def merge_groups(w, merge_idx):
    """[7, 2, n] cached groups -> [G, 2, n] merged (numpy, int16 sums in int32)."""
    return np.stack([w[idx].astype(np.int32).sum(0) for idx in merge_idx]).astype(np.float32)


def expand_slots(win):
    """Teacher caches -> the seven-slot layout: [vocals, rest] or [vocals, drums, bass, other]."""
    if win.shape[0] == len(GROUPS):
        return win
    full = np.zeros((len(GROUPS), 2, win.shape[2]), np.int16)
    if win.shape[0] == 2:
        full[0] = win[0]; full[6] = win[1]
    else:
        full[0] = win[0]; full[2] = win[1]; full[5] = win[2]; full[6] = win[3]
    return full


def batch_windows(torch, cache_dir, tracks, seconds, batch, rng, dev, merge_idx):
    n = int(seconds * SR)
    wavs = []
    for _ in range(batch):
        t = tracks[rng.integers(len(tracks))]
        path = os.path.join(cache_dir, t + ".npy")
        shape = npy_header(path)[0]
        if shape[2] <= n:
            continue
        s = rng.integers(0, shape[2] - n)
        wavs.append(merge_groups(expand_slots(read_window(path, s, n)), merge_idx))
    return torch.as_tensor(np.stack(wavs), device=dev) / 32768         # [B,G,2,n]


ROCK_GTR = ("egdb_", "guitarset_", "ningtr_")       # pilot cache: voice-less guitar tracks (slot 6 only)


def rock_windows(torch, cache_dir, tracks, seconds, batch, rng, dev, merge_idx, vocal_p=0.5, unrelated_p=0.0):
    """Synthetic rock, made per batch from unrelated stems (agy 2026-11-16): drums + bass (+ sometimes "other") of
    one song, a guitar wall from another source, and in half the windows a voice from a third.  The wall is what
    the shipped vocal row mistook for a voice: distorted, mostly double-tracked left/right, as loud as the band.
    -> [B,G,2,n] like batch_windows.  ponytail: one wall recipe (tanh drive, two takes or a 15 ms split); add
    amp/cab responses if the net learns the recipe instead of the guitar."""
    n = int(seconds * SR)
    gtr = [t for t in tracks if t.startswith(ROCK_GTR)]
    band = [t for t in tracks if t.startswith(("musdb_", "nin_", "slakh_", "yt_"))]   # Slakh: every instrument a sampler plays, no voice; yt_: teacher-split songs of the genres the stem sets lack
    voc = [t for t in tracks if t.startswith(("musdb_", "nin_", "vocalset_"))]

    def win(pool, slots):
        for _ in range(8):                                       # a few tries past silence
            path = os.path.join(cache_dir, pool[rng.integers(len(pool))] + ".npy")
            N = npy_header(path)[0][2]
            if N <= n:
                continue
            w = read_window(path, rng.integers(0, N - n), n, slots=slots).astype(np.float32)
            if np.sqrt((w ** 2).mean()) > 30:                    # int16 units, about -60 dBFS
                return w
        return np.zeros((len(slots), 2, n), np.float32)

    def rms(a):
        return float(np.sqrt((a ** 2).mean()) + 1e-6)

    def take():
        t = gtr[rng.integers(len(gtr))]
        g = win([t], (6,))[0].mean(0)                            # mono take
        if not t.startswith("ningtr_") and rng.random() < 0.7:   # clean / amp-sim take -> drive it into a wall
            g = np.tanh(g / rms(g) * rng.uniform(1.5, 12.0)) * rms(g)
        return g

    out = []
    for _ in range(batch):
        full = np.zeros((len(GROUPS), 2, n), np.float32)
        if rng.random() < unrelated_p:
            # any genre: every part from a different song, so the only thing that says "voice" is the voice itself.
            # A third of them carry an instrument folded to the centre (a lead synth, a sax, a solo guitar).
            for slot in (2, 5, 6):
                if rng.random() < 0.85:
                    full[slot] = win(band, (slot,))[0] * 10 ** (rng.uniform(-6, 6) / 20)
            if rng.random() < 0.33:
                lead = win(band + gtr, (6,))[0].mean(0)
                full[6] += np.stack([lead, lead]) * 10 ** (rng.uniform(-3, 6) / 20)
            if rng.random() < vocal_p:
                v = win(voc, (0,))[0]
                if rms(v) > 30:
                    full[0] = v * max(rms(full.sum(0)), 300.0) / rms(v) * 10 ** (rng.uniform(-9, 3) / 20)
            if rng.random() < 0.1:                           # one part alone: a solo guitar, an a-cappella line
                full[:] = 0
                if rng.random() < 0.5:
                    full[6] = win(gtr + band, (6,))[0]
                else:
                    full[0] = win(voc, (0,))[0]
            if np.abs(full).max() == 0:
                full[6] = win(band, (6,))[0]
            full *= 0.7 * 32767 / (np.abs(full.sum(0)).max() + 1e-6)
            out.append(np.stack([full[idx].sum(0) for idx in merge_idx]))
            continue
        b = win(band, (2, 5, 6))
        full[2], full[5] = b[0], b[1]
        if rng.random() < 0.4:
            full[6] = b[2] * 10 ** (rng.uniform(-9, 0) / 20)
        g1 = take()
        r = rng.random()
        if r < 0.5:                                              # two takes, panned apart
            g2 = take(); g2 *= rms(g1) / rms(g2)
            a, c = rng.uniform(0.7, 1.0), rng.uniform(0.0, 0.3)
            wall = np.stack([a * g1 + c * g2, c * g1 + a * g2])
        elif r < 0.7:                                            # one take, 15 ms split
            d = int(0.015 * SR); gd = np.concatenate([np.zeros(d, np.float32), g1[:-d]]) * 10 ** (rng.uniform(-3, 3) / 20)
            wall = np.stack([g1, gd]) if rng.random() < 0.5 else np.stack([gd, g1])
        else:                                                    # centred mono
            wall = np.stack([g1, g1])
        back = rms(full[2] + full[5] + full[6])
        wall *= max(back, 300.0) / rms(wall) * 10 ** (rng.uniform(-3, 6) / 20)
        full[6] += wall
        if rng.random() < vocal_p:
            v = win(voc, (0,))[0]
            if rms(v) > 30:
                full[0] = v * rms(full.sum(0)) / rms(v) * 10 ** (rng.uniform(-9, 0) / 20)
        full *= 0.7 * 32767 / (np.abs(full.sum(0)).max() + 1e-6)
        out.append(np.stack([full[idx].sum(0) for idx in merge_idx]))
    return torch.as_tensor(np.stack(out), device=dev) / 32768


CTL_STRIDE = 1        # --ctl-stride: the net runs every Nth control
LAST = {}             # side outputs of the last targets_and_features call: "ctr" = cells the centre move reads
TARGET_HOP = "mean"   # "mean" = IRM averaged over the control's 4 hops; "single" = the control hop only (aligned with the features)


def targets_and_features(torch, x, rng, augment, fine=False):
    """x [B,G,2,n] group waveforms -> f [B,Tc,257,4], irm [B,Tc,257,G], weight [B,Tc,257], power [B,Tc,257,G]."""
    B, G = x.shape[:2]
    if augment:
        gains = 10 ** (torch.empty(B, G, 1, 1, device=x.device).uniform_(-6, 6) / 20)
        x = x * gains
    mix = x.sum(1)                                                # [B,2,n]
    if augment:
        mix_in = master(torch, mix, rng)
    else:
        mix_in = mix
    X = stft(torch, mix_in)                                       # [B,2,T,257]
    Gs = stft(torch, x)                                           # [B,G,2,T,257]
    P = (Gs.real ** 2 + Gs.imag ** 2).sum(2)                      # [B,G,T,257]
    irm = P / (P.sum(1, keepdim=True) + 1e-9)
    f = features(torch, X[:, 0], X[:, 1])                         # [B,T,257,4]
    T = (f.shape[1] // CONTROL) * CONTROL
    f = f[:, CONTROL - 1:T:CONTROL]                               # the control hop's features
    if fine:
        Xf = stft_fine(torch, mix_in)                             # [B,2,Tf,1025], frame k centred on k*512
        ff = features(torch, Xf[:, 0], Xf[:, 1])[:, 1:]           # frame k+1 ~ the DSP's control k (hop 4k-1 ends at 512k+384)
        n_t = min(ff.shape[1], f.shape[1])
        f = ff[:, :n_t]
        f_cut = n_t
    else:
        f_cut = f.shape[1]
    if TARGET_HOP == "single":
        irm = irm[:, :, CONTROL - 1:T:CONTROL].permute(0, 2, 3, 1)
        Pc = P[:, :, CONTROL - 1:T:CONTROL].permute(0, 2, 3, 1)
    elif TARGET_HOP == "ewmean":                                  # energy-weighted mean over the held hops = ratio of summed powers
        Pc = P[:, :, :T].reshape(B, G, T // CONTROL, CONTROL, N_BINS).sum(3).permute(0, 2, 3, 1)
        irm = Pc / (Pc.sum(-1, keepdim=True) + 1e-9)
    else:
        irm = irm[:, :, :T].reshape(B, G, T // CONTROL, CONTROL, N_BINS).mean(3).permute(0, 2, 3, 1)
        Pc = P[:, :, :T].reshape(B, G, T // CONTROL, CONTROL, N_BINS).mean(3).permute(0, 2, 3, 1)   # [B,Tc,257,G]
    irm, Pc = irm[:, :f_cut], Pc[:, :f_cut]
    # what centre_vocal() can move at all: 200-4000 Hz, the two channels alike (agy 2026-11-16)
    fc = features(torch, X[:, 0], X[:, 1])[:, CONTROL - 1:T:CONTROL][:, :f_cut]
    ctr = (fc[..., 2] > 0.75) & ((fc[..., 0] - fc[..., 1]).abs() < 1.38)          # cos IPD, |ILD| < 6 dB (ln power)
    ctr[..., :2] = False; ctr[..., 43:] = False                                   # 93.75 Hz bins
    LAST["ctr"] = ctr
    if CTL_STRIDE > 1:
        # a net that runs every CTL_STRIDE-th control (the vocal row feeds a 30 ms attack smoother, it need not be
        # computed every 10.7 ms): it sees that control's features and answers for the controls until its next run
        S = CTL_STRIDE; n = (f.shape[1] // S) * S
        f = f[:, S - 1:n:S]
        irm = irm[:, :n].reshape(B, n // S, S, N_BINS, G).mean(2)
        Pc = Pc[:, :n].reshape(B, n // S, S, N_BINS, G).mean(2)
        LAST["ctr"] = ctr[:, :n].reshape(B, n // S, S, N_BINS).float().mean(2) > 0.5
    Pm = Pc.sum(-1)
    weight = torch.clamp(torch.log10(Pm + 1e-9) + 6, 0, 6) / 6    # salience: silent cells count nothing
    return f, irm, weight, Pc


class Roles:
    """Indices of the protected / rear-eligible outputs for a merge config."""

    def __init__(self, names):
        self.names = names
        self.protect = [names.index(n) for n in PROTECT if n in names]
        self.eligible = [names.index(n) for n in ELIGIBLE if n in names]
        self.vocals = names.index("vocals") if "vocals" in names else names.index("lead_vocal")


def rear_eligibility(m, roles):
    """What the DSP may send rear: the eligible masks summed, bounded to 1 (or
    the single eligibility output of a ProbeNet)."""
    if m.shape[-1] == 1:
        return m[..., 0]
    return torch_clamp_sum(m, roles.eligible)


def torch_clamp_sum(m, idx):
    return m[..., idx].sum(-1).clamp(max=1.0)


# Input standardisation (v9).  The probe showed the cells are separable (DEV
# AUC 0.81 on the local spectrum alone) while every mask net produced the same
# eligibility in vocal- and other-owned cells: the nets saw raw log powers
# (-16..+8) through tanh/GRU gates and saturated.  The C runtime standardises
# its features too (hssr_neon.c).  Stats are measured on the first training
# batches, frozen, and saved in the checkpoint.
FEAT_STATS = {"mean": None, "std": None}
DESC_STATS = {"mean": None, "std": None}     # full_probe: the raw features AND the descriptor need their own stats


def standardize(torch, f, stats=FEAT_STATS):
    if stats["mean"] is None:
        return f
    mu = torch.as_tensor(stats["mean"], device=f.device, dtype=f.dtype)
    sd = torch.as_tensor(stats["std"], device=f.device, dtype=f.dtype)
    return (f - mu) / sd


def fit_feat_stats(torch, f, stats=FEAT_STATS):
    """f [B,T,bins,4] -> per-feature mean/std (over batch, time, bins), clamped ±6 at use."""
    flat = f.reshape(-1, f.shape[-1])
    stats["mean"] = flat.mean(0).tolist()
    stats["std"] = (flat.std(0) + 1e-3).tolist()


LOSS_W = {"leak": 3.0, "leakp": 1.0, "missed": 2.0, "vocfp": 0.0}   # overridden by --w-leak/--w-leakp/--w-missed/--w-vocfp
LOSS_MODE = "own"     # "own" = v4 ownership loss on probabilities; "balanced" = v7 (Codex review 2)


def loss_probe(torch, logits, irm, w, roles):
    """One eligibility logit [B,T,257,1]; positives = cells an eligible group owns
    (> 0.6 of the power), negatives = cells a protected group owns; each side
    averaged (the probe's balanced sampling); nothing else."""
    valid = (w > 0.15).float()
    elig_t = irm[..., roles.eligible].sum(-1)
    prot_t = irm[..., roles.protect].sum(-1)
    pos = (elig_t > 0.6).float() * valid
    neg = (prot_t > 0.6).float() * valid
    bce = torch.nn.functional.binary_cross_entropy_with_logits(logits[..., 0], (elig_t > 0.6).float(), reduction="none")
    return (bce * pos).sum() / (pos.sum() + 1.0) + (bce * neg).sum() / (neg.sum() + 1.0)


CE_WEIGHT = "valid"   # "valid" = every audible cell counts once; "salience" = the log-level weight (loud cells matter more, like the DSP metric)
CE_PURITY_BALANCE = False   # astra 7 arm c: pure (max share > 0.8) and mixed cells get equal total weight within every dominant role
CE_LAST = {}                # diagnostics of the last loss_softmax call: weighted target entropy, ce - entropy


def loss_softmax(torch, logits, irm, w, P, roles):
    """astra review 3, point 4: roles as a softmax over fractional stem-power
    targets (the IRMs of a cell sum to 1), soft-target cross-entropy weighted
    by salience.  Eligibility = p_other + p_cymbals, no clamp needed."""
    valid = w * (w > 0.15).float() if CE_WEIGHT == "salience" else (w > 0.15).float()
    if CE_PURITY_BALANCE:
        dom = irm.argmax(-1); pure = (irm.max(-1).values > 0.8)
        total = valid.sum()
        strata = []
        for r in range(irm.shape[-1]):
            for pm in (True, False):
                sel = ((dom == r) & (pure == pm)).float() * valid
                if sel.sum() > 0:
                    strata.append(sel / sel.sum())
        if strata:
            valid = torch.stack(strata).sum(0) * (total / len(strata))
    logp = torch.log_softmax(logits, -1)
    ce = -(irm * logp).sum(-1)
    ent = -(irm * torch.log(irm.clamp(min=1e-9))).sum(-1)
    loss = (ce * valid).sum() / (valid.sum() + 1.0)
    CE_LAST.update(entropy=float((ent * valid).sum() / (valid.sum() + 1.0)), excess=float(loss) - float((ent * valid).sum() / (valid.sum() + 1.0)),
                   logit_std=float(logits.detach().std()))
    return loss


def loss_softmax_ramp(torch, logits, irm, w, P, roles, ramp):
    """astra review 3, point 5: discrimination first (softmax CE), then protection
    ramped in with an explicit retention constraint: vocal energy admitted rear
    in vocal-owned cells (leak) against eligible energy held back in
    eligible-owned cells (missed), both energy-weighted."""
    ce = loss_softmax(torch, logits, irm, w, P, roles)
    m = torch.softmax(logits, -1)
    elig = rear_eligibility(m, roles)
    valid = (w > 0.15).float()
    Pv = P[..., roles.vocals] * (irm[..., roles.vocals] > 0.3).float() * valid
    leak = (Pv * elig).sum() / (Pv.sum() + 1e-9)
    Pp = P[..., roles.protect].sum(-1) * (irm[..., roles.protect].sum(-1) > 0.5).float() * valid
    leak_p = (Pp * elig).sum() / (Pp.sum() + 1e-9)
    missed = 0.0
    for g in roles.eligible:
        Pg = P[..., g] * (irm[..., g] > 0.6).float() * valid
        missed = missed + (Pg * (1 - elig)).sum() / (Pg.sum() + 1e-9)
    missed = missed / max(1, len(roles.eligible))
    # the retention term rides the same ramp: unramped (v20, v24a-c) it alone drove eligibility to 0.8-0.9
    # everywhere for the 5000 pre-ramp steps - every "distillation drift" of 26.09 was this term, not the teacher
    # (v25t, teacher-only with plain CE: 0.34 in vocal-owned cells)
    return ce + ramp * (LOSS_W["leak"] * leak + LOSS_W["leakp"] * leak_p + LOSS_W["missed"] * missed)


def band_pool(torch, dev):
    band = torch.as_tensor(bin_band(), device=dev)
    return torch.zeros(N_BANDS, N_BINS, device=dev).scatter_(0, band[None], torch.ones(1, N_BINS, device=dev))


def loss_presence(torch, pres_logits, irm, w, P, roles, pool):
    """Band-level vocal presence: BCE on 'the band's vocal power share > 0.5',
    weighted by the band's salience so silent bands teach nothing."""
    Pv = torch.einsum("kn,btn->btk", pool, P[..., roles.vocals])
    Pt = torch.einsum("kn,btn->btk", pool, P.sum(-1)) + 1e-9
    valid = (torch.clamp(torch.log10(Pt) + 6, 0, 6) / 6 > 0.15).float()
    bce = torch.nn.functional.binary_cross_entropy_with_logits(pres_logits, (Pv / Pt > 0.5).float(), reduction="none")
    return (bce * valid).sum() / (valid.sum() + 1.0)


def loss_teacher_vocal(torch, logits, irm, w, roles):
    """Teacher songs, 'vocal' mode: the student's vocal probability against the teacher's vocal
    power fraction in EVERY audible cell (soft BCE, salience-weighted).  htdemucs is a 40 M-param
    separator that reaches at the car's STFT what none of our nets can fit even on TRAIN (train AUC =
    DEV AUC ~0.8 for all of them, v22 included): it supplies the sharp cross-spectrum voice evidence
    over 220 h of real masters; the roles other than vocals still come from MoisesDB only."""
    p = torch.softmax(logits, -1)[..., roles.vocals].clamp(1e-4, 1 - 1e-4)
    valid = w * (w > 0.15).float()
    bce = torch.nn.functional.binary_cross_entropy(p, irm[..., roles.vocals], reduction="none")
    return (bce * valid).sum() / (valid.sum() + 1.0)


def loss_teacher_elig(torch, logits, irm, w, roles, bce_w=0.2):
    """astra review 6: distil the rendered quantity.  The student's eligibility (p_other) against the
    teacher's other-share: Huber on the amplitudes sqrt(e) (what multiplies the audio) + a small BCE,
    every audible cell, salience-weighted."""
    io = roles.names.index("other")
    e_hat = torch.softmax(logits, -1)[..., io]
    e_t = irm[..., io]
    valid = w * (w > 0.15).float()
    h = torch.nn.functional.smooth_l1_loss(e_hat.clamp(min=1e-6).sqrt(), e_t.clamp(min=1e-6).sqrt(), reduction="none", beta=0.1)
    b = torch.nn.functional.binary_cross_entropy(e_hat.clamp(1e-4, 1 - 1e-4), e_t, reduction="none")
    return ((h + bce_w * b) * valid).sum() / (valid.sum() + 1.0)


def score_auc(torch, positive, negative, with_ties=False):
    """Exact ROC AUC: P(pos>neg)+0.5 P(tie), without sampling or RNG changes."""
    if not len(positive) or not len(negative):
        return (float("nan"), float("nan")) if with_ties else float("nan")
    scores = torch.cat([positive, negative])
    if not bool(torch.isfinite(scores).all()):
        return (float("nan"), float("nan")) if with_ties else float("nan")
    values, inverse = torch.unique(scores, sorted=True, return_inverse=True)
    p = torch.bincount(inverse[:len(positive)], minlength=len(values)).to(torch.float64)
    n = torch.bincount(inverse[len(positive):], minlength=len(values)).to(torch.float64)
    denom = float(len(positive)) * float(len(negative))
    tied = (p * n).sum()
    auc = float((p * (torch.cumsum(n, 0) - n)).sum() / denom + 0.5 * tied / denom)
    return (auc, float(tied / denom)) if with_ties else auc


def dev_auc_vo(torch, score, irm, w, roles):
    """The probe's AUC: vocal-owned vs other-owned cells on the eligibility score."""
    valid = w > 0.15
    io = roles.names.index("other")
    pos = score[(irm[..., io] > 0.6) & valid]
    neg = score[(irm[..., roles.vocals] > 0.6) & valid]
    return score_auc(torch, pos, neg)


def dev_auc(torch, logits, irm, w, roles):
    """AUC of the eligibility logit, eligible-owned vs protected-owned cells."""
    valid = w > 0.15
    sc = logits[..., 0] if logits.shape[-1] == 1 else rear_eligibility(torch.softmax(logits, -1), roles)
    pos = sc[(irm[..., roles.eligible].sum(-1) > 0.6) & valid]
    neg = sc[(irm[..., roles.protect].sum(-1) > 0.6) & valid]
    return score_auc(torch, pos, neg)


def loss_balanced(torch, logits, irm, w, P, roles, ramp):
    """v7 (Codex review 2): per-output BCE-with-logits on CONFIDENT cells only
    (owned > 0.6 = positive, < 0.2 = negative), positives and negatives of every
    output normalised separately so the sparse eligible cells weigh as much as
    the plentiful protected ones; a soft regression on the ambiguous cells at
    low weight; silent cells excluded by a validity mask.  The contamination
    penalty (vocal energy admitted rear in vocal-owned cells) is ramped in by
    `ramp` (0..1) only after support is established."""
    valid = (w > 0.15).float()
    bce = torch.nn.functional.binary_cross_entropy_with_logits(logits, irm, reduction="none")   # [B,T,257,G]
    total = 0.0
    for g in range(irm.shape[-1]):
        pos = (irm[..., g] > 0.6).float() * valid
        neg = (irm[..., g] < 0.2).float() * valid
        total = total + (bce[..., g] * pos).sum() / (pos.sum() + 1.0) + (bce[..., g] * neg).sum() / (neg.sum() + 1.0)
    amb = ((irm > 0.2) & (irm < 0.6)).float() * valid[..., None]
    total = total + 0.25 * (bce * amb).sum() / (amb.sum() + 1.0)
    m = torch.sigmoid(logits)
    elig = rear_eligibility(m, roles)
    Pv = P[..., roles.vocals] * (irm[..., roles.vocals] > 0.3).float() * valid
    leak = (Pv * elig).sum() / (Pv.sum() + 1e-9)
    smooth = (m[:, 1:] - m[:, :-1]).abs().mean(-1)
    return total / irm.shape[-1] + ramp * LOSS_W["leak"] * leak + 0.05 * (smooth * valid[:, 1:]).sum() / (valid[:, 1:].sum() + 1e-9)


def loss_vocrow(torch, logits, irm, w, roles, ctr=None):
    """Fine-tune of the shipped net: the vocal row alone learns from the data, balanced like loss_balanced
    (owned > 0.6 and absent < 0.2 weigh the same, so a "voice" on a guitar costs as much as a missed voice);
    the other rows are held by the --pin-w term in train()."""
    valid = (w > 0.15).float()
    t = irm[..., roles.vocals]
    bce = torch.nn.functional.binary_cross_entropy_with_logits(logits[..., roles.vocals], t, reduction="none")
    pos, neg = (t > 0.6).float() * valid, (t < 0.2).float() * valid
    if ctr is not None:
        neg = neg * (1.0 + ctr.float())              # a "voice" on a centred instrument is the one the centre move acts on
    amb = ((t >= 0.2) & (t <= 0.6)).float() * valid
    return ((bce * pos).sum() / (pos.sum() + 1.0) + (bce * neg).sum() / (neg.sum() + 1.0) +
            0.25 * (bce * amb).sum() / (amb.sum() + 1.0))


def loss_fn(torch, m, irm, w, P, roles, soft=None):
    """Asymmetric BCE on the ideal ratio masks (protected cells 4x) + a leak term on
    the vocal ENERGY the eligible masks would admit rear, normalised per frame so
    quiet vocal passages (consonants, breath) matter as much as loud ones
    (Codex review 2026-09-25) + temporal smoothness."""
    protect = irm[..., roles.protect].sum(-1)
    tgt = irm if soft is None else soft          # --temp: warm targets for the BCE only; ownership tests stay on the true shares
    bce = -(tgt * torch.log(m + 1e-6) + (1 - tgt) * torch.log(1 - m + 1e-6))
    per_cell = bce.mean(-1) * (1 + 3 * protect)
    elig = rear_eligibility(m, roles)                              # [B,T,257]
    # v4: placement is decided where a source DOMINATES a cell.  Vocal bleed
    # sits in nearly every cell at 93.75 Hz bins, so an energy-accounting leak
    # over all cells punished eligibility everywhere and the net protected
    # everything (v2 0.016, v3 0.047 of "other" admitted).  Leak = vocal energy
    # admitted rear in cells the voice owns (share > 0.3), per frame; missed
    # support = eligible energy held back in cells an eligible group owns (> 0.6).
    Pv = P[..., roles.vocals] * (irm[..., roles.vocals] > 0.3).float()
    frame_voc = Pv.sum(-1)                                         # [B,T]
    active = (frame_voc > 1e-4 * P.sum(-1).sum(-1).mean()).float()
    leak_frame = (Pv * elig).sum(-1) / (frame_voc + 1e-9)
    leak = (leak_frame * active).sum() / (active.sum() + 1e-9)
    Pp = P[..., roles.protect].sum(-1) * (irm[..., roles.protect].sum(-1) > 0.5).float()
    leak_p = (Pp * elig).sum() / (Pp.sum() + 1e-9)
    missed = 0.0
    for g in roles.eligible:
        Pg = P[..., g] * (irm[..., g] > 0.6).float()
        missed = missed + (Pg * (1 - elig)).sum() / (Pg.sum() + 1e-9)
    missed = missed / max(1, len(roles.eligible))
    # 2026-11-15: the vocal posterior ran 0.5-0.7 on distorted guitars (nothing punished it), so the
    # centre move took them.  False positive = vocal posterior, energy-weighted, in cells an eligible
    # group owns (> 0.6).  Weight 0 = the shipped net's loss.
    Po = sum(P[..., g] * (irm[..., g] > 0.6).float() for g in roles.eligible)
    vocfp = (Po * m[..., roles.vocals]).sum() / (Po.sum() + 1e-9)
    smooth = (m[:, 1:] - m[:, :-1]).abs().mean(-1)
    core = ((per_cell * w).sum() / (w.sum() + 1e-9) + LOSS_W["leak"] * leak +
            LOSS_W["leakp"] * leak_p + LOSS_W["missed"] * missed + LOSS_W["vocfp"] * vocfp)
    return core + 0.05 * (smooth * w[:, 1:]).sum() / (w[:, 1:].sum() + 1e-9)


def mask_space_metrics(torch, m, irm, w, P, roles):
    """vocal_to_rear = per-frame-normalised vocal energy admitted rear (the leak);
    *_kept_rear = share of that group's energy the eligible masks keep for the rear."""
    elig = rear_eligibility(m, roles)
    Pv = P[..., roles.vocals]; fv = Pv.sum(-1); act = (fv > 1e-4 * P.sum(-1).sum(-1).mean()).float()
    out = {"vocal_to_rear": float((((Pv * elig).sum(-1) / (fv + 1e-9)) * act).sum() / (act.sum() + 1e-9))}
    for name in roles.names:
        if name == "vocals":
            continue
        Pg = P[..., roles.names.index(name)]
        out[f"{name}_to_rear"] = float((Pg * elig).sum() / (Pg.sum() + 1e-9))
    # dominant-cell versions (what the stem harness measures: cells a stem owns)
    Pv = P[..., roles.vocals] * (irm[..., roles.vocals] > 0.5).float()
    out["vocal_own_to_rear"] = float((Pv * elig).sum() / (Pv.sum() + 1e-9))
    for g in roles.eligible:
        Pg = P[..., g] * (irm[..., g] > 0.6).float()
        out[f"{roles.names[g]}_own_to_rear"] = float((Pg * elig).sum() / (Pg.sum() + 1e-9))
    if m.shape[-1] == irm.shape[-1]:
        # the centre move reads the vocal posterior: where the voice owns the cell and where an eligible group does
        out["voc_on_voc"] = float((Pv * m[..., roles.vocals]).sum() / (Pv.sum() + 1e-9))
        Po = sum(P[..., g] * (irm[..., g] > 0.6).float() for g in roles.eligible)
        out["voc_on_other"] = float((Po * m[..., roles.vocals]).sum() / (Po.sum() + 1e-9))
        if LAST.get("ctr") is not None and LAST["ctr"].shape == Po.shape:
            c = LAST["ctr"].float()
            if float((Pv * c).sum()) > 0:
                out["voc_on_voc_ctr"] = float((Pv * c * m[..., roles.vocals]).sum() / ((Pv * c).sum() + 1e-9))
            if float((Po * c).sum()) > 0:
                out["voc_on_other_ctr"] = float((Po * c * m[..., roles.vocals]).sum() / ((Po * c).sum() + 1e-9))
        out["irm_mae"] = float(((m - irm).abs().mean(-1) * w).sum() / (w.sum() + 1e-9))
    else:
        out["irm_mae"] = float(((elig - irm[..., roles.eligible].sum(-1)).abs() * w).sum() / (w.sum() + 1e-9))
    return out


def prefetch(make_batch, depth=3):
    """Prepare the next batches on worker threads while the GPU trains on this one
    (the mmap reads and the numpy merge dominate a step otherwise)."""
    from concurrent.futures import ThreadPoolExecutor
    ex = ThreadPoolExecutor(depth)
    pending = [ex.submit(make_batch) for _ in range(depth)]
    while True:
        fut = pending.pop(0)
        pending.append(ex.submit(make_batch))
        yield fut.result()


def train(a):
    torch = _torch()
    dev = "cuda" if torch.cuda.is_available() else "cpu"
    torch.manual_seed(a.seed)
    rng = np.random.default_rng(a.seed)
    split = load_split(a.cache)
    names, merge_idx = parse_merge(a.merge)
    roles = Roles(names)
    print(f"device {dev}; train {len(split['train'])} dev {len(split['dev'])} songs; outputs {names}; "
          f"protect {[names[i] for i in roles.protect]} eligible {[names[i] for i in roles.eligible]}", flush=True)
    net = build_net(torch, a.arch, bin_band(), ctx=a.ctx, proj=a.proj, hidden=a.hidden, n_out=len(names), neigh=a.neigh, tctx=a.tctx, dec=a.dec,
                    layers=a.layers, bidir=a.bidir, tail_stride=a.tail_stride, uch=a.uch, uhid=a.uhid, late=a.decide_late).to(dev)
    net.softmax_out = LOSS_MODE in ("softmax", "softmax_ramp")
    if a.init:
        ck0 = torch.load(a.init, map_location=dev)
        missing = net.modules.load_state_dict(ck0["state"], strict=a.arch not in ("conv2048g", "conv2048s"))   # these take a conv2048 body; their own parts start at zero effect
        if a.arch in ("conv2048g", "conv2048s") and missing.unexpected_keys:
            raise SystemExit(f"--init has keys this net lacks: {missing.unexpected_keys}")
        if ck0.get("feat_stats"):
            FEAT_STATS.update(ck0["feat_stats"])
        if ck0.get("desc_stats"):
            DESC_STATS.update(ck0["desc_stats"])
        print(f"warm start from {a.init} (step {ck0.get('step')})", flush=True)
    n_par = sum(p.numel() for p in net.parameters())
    n_in = 4 * (1 + 2 * a.neigh) + a.proj + 1
    if hasattr(net, "macs"):
        macs = net.macs
    elif a.arch in ("probe", "probe_roles", "probe_ctx"):
        n_in = (2 * a.neigh + 1 + 1 + 2 + 1) * (1 + a.tctx) + (a.proj if a.arch == "probe_ctx" else 0)
        macs = N_BINS * (n_in * a.hidden + a.hidden * a.hidden + a.hidden * (1 if a.arch == "probe" else len(names)))
        if a.arch == "probe_ctx":
            macs += 3 * (N_BANDS * 5 * a.ctx + a.ctx * a.ctx) + a.ctx * N_BANDS * a.proj
    elif a.arch in ("conv2048", "conv2048g", "conv2048s"):
        ch, hd = a.ctx, a.hidden
        macs = N_BINS * (8 * 4 * ch + 2 * 5 * ch * ch + 3 * (ch * hd + hd * hd) + (ch + hd) * len(names))
        if a.arch == "conv2048g":
            fh = a.tctx
            macs += (3 * (16 * (2 * fh if fh else ch) * a.proj + a.proj * a.proj) + N_BINS * ((ch + hd + a.proj + 2 * fh) * a.dec + a.dec)
                     + N_BINS * 2 * 3 * ((ch + hd) * fh + fh * fh))
        elif a.arch == "conv2048s":
            u = a.uch + a.uhid if a.uch else ch + hd
            room = N_BINS * (32 * a.uch + 10 * a.uch ** 2 + 3 * (a.uch * a.uhid + a.uhid ** 2) + (ch + hd) * u) if a.uch else 0
            pool_in = 6 * 2 * a.tctx + 10 * u
            tail = (room + net.FB * 2 * 3 * (u * a.tctx + a.tctx ** 2) +
                    3 * (pool_in * a.proj + a.proj ** 2) +
                    net.MB * ((u + 2 * a.tctx + a.proj + (u if a.decide_late else 0)) * a.dec + a.dec + u))
            macs += tail / a.tail_stride
    elif a.arch == "tf":
        macs = (3 * (N_BANDS * 5 * a.ctx + a.ctx * a.ctx) + a.ctx * N_BANDS * a.proj +
                N_BINS * (n_in * 24 + 2 * 3 * (24 * a.hidden + a.hidden ** 2) + 3 * (2 * a.hidden * a.hidden + a.hidden ** 2)
                          + 3 * a.hidden * len(names)))
    else:
        macs = (3 * (N_BANDS * 5 * a.ctx + a.ctx * a.ctx) + a.ctx * N_BANDS * a.proj +
                N_BINS * (n_in * a.hidden + a.hidden * len(names)))
    print(f"params {n_par}, ~{macs} MAC per control = {macs * SR / HOP / CONTROL / 1e6:.1f} M MAC/s", flush=True)
    opt = torch.optim.AdamW(net.parameters(), lr=a.lr, weight_decay=a.weight_decay)
    _GN = []
    pool = band_pool(torch, dev)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, a.steps)
    if a.init and a.start_step:                       # crash-restart (the PC's GPU/driver dies mid-run): continue the schedule
        ck0 = torch.load(a.init, map_location=dev)
        if ck0.get("opt"):
            opt.load_state_dict(ck0["opt"])
        for _ in range(a.start_step):
            sched.step()
        print(f"resuming at step {a.start_step}", flush=True)
    vteach, vteach_stride, vteach_stats = None, 1, None
    if a.voc_teacher:                                 # distill: the vocal row's teacher, any conv2048g checkpoint
        ckv = torch.load(a.voc_teacher, map_location=dev)
        vteach_stride = int(ckv.get("ctl_stride", 1))
        vteach = build_net(torch, ckv["arch"], bin_band(), ctx=ckv["ctx"], proj=ckv["proj"], hidden=ckv["hidden"], n_out=len(names),
                           tctx=ckv.get("tctx", 0), dec=ckv.get("dec", 24)).to(dev)
        vteach.modules.load_state_dict(ckv["state"]); vteach.modules.eval()
        vteach_stats = ckv["feat_stats"]             # its own standardisation, not the student's (FEAT_STATS is one global)
        for q in vteach.parameters():
            q.requires_grad_(False)
    ref = None
    if a.pin_w > 0:                                   # the warm-start net, frozen, as its own teacher
        ref = build_net(torch, a.arch, bin_band(), ctx=a.ctx, proj=a.proj, hidden=a.hidden, n_out=len(names), neigh=a.neigh,
                        tctx=a.tctx, dec=a.dec, layers=a.layers, bidir=a.bidir, tail_stride=a.tail_stride).to(dev)
        ref.modules.load_state_dict(torch.load(a.init, map_location=dev)["state"], strict=a.arch != "conv2048g"); ref.modules.eval()
        for q in ref.parameters():
            q.requires_grad_(False)
    gdev = [t for t in split["dev"] if t.startswith(("guitarset_", "egdb_"))]     # pilot cache: voice-less guitar "songs"
    sdev = [t for t in split["dev"] if t not in gdev]
    os.makedirs(a.out, exist_ok=True)
    best = 1e9
    if a.init and a.start_step:
        best = torch.load(a.init, map_location="cpu").get("best", 1e9)
    t0 = time.time()
    n_rock = int(round(a.batch * a.rock_frac))
    full_songs = [t for t in split["train"] if t.startswith(("musdb_", "nin_", "yt_"))] if n_rock else split["train"]
    slakh = [t for t in split["train"] if t.startswith("slakh_")]
    if n_rock and slakh:                                # whole instrumental pieces of any style: about a third of the real songs
        full_songs = full_songs * max(1, round(2 * len(slakh) / max(1, len(full_songs)))) + slakh

    def make_batch():
        x = batch_windows(torch, a.cache, full_songs, a.seconds, a.batch - n_rock, rng, "cpu", merge_idx)
        return torch.cat([x, rock_windows(torch, a.cache, split["train"], a.seconds, n_rock, rng, "cpu", merge_idx,
                                          unrelated_p=a.unrelated_p)]) if n_rock else x
    batches = prefetch(make_batch, depth=a.loaders)
    rock_dev = None
    if a.rock_dev and os.path.exists(a.rock_dev):       # the frozen validation windows: the same for every net ever compared
        rock_dev = tuple(x.to(dev) for x in torch.load(a.rock_dev))
    elif any(t.startswith(ROCK_GTR) for t in split["dev"]):          # fixed for the run and across runs: 24 walls without a voice, 24 with
        rd = np.random.default_rng(20261116)
        rock_dev = (rock_windows(torch, a.cache, split["dev"], a.seconds, 24, rd, dev, merge_idx, vocal_p=0.0),
                    rock_windows(torch, a.cache, split["dev"], a.seconds, 24, rd, dev, merge_idx, vocal_p=1.0),
                    rock_windows(torch, a.cache, split["dev"], a.seconds, 24, rd, dev, merge_idx, vocal_p=0.0, unrelated_p=1.0),
                    rock_windows(torch, a.cache, split["dev"], a.seconds, 24, rd, dev, merge_idx, vocal_p=1.0, unrelated_p=1.0))
    if a.rock_dev and rock_dev and not os.path.exists(a.rock_dev):
        torch.save(tuple(x.cpu() for x in rock_dev), a.rock_dev)
    teacher = None
    if a.teacher_cache and a.teacher_only:
        # diagnostic: train on the teacher's labels ALONE (softmax CE everywhere), evaluate on MoisesDB DEV.
        # If this alone puts 0.8 eligibility into truth-vocal cells, the teacher's labels at the car's STFT
        # systematically call those cells "other" and role distillation is biased for this target.
        t_tracks = sorted(f[:-4] for f in os.listdir(a.teacher_cache)
                          if f.endswith(".npy") and os.path.exists(os.path.join(a.teacher_cache, f[:-4] + ".json")))
        if a.teacher_songs:
            t_tracks = t_tracks[:a.teacher_songs]
        batches = prefetch(lambda: batch_windows(torch, a.teacher_cache, t_tracks, a.seconds, a.batch, rng, "cpu", merge_idx))
        print(f"TEACHER-ONLY training on {len(t_tracks)} songs from {a.teacher_cache}", flush=True)
        if a.eval_on_train:                                  # the overfit test: can the student COMMIT on songs it memorises?
            split["dev"] = [os.path.join(a.teacher_cache, t + ".npy") for t in t_tracks]
    elif a.teacher_cache:
        # astra review 4, point 3: real masters through htdemucs_ft, protection-only. Only the cells the
        # teacher calls vocal with share > 0.9 (94 % precise vs real stems) carry a target; the rest of the
        # song is masked out of the loss, so teacher silence never becomes rear permission.
        # the .json is written after the .npy: a song without it is still being written by the teacher
        # (mmap of a growing file = access violation in c10.dll, v20's first death)
        t_tracks = sorted(f[:-4] for f in os.listdir(a.teacher_cache)
                          if f.endswith(".npy") and os.path.exists(os.path.join(a.teacher_cache, f[:-4] + ".json")))
        teacher = prefetch(lambda: batch_windows(torch, a.teacher_cache, t_tracks, a.seconds, a.batch, rng, "cpu", merge_idx))
        print(f"teacher songs {len(t_tracks)} from {a.teacher_cache}, every {a.teacher_every} steps at weight {a.w_teacher}", flush=True)
    if FEAT_STATS["mean"] is None:
        with torch.no_grad():                             # feature statistics from 8 batches, then frozen
            fs = [targets_and_features(torch, next(batches).to(dev), rng, augment=True, fine=net_is_fine(net))[0] for _ in range(8)]
            fs = torch.cat(fs)
            fit_feat_stats(torch, probe_descriptor(torch, fs, net.neigh) if isinstance(net, (ProbeNet, ProbeCtxNet)) else fs)
            if a.arch in ("full_probe", "freq"):
                fit_feat_stats(torch, probe_descriptor(torch, fs, 2), DESC_STATS)
    print("feature mean", [round(v, 2) for v in FEAT_STATS["mean"]], "std", [round(v, 2) for v in FEAT_STATS["std"]], flush=True)
    for step in range(a.start_step + 1, a.steps + 1):
        x = next(batches).to(dev)          # synchronous: the prefetch thread's array must not be reused mid-copy
        with torch.no_grad():
            f, irm, w, P = targets_and_features(torch, x, rng, augment=not a.no_augment, fine=net_is_fine(net))
        if LOSS_MODE == "vocsplit":
            # conv2048s: the trunk is net c and is not trained; the vocal room learns its run rows against the stems'
            # share averaged over the controls a run answers for (the ruler the separate vocal nets were trained on)
            # and, at --w-teacher, the large vocal net's row for the same run.
            # Two corrections after S1 (agy, 2026-11-16).  The loss is taken on bins 0..MB-1 only: above them the
            # row has no tail, the engine does not read it, and asking for it sent unsolvable gradients into the
            # room.  And each run is scored against the controls its row is USED for (held: the run's control and
            # the S-1 after it), not the S controls that ended at the run: that target sat 3 controls (32 ms)
            # behind the use.  It is the ruler evaluate() and genre_eval.py --held score on.
            S, T = net.tail_stride, f.shape[1]
            with torch.no_grad():
                fz = standardize(torch, f).clamp(-6, 6)
                xr, tr, _ = net.trunk(fz)
            z = hold_rows(torch, net.vocal_runs(fz, xr, tr), S, T)[:, S - 1:]               # [B,T-S+1,MB], every control with a row
            t_r = irm[:, S - 1:, :net.MB, roles.vocals]
            w_r, c_r = w[:, S - 1:, :net.MB], LAST["ctr"][:, S - 1:, :net.MB]
            if a.decide_late > 0:
                # The buffer used for the answer itself (owner, 2026-11-16: "can't we always look ahead?"): the row
                # given at control t is about control t - K, so the net has heard K controls past the moment it
                # judges.  The engine then needs K controls of look-ahead on top of what the pipeline's own lag takes.
                K = a.decide_late
                z, t_r, w_r, c_r = z[:, K:], t_r[:, :-K], w_r[:, :-K], c_r[:, :-K]
            valid = (w_r > 0.15).float()
            bce = torch.nn.functional.binary_cross_entropy_with_logits
            b0 = bce(z, t_r, reduction="none")
            pos, neg = (t_r > 0.6).float() * valid, (t_r < 0.2).float() * valid * (1.0 + c_r.float())
            amb = ((t_r >= 0.2) & (t_r <= 0.6)).float() * valid
            loss = (b0 * pos).sum() / (pos.sum() + 1.0) + (b0 * neg).sum() / (neg.sum() + 1.0) + 0.25 * (b0 * amb).sum() / (amb.sum() + 1.0)
            if vteach is not None:                    # a teacher's row, held the same way; nothing before its own first run
                with torch.no_grad():
                    mine = dict(FEAT_STATS); FEAT_STATS.update(vteach_stats)
                    try:
                        zt = vteach._logits(f[:, vteach_stride - 1::vteach_stride])[..., :net.MB, roles.vocals]
                    finally:
                        FEAT_STATS.update(mine)
                    tv = torch.sigmoid(hold_rows(torch, zt, vteach_stride, T))[:, S - 1:]
                    tm_ = (torch.arange(S - 1, T, device=z.device) >= vteach_stride - 1).to(z.dtype).reshape(1, -1, 1)
                ent = -(tv * torch.log(tv + 1e-6) + (1 - tv) * torch.log(1 - tv + 1e-6))
                loss = (1 - a.w_teacher) * loss + a.w_teacher * ((bce(z, tv, reduction="none") - ent) * w_r * tm_).sum() / ((w_r * tm_).sum() + 1e-9)
        elif LOSS_MODE == "distill":
            # One student, two teachers, with a temperature (owner, 2026-11-16).  Rows 1..3 follow net c (the --init
            # net, frozen: what may go behind stays what the DSP was tuned at); the vocal row follows the large vocal
            # net (--voc-teacher) and, at half weight each, the stems.  Teachers and student are read through
            # logit / T, the loss scaled by T^2; evaluation and the car read the plain logits.
            lg = net._logits(f)
            Tm = a.temp
            keep = [i for i in range(lg.shape[-1]) if i != roles.vocals]
            kw = torch.tensor([a.pin_other if i in roles.eligible else a.pin_w for i in keep], device=lg.device)
            with torch.no_grad():
                tgt = torch.sigmoid(ref._logits(f)[..., keep] / Tm)
                Sv = vteach_stride
                mine = dict(FEAT_STATS); FEAT_STATS.update(vteach_stats)
                try:
                    zv = vteach._logits(f[:, Sv - 1::Sv])[..., roles.vocals]
                finally:
                    FEAT_STATS.update(mine)
                tv = torch.sigmoid(hold_rows(torch, zv, Sv, f.shape[1]) / Tm)
            bce = torch.nn.functional.binary_cross_entropy_with_logits
            ent = lambda q: -(q * torch.log(q + 1e-6) + (1 - q) * torch.log(1 - q + 1e-6))                 # zero at the teacher
            pin = (((bce(lg[..., keep] / Tm, tgt, reduction="none") - ent(tgt)) * kw).sum(-1) * w).sum() / (w.sum() + 1e-9)
            dv = ((bce(lg[..., roles.vocals] / Tm, tv, reduction="none") - ent(tv)) * w).sum() / (w.sum() + 1e-9)
            loss = Tm * Tm * (pin + a.w_teacher * dv) + (1 - a.w_teacher) * loss_vocrow(torch, lg, irm, w, roles, LAST.get("ctr"))
        elif LOSS_MODE == "vocrow":
            lg = net._logits(f)
            loss = loss_vocrow(torch, lg, irm, w, roles, LAST.get("ctr"))
            if ref is not None:                      # output preservation: every other row stays the shipped net's
                keep = [i for i in range(lg.shape[-1]) if i != roles.vocals]
                kw = torch.tensor([a.pin_other if i in roles.eligible else a.pin_w for i in keep], device=lg.device)   # the rear reads the eligible row alone
                with torch.no_grad():
                    tgt = torch.sigmoid(ref._logits(f)[..., keep])
                pin = torch.nn.functional.binary_cross_entropy_with_logits(lg[..., keep], tgt, reduction="none")
                ent = -(tgt * torch.log(tgt + 1e-6) + (1 - tgt) * torch.log(1 - tgt + 1e-6))            # zero at the shipped net
                loss = loss + ((((pin - ent) * kw).sum(-1)) * w).sum() / (w.sum() + 1e-9)
        elif LOSS_MODE == "probe":
            loss = loss_probe(torch, net._logits(f), irm, w, roles)
        elif LOSS_MODE == "softmax":
            loss = loss_softmax(torch, net._logits(f), irm, w, P, roles)
        elif LOSS_MODE == "softmax_ramp":
            ramp = min(1.0, max(0.0, (step - a.ramp_start) / max(1, a.ramp_steps)))
            loss = loss_softmax_ramp(torch, net._logits(f), irm, w, P, roles, ramp)
        elif LOSS_MODE == "balanced":
            logits = net._logits(f)
            ramp = min(1.0, max(0.0, (step - a.ramp_start) / max(1, a.ramp_steps)))
            loss = loss_balanced(torch, logits, irm, w, P, roles, ramp)
        else:
            if a.temp != 1.0:
                # distillation temperature on real stems: targets warmed (shares ** 1/T, renormalised), the student read
                # through logits / T; evaluation and the car read the plain logits, i.e. sharper than it was trained
                soft = irm.clamp_min(1e-9) ** (1.0 / a.temp)
                soft = soft / soft.sum(-1, keepdim=True)
                loss = loss_fn(torch, torch.sigmoid(net._logits(f) / a.temp), irm, w, P, roles, soft=soft)
            else:
                loss = loss_fn(torch, net.forward(f), irm, w, P, roles)
        if getattr(net, "last_presence", None) is not None and a.w_pres > 0:
            loss = loss + a.w_pres * loss_presence(torch, net.last_presence, irm, w, P, roles, pool)
        if teacher is not None and step % a.teacher_every == 0:
            xt = next(teacher).to(dev)
            with torch.no_grad():
                ft, irm_t, wt, Pt = targets_and_features(torch, xt, rng, augment=True, fine=net_is_fine(net))
            if a.teacher_mode == "vocal":
                loss = loss + a.w_teacher * loss_teacher_vocal(torch, net._logits(ft), irm_t, wt, roles)
            elif a.teacher_mode == "elig":                    # astra 6: eligibility directly + 0.1 x role CE on confident cells
                lg_t = net._logits(ft)
                wc = wt * (irm_t.max(-1).values > a.teacher_conf).float()
                loss = loss + a.w_teacher * (loss_teacher_elig(torch, lg_t, irm_t, wt, roles) + 0.1 * loss_softmax(torch, lg_t, irm_t, wc, Pt, roles))
            elif a.teacher_mode == "roles":                   # four-stem teacher: the full softmax target (cymbals fold into drum_core)
                # only where the teacher is confident: its "other" is a residual (master - stems) that carries the
                # leakage of every source, so unconfident cells teach "other is everywhere" (v20 / v24: eligibility
                # 0.8-0.9 in vocal-owned cells from step 250)
                wt = wt * (irm_t.max(-1).values > a.teacher_conf).float()
                if a.teacher_balance:
                    # a real master is mostly instrumental cells: unbalanced, the teacher adds a flood of "other"
                    # positives and shifts the class prior (v24b: eligibility 0.8-0.9 in vocal-owned DEV cells even
                    # with the confidence mask).  Give every role the same total weight per batch.
                    dom = irm_t.argmax(-1)
                    for r in range(irm_t.shape[-1]):
                        sel = (dom == r).float() * wt
                        tot = sel.sum()
                        if tot > 0:
                            wt = wt * (1 - (dom == r).float()) + sel / tot * (wt.sum() / irm_t.shape[-1])
                loss = loss + a.w_teacher * loss_softmax(torch, net._logits(ft), irm_t, wt, Pt, roles)
            else:
                wt = wt * (irm_t[..., roles.vocals] > 0.9).float()          # protection-only: confident-vocal cells
                loss = loss + a.w_teacher * loss_softmax(torch, net._logits(ft), irm_t, wt, Pt, roles)
            if getattr(net, "last_presence", None) is not None and a.w_pres > 0:
                loss = loss + a.w_teacher * a.w_pres * loss_presence(torch, net.last_presence, irm_t, wt, Pt, roles, pool)
        opt.zero_grad(); loss.backward()
        if a.train_parts:                            # conv2048: parts not named keep the warm-start weights exactly
            on = set(a.train_parts.split(","))
            for name, mod in (("c1", net.c1), ("c2", net.c2), ("c3", net.c3), ("gru", net.time), ("head", net.head),
                              ("ggru", getattr(net, "ggru", None)), ("voc", getattr(net, "voc", None)), ("fgru", getattr(net, "fgru", None))):
                if mod is not None and name not in on:
                    for q in mod.parameters():
                        if q.grad is not None:
                            q.grad.zero_()
        if a.only_vocal_head:                        # everything but the vocal row of the head stays the shipped net, bit for bit
            for q in net.parameters():
                if q is net.head.weight or q is net.head.bias:
                    keep = torch.zeros_like(q); keep[roles.vocals] = 1.0
                    q.grad *= keep
                elif q.grad is not None:
                    q.grad.zero_()
        gnorm = float(torch.nn.utils.clip_grad_norm_(net.parameters(), 2.0))
        _GN.append(gnorm)
        opt.step(); sched.step()
        if step % a.eval_every == 0 or step == a.steps:
            import gc; gc.collect()                       # the PC ran out of host RAM mid-run (54 GB working set, cause unknown)
            global EVAL_LAG
            EVAL_LAG = -a.decide_late
            met = evaluate(torch, net, a.cache, sdev, dev, a.seconds, merge_idx, roles, songs=a.eval_songs)
            if rock_dev:                              # synthetic rock from unseen stems: the wall alone, then wall + voice
                mw, mv = evaluate_x(torch, net, rock_dev[0], roles), evaluate_x(torch, net, rock_dev[1], roles)
                met["wall_voc"] = mw.get("voc_on_other_ctr", float("nan"))
                met["wallv_voc"] = mv.get("voc_on_voc_ctr", float("nan")); met["wallv_other"] = mv.get("voc_on_other_ctr", float("nan"))
                met["wallv_auc"] = mv.get("auc_voc_ctr", float("nan"))
                mu, muv = evaluate_x(torch, net, rock_dev[2], roles), evaluate_x(torch, net, rock_dev[3], roles)   # unrelated parts, any genre
                met["mix_voc"] = mu.get("voc_on_other_ctr", float("nan"))
                met["mixv_voc"] = muv.get("voc_on_voc_ctr", float("nan")); met["mixv_other"] = muv.get("voc_on_other_ctr", float("nan"))
                met["mixv_auc"] = muv.get("auc_voc_ctr", float("nan"))
            if gdev:                                  # the tester's complaint, directly: vocal posterior on guitar alone
                met["voc_on_guitar"] = evaluate(torch, net, a.cache, gdev, dev, a.seconds, merge_idx, roles, songs=len(gdev)).get("voc_on_other", float("nan"))
            diag = (f" | H={CE_LAST.get('entropy', 0):.3f} ce-H={CE_LAST.get('excess', 0):.3f} logit_std={CE_LAST.get('logit_std', 0):.2f}"
                    f" gnorm={np.mean(_GN[-a.eval_every:]):.2f} clipped={np.mean([g > 2.0 for g in _GN[-a.eval_every:]]):.2f}") if _GN else ""
            _GN = _GN[-a.eval_every:]
            line = f"step {step} loss {loss.item():.4f} dev " + " ".join(f"{k}={v:.3f}" for k, v in met.items()) + f"  {time.time() - t0:.0f}s" + diag
            print(line, flush=True)
            score = (met["vocal_own_to_rear"] * 4 + (1 - met["other_own_to_rear"]) +
                     0.5 * (1 - met.get("cymbals_own_to_rear", 1.0)) + met["irm_mae"]) if LOSS_MODE not in ("probe", "softmax") else -met["auc"]
            if LOSS_MODE == "softmax_ramp" and step > a.ramp_start:      # after the ramp: the milestone's own trade
                score = met["vocal_own_to_rear"] * 4 + (1 - met["other_own_to_rear"])
            elif LOSS_MODE == "softmax_ramp":
                score = 1e9
            elif LOSS_MODE in ("vocrow", "vocsplit"):
                # Frozen rear rows cannot select a vocal checkpoint. Rank the
                # row on unseen real stems and the fixed singing windows.
                score = -float(np.nanmean([met.get(k, np.nan) for k in ("auc_voc_ctr", "wallv_auc", "mixv_auc")]))
            ck = {"state": net.modules.state_dict(), "ctx": a.ctx, "proj": a.proj, "hidden": a.hidden,
                  "neigh": a.neigh, "arch": a.arch, "names": names, "merge": a.merge, "step": step, "dev": met,
                  "feat_stats": dict(FEAT_STATS), "desc_stats": dict(DESC_STATS), "tctx": a.tctx, "loss": a.loss, "dec": a.dec,
                  "layers": a.layers, "bidir": a.bidir, "ctl_stride": a.ctl_stride, "tail_stride": a.tail_stride,
                  "uch": a.uch, "uhid": a.uhid, "decide_late": a.decide_late}
            if score < best:
                best = score
                torch.save(ck, os.path.join(a.out, "mask_net.pt"))
                with open(os.path.join(a.out, "best.txt"), "w") as fh:
                    fh.write(line + "\n")
            torch.save({**ck, "opt": opt.state_dict(), "best": best}, os.path.join(a.out, "last.pt"))   # for a crash-restart, including this evaluation's best score
    if os.path.exists(os.path.join(a.out, "best.txt")):
        print("best", open(os.path.join(a.out, "best.txt")).read().strip())
    with open(os.path.join(a.out, "train_done.txt"), "w") as fh:
        fh.write(f"{a.steps}\n")


_EVAL_START = {}


def evaluate(torch, net, cache_dir, tracks, dev, seconds, merge_idx, roles, songs=20):
    net.modules.eval()
    acc = {}
    rng = np.random.default_rng(0)
    with torch.no_grad():
        for t in tracks[:songs]:
            path = t if t.endswith(".npy") else os.path.join(cache_dir, t + ".npy")
            n = int(seconds * SR)
            if npy_header(path)[0][2] <= n:
                continue
            if (t, n) not in _EVAL_START:
                _EVAL_START[(t, n)] = dev_excerpt(path, n)     # the loudest-vocal window, like the harness; found once
            s = _EVAL_START[(t, n)]
            x = torch.as_tensor(merge_groups(expand_slots(read_window(path, s, n)), merge_idx)[None], device=dev) / 32768
            _eval_one(torch, net, x, rng, roles, acc)
    net.modules.train()
    return {k: float(np.nanmedian(v)) for k, v in acc.items()}


def evaluate_x(torch, net, xs, roles):
    """evaluate() over ready-made windows [N,G,2,n] (the fixed synthetic rock set)."""
    net.modules.eval()
    acc, rng = {}, np.random.default_rng(0)
    with torch.no_grad():
        for i in range(xs.shape[0]):
            _eval_one(torch, net, xs[i:i + 1], rng, roles, acc)
    net.modules.train()
    return {k: float(np.nanmedian(v)) for k, v in acc.items()}


EVAL_LAG = 0          # > 0: every row is scored against the stems this many controls later (the car applies it late);
                      # < 0: against the stems that many controls EARLIER (a net trained with --decide-late answers about the past)
HELD_STRIDE = 0       # > 1: a net trained with --ctl-stride N is scored as the car hears it: every control, its row held between runs


def _eval_one(torch, net, x, rng, roles, acc):
    f, irm, wt, P = targets_and_features(torch, x, rng, augment=False, fine=net_is_fine(net))
    if HELD_STRIDE > 1:
        lg = hold_rows(torch, net._logits(f[:, HELD_STRIDE - 1::HELD_STRIDE]), HELD_STRIDE, f.shape[1])
        m = torch.sigmoid(lg)
    else:
        lg = net._logits(f)
        m = net.forward(f)
    if EVAL_LAG > 0:                                  # row of control t is in use at t + lag
        lg, m = lg[:, :-EVAL_LAG], m[:, :-EVAL_LAG]
        irm, wt, P = irm[:, EVAL_LAG:], wt[:, EVAL_LAG:], P[:, EVAL_LAG:]
        LAST["ctr"] = LAST["ctr"][:, EVAL_LAG:]
    elif EVAL_LAG < 0:                                # row of control t describes control t - K
        K = -EVAL_LAG
        lg, m = lg[:, K:], m[:, K:]
        irm, wt, P = irm[:, :-K], wt[:, :-K], P[:, :-K]
        LAST["ctr"] = LAST["ctr"][:, :-K]
    for k, val in mask_space_metrics(torch, m, irm, wt, P, roles).items():
        acc.setdefault(k, []).append(val)
    acc.setdefault("auc", []).append(dev_auc(torch, lg, irm, wt, roles))
    acc.setdefault("auc_vo", []).append(dev_auc_vo(torch, rear_eligibility(m, roles), irm, wt, roles))
    if m.shape[-1] == irm.shape[-1]:     # the centre move's question: does the vocal posterior rank voice cells above other cells
        acc.setdefault("auc_voc", []).append(1.0 - dev_auc_vo(torch, m[..., roles.vocals], irm, wt, roles))
        acc.setdefault("auc_voc_ctr", []).append(1.0 - dev_auc_vo(torch, m[..., roles.vocals], irm, wt * LAST["ctr"].float(), roles))


def load_model(model_path):
    """-> (torch, net, roles, device).  Old 4-output checkpoints map to vocals/drum_core/bass/other."""
    torch = _torch()
    dev = "cuda" if torch.cuda.is_available() else "cpu"
    ck = torch.load(model_path, map_location=dev)
    names = ck.get("names", ["vocals", "drum_core", "bass", "other"])
    if ck.get("feat_stats"):
        FEAT_STATS.update(ck["feat_stats"])
    if ck.get("desc_stats"):
        DESC_STATS.update(ck["desc_stats"])
    # output width from the saved head (a ProbeNet has one eligibility logit, role nets len(names))
    # the head is the last Linear in the ModuleList (keys like "0.4.weight", "5.weight")
    heads = [(tuple(int(t) for t in k[:-7].split(".") if t.isdigit()), v.shape[0])
             for k, v in ck["state"].items() if k.endswith(".weight") and v.dim() == 2]
    n_out = max(heads)[1] if heads else len(names)
    if ck.get("arch") in ("conv2048g", "conv2048s"):  # its last Linear is the vocal MLP's single output
        n_out = len(names)
    net = build_net(torch, ck.get("arch", "mlp"), bin_band(), ctx=ck["ctx"], proj=ck["proj"], hidden=ck["hidden"],
                    n_out=n_out, neigh=ck.get("neigh", 0), tctx=ck.get("tctx", 0), dec=ck.get("dec", 24),
                    layers=ck.get("layers", 1), bidir=ck.get("bidir", False), tail_stride=ck.get("tail_stride", 1),
                    uch=ck.get("uch", 16), uhid=ck.get("uhid", 8), late=ck.get("decide_late", 0)).to(dev)
    net.modules.load_state_dict(ck["state"]); net.modules.eval()
    net.softmax_out = ck.get("loss", "") in ("softmax", "softmax_ramp")
    net.calib = ck.get("calib")
    return torch, net, Roles(names), dev


PRESENCE_ALPHA = 0.0      # routing: e * (1 - alpha * presence), presence held with a ~300 ms release
PRESENCE_RELEASE = 28     # controls (10.7 ms each)


def apply_presence(torch, net, elig):
    """elig [Tc, 257] -> elig * (1 - alpha * p_band), p = sigmoid(presence) with instant attack, exponential release."""
    p = torch.sigmoid(net.last_presence[0]).cpu().numpy()                     # [Tc, 32]
    decay = np.exp(-1.0 / PRESENCE_RELEASE)
    held = np.zeros(N_BANDS, np.float32)
    for t in range(p.shape[0]):
        held = np.maximum(p[t], held * decay); p[t] = held
    return elig * (1 - PRESENCE_ALPHA * torch.as_tensor(p[:, bin_band()], device=elig.device))


def protect_mask(torch, net, roles, dev, x):
    """x [2, n] float stereo -> per-control protect mask [Tc, 257] = 1 - rear eligibility."""
    with torch.no_grad():
        xt = torch.as_tensor(x[None], device=dev, dtype=torch.float32)
        if net_is_fine(net):
            Xf = stft_fine(torch, xt)
            f = features(torch, Xf[:, 0], Xf[:, 1])[:, 1:]
        else:
            X = stft(torch, xt)
            f = features(torch, X[:, 0], X[:, 1])
            T = (f.shape[1] // CONTROL) * CONTROL
            f = f[:, CONTROL - 1:T:CONTROL]
        m = net.forward(f)[0]
        elig = rear_eligibility(m, roles)
        if getattr(net, "calib", None):
            elig = torch.sigmoid(net.calib["a"] * torch.logit(elig.clamp(1e-4, 1 - 1e-4)) + net.calib["b"])
        if PRESENCE_ALPHA > 0 and getattr(net, "last_presence", None) is not None:
            elig = apply_presence(torch, net, elig)
        return (1 - elig).cpu().numpy().astype(np.float32)


def write_mask(path, prot):
    with open(path, "wb") as fh:
        fh.write(b"HSSRMSK0"); fh.write(np.array([prot.shape[0], N_BINS], np.uint32).tobytes()); fh.write(prot.tobytes())


def dev_excerpt(path, n):
    """Start of the loudest-vocal window of a cached song, like the harness / evaluate()."""
    N = npy_header(path)[0][2]
    v = read_window(path, 0, N, slots=(0, 1)).astype(np.float32).sum(0)
    e = np.cumsum((v ** 2).sum(0)); idx = np.arange(0, N - n, 5 * SR)
    return idx[int(np.argmax(e[idx + n - 1] - e[idx]))] if len(idx) else 0


def calibrate(a):
    """astra review 3 point 3 / review 4 point 5: the conv nets (v16, v17) RANK the cells
    better than anything before (vocal-vs-other AUC 0.82) but leave the probabilities flat
    (0.43 / 0.51 in vocal- / other-owned cells).  Ranking is the hard part; calibration is
    two numbers: e' = sigmoid(a * logit(e) + b) fitted on DEV to the true eligible power
    fraction (weighted soft-target BCE), stored in the checkpoint, applied by protect_mask."""
    torch, net, roles, dev = load_model(a.model)
    if a.eligible:
        roles.eligible = [roles.names.index(n) for n in a.eligible.split("+")]
    split = load_split(a.cache)
    names, merge_idx = parse_merge(a.merge)
    rng = np.random.default_rng(0)
    Z, Tt, W, PV, PE, OV, OE = [], [], [], [], [], [], []
    n = int(a.seconds * SR)
    with torch.no_grad():
        for t in split["dev"][:a.songs]:
            path = os.path.join(a.cache, t + ".npy")
            if npy_header(path)[0][2] <= n:
                continue
            s0 = dev_excerpt(path, n)
            x = torch.as_tensor(merge_groups(read_window(path, s0, n), merge_idx)[None], device=dev) / 32768
            f, irm, wt, P = targets_and_features(torch, x, rng, augment=False, fine=net_is_fine(net))
            e = rear_eligibility(net.forward(f), roles)[0]
            Z.append(torch.logit(e.clamp(1e-4, 1 - 1e-4)).flatten()); Tt.append(irm[0][..., roles.eligible].sum(-1).flatten())
            W.append(wt[0].flatten())
            PV.append((P[0][..., roles.vocals] * (irm[0][..., roles.vocals] > 0.5)).flatten())
            PE.append((P[0][..., roles.eligible].sum(-1) * (irm[0][..., roles.eligible].sum(-1) > 0.6)).flatten())
    z, tt, w, pv, pe = (torch.cat(v) for v in (Z, Tt, W, PV, PE))
    valid = (w > 0.15).float()
    if a.dominant:
        valid = valid * ((pv > 0) | (pe > 0)).float()      # vocal-owned or eligible-owned cells only
    ab = torch.tensor([1.0, 0.0], device=dev, requires_grad=True)
    opt = torch.optim.Adam([ab], lr=0.05)
    for _ in range(400):
        q = torch.sigmoid(ab[0] * z + ab[1])
        loss = (torch.nn.functional.binary_cross_entropy(q, tt, reduction="none") * valid).sum() / valid.sum()
        opt.zero_grad(); loss.backward(); opt.step()
    def report(tag, e):
        print(f"{tag}: vocal-owned -> rear {float((pv * e).sum() / pv.sum()):.3f}   eligible-owned -> rear {float((pe * e).sum() / pe.sum()):.3f}   "
              f"mean |e - t| {float(((e - tt).abs() * valid).sum() / valid.sum()):.3f}")
    with torch.no_grad():
        report("before", torch.sigmoid(z)); report("after ", torch.sigmoid(ab[0] * z + ab[1]))
        print(f"a = {float(ab[0]):.3f}  b = {float(ab[1]):.3f}  (logit std {float(z[valid > 0].std()):.2f})")
    ck = torch.load(a.model, map_location="cpu")
    ck["calib"] = {"a": float(ab[0]), "b": float(ab[1]), "eligible": [roles.names[i] for i in roles.eligible]}
    torch.save(ck, a.model)
    print("saved calib into", a.model)


def audit(a):
    """Codex review 2: before any wider net, overfit ONE balanced excerpt with the
    pure supervised loss and check the eligible-owned cells actually open.  If
    they do not, the collapse is an objective/implementation bug, not capacity."""
    torch = _torch()
    dev = "cuda" if torch.cuda.is_available() else "cpu"
    torch.manual_seed(0)
    rng = np.random.default_rng(0)
    split = load_split(a.cache)
    names, merge_idx = parse_merge(a.merge); roles = Roles(names)
    LOSS_W.update(leak=0.0, leakp=0.0, missed=0.0)
    # a window where both the voice and "other" are present
    best = None
    for t in split["train"][:60]:
        w = np.load(os.path.join(a.cache, t + ".npy"), mmap_mode="r")
        n = int(a.seconds * SR)
        if w.shape[2] <= n:
            continue
        for _ in range(4):
            st = rng.integers(0, w.shape[2] - n)
            g = merge_groups(np.asarray(w[:, :, st:st + n]), merge_idx)
            ev = (g[roles.vocals] ** 2).sum(); eo = (g[names.index("other")] ** 2).sum(); et = (g ** 2).sum()
            score = min(ev, eo) / (et + 1e-9)
            if best is None or score > best[0]:
                best = (score, t, st, g)
    score, t, st, g = best
    print(f"excerpt {t[:8]} @ {st / SR:.1f}s: vocal {100 * (g[roles.vocals] ** 2).sum() / (g ** 2).sum():.0f} % / other "
          f"{100 * (g[names.index('other')] ** 2).sum() / (g ** 2).sum():.0f} % of energy", flush=True)
    x = torch.as_tensor(g[None], device=dev) / 32768
    net = build_net(torch, a.arch, bin_band(), ctx=a.ctx, proj=a.proj, hidden=a.hidden, n_out=len(names), neigh=a.neigh).to(dev)
    f, irm, wt, P = targets_and_features(torch, x, rng, augment=False, fine=net_is_fine(net))
    own_o = (irm[..., names.index("other")] > 0.6); own_v = (irm[..., roles.vocals] > 0.5)
    print(f"cells: other-owned {int(own_o.sum())}, vocal-owned {int(own_v.sum())}, total {irm.shape[1] * N_BINS}; "
          f"IRM_other mean in other-owned cells {float(irm[..., names.index('other')][own_o].mean()):.3f}", flush=True)
    opt = torch.optim.Adam(net.parameters(), lr=3e-3)
    for step in range(1, a.steps + 1):
        m = net.forward(f)
        loss = loss_fn(torch, m, irm, wt, P, roles)
        opt.zero_grad(); loss.backward()
        gn = float(sum(p.grad.norm() ** 2 for p in net.parameters() if p.grad is not None) ** 0.5)
        opt.step()
        if step % 50 == 0 or step == 1:
            with torch.no_grad():
                mo = m[..., names.index("other")]
                print(f"step {step:4d} loss {loss.item():.4f} grad {gn:.3f}  m_other in other-owned cells {float(mo[own_o].mean()):.3f} "
                      f"(target {float(irm[..., names.index('other')][own_o].mean()):.3f}); m_other in vocal-owned {float(mo[own_v].mean()):.3f}; "
                      f"elig(other+cymb) own-other {float(rear_eligibility(m, roles)[own_o].mean()):.3f}", flush=True)


def probe(a):
    """Decisive separability check, independent of the training pipeline: gather
    balanced cells (vocal-owned vs other-owned) from TRAIN songs, describe each
    cell by its local spectrum only, fit a small classifier, report the AUC on
    DEV cells.  AUC ~0.5 = the features cannot tell the two apart per cell;
    AUC >> 0.5 with the mask nets at 0.74/0.79 = the training path is broken."""
    torch = _torch()
    dev = "cuda" if torch.cuda.is_available() else "cpu"
    rng = np.random.default_rng(0)
    split = load_split(a.cache)
    names, merge_idx = parse_merge(a.merge); roles = Roles(names)
    io = names.index("other")

    def gather(tracks, per_song, fine):
        Xs, ys = [], []
        for t in tracks:
            w = np.load(os.path.join(a.cache, t + ".npy"), mmap_mode="r")
            n = int(a.seconds * SR)
            if w.shape[2] <= n:
                continue
            st = rng.integers(0, w.shape[2] - n)
            x = torch.as_tensor(merge_groups(np.asarray(w[:, :, st:st + n]), merge_idx)[None], device=dev) / 32768
            f, irm, wt, P = targets_and_features(torch, x, rng, augment=False, fine=fine)
            f = f[0]; irm = irm[0]; wt = wt[0]
            valid = wt > 0.15
            own_v = (irm[..., roles.vocals] > 0.6) & valid
            own_o = (irm[..., io] > 0.6) & valid
            if fine:                                        # describe DSP bin b by fine bins 4b-8 .. 4b+8 (log power L+R) + IPD at 4b
                lp = torch.log(torch.exp(f[..., 0]) + torch.exp(f[..., 1]))          # [T,1025]
                pad = torch.nn.functional.pad(lp, (8, 8), value=lp.min().item())
                idx = torch.arange(N_BINS, device=dev) * 4 + 8
                offs = torch.arange(-8, 9, device=dev)
                desc = pad[:, (idx[:, None] + offs[None]).clamp(0, pad.shape[1] - 1)]  # [T,257,17]
                ipd = f[:, idx.clamp(0, N_BINS_FINE - 1), 2:4]
                desc = torch.cat([desc - desc.mean(-1, keepdim=True), desc.mean(-1, keepdim=True), ipd], -1)
            else:
                lp = torch.log(torch.exp(f[..., 0]) + torch.exp(f[..., 1]))          # [T,257]
                pad = torch.nn.functional.pad(lp, (2, 2), value=lp.min().item())
                idx = torch.arange(N_BINS, device=dev) + 2
                offs = torch.arange(-2, 3, device=dev)
                desc = pad[:, idx[:, None] + offs[None]]
                desc = torch.cat([desc - desc.mean(-1, keepdim=True), desc.mean(-1, keepdim=True), f[..., 2:4]], -1)
            posb = torch.arange(N_BINS, device=dev).float()[None].expand(desc.shape[0], -1)[..., None] / N_BINS
            desc = torch.cat([desc, posb], -1)
            for sel, y in ((own_v, 0.0), (own_o, 1.0)):
                d = desc[sel]
                if len(d) > per_song:
                    d = d[torch.randperm(len(d), device=dev)[:per_song]]
                Xs.append(d); ys.append(torch.full((len(d),), y, device=dev))
        return torch.cat(Xs), torch.cat(ys)

    for fine in (False, True):
        Xtr, ytr = gather(split["train"][:a.songs], 3000, fine)
        Xdv, ydv = gather(split["dev"][:20], 3000, fine)
        mu, sd = Xtr.mean(0), Xtr.std(0) + 1e-6
        Xtr, Xdv = (Xtr - mu) / sd, (Xdv - mu) / sd
        clf = torch.nn.Sequential(torch.nn.Linear(Xtr.shape[1], 64), torch.nn.Tanh(), torch.nn.Linear(64, 64), torch.nn.Tanh(), torch.nn.Linear(64, 1)).to(dev)
        opt = torch.optim.Adam(clf.parameters(), lr=3e-3)
        for step in range(a.steps):
            i = torch.randint(0, len(Xtr), (4096,), device=dev)
            loss = torch.nn.functional.binary_cross_entropy_with_logits(clf(Xtr[i])[:, 0], ytr[i])
            opt.zero_grad(); loss.backward(); opt.step()
        with torch.no_grad():
            def auc(X, y):
                sc = clf(X)[:, 0]
                pos, neg = sc[y > 0.5], sc[y < 0.5]
                return float((pos[:, None] > neg[None, :5000]).float().mean()) if len(pos) and len(neg) else float("nan")
            acc = float(((clf(Xdv)[:, 0] > 0).float() == ydv).float().mean())
            print(f"{'2048 fine (17 bins @23 Hz + IPD)' if fine else '512 (5 bins @94 Hz + IPD)':34s} train AUC {auc(Xtr[:20000], ytr[:20000]):.3f}  "
                  f"DEV AUC {auc(Xdv, ydv):.3f}  DEV acc {acc:.3f}  (n train {len(Xtr)}, dev {len(Xdv)})", flush=True)


def export(a):
    """Write the per-control protect mask of one excerpt for the renderer's --protect-mask."""
    torch, net, roles, dev = load_model(a.model)
    import soundfile as sf
    x, sr = sf.read(a.wav, dtype="float32", always_2d=True)
    assert sr == SR and x.shape[1] == 2
    prot = protect_mask(torch, net, roles, dev, x.T)
    write_mask(a.out, prot)
    print(f"{a.out}: {prot.shape[0]} controls x {N_BINS} bins, mean protect {prot.mean():.3f}")


def export_blob(a):
    """full_probe checkpoint -> HSSRMSK1 float blob in the order hook/audio/hssr_mask.c reads it."""
    torch, net, roles, dev = load_model(a.model)
    if not isinstance(net, FullNet) or not net.probe:
        raise SystemExit("export-blob: the runtime implements full_probe only")
    sd = {k: v.detach().cpu().numpy().astype(np.float32) for k, v in net.modules.state_dict().items()}
    parts = [np.asarray(FEAT_STATS["mean"], np.float32), np.asarray(FEAT_STATS["std"], np.float32),
             np.asarray(DESC_STATS["mean"], np.float32), np.asarray(DESC_STATS["std"], np.float32),
             sd["0.0.weight"], sd["0.0.bias"]]
    for i in range(3):
        parts += [sd[f"1.{i}.0.weight"].reshape(-1), sd[f"1.{i}.0.bias"], sd[f"1.{i}.1.weight"].reshape(sd[f"1.{i}.1.weight"].shape[0], -1), sd[f"1.{i}.1.bias"]]
    parts += [sd["2.0.weight"], sd["2.0.bias"], sd["3.weight_ih_l0"], sd["3.weight_hh_l0"], sd["3.bias_ih_l0"], sd["3.bias_hh_l0"],
              sd["4.weight"], sd["4.bias"], sd["5.weight"].reshape(sd["5.weight"].shape[0], -1), sd["5.bias"], sd["6.weight"], sd["6.bias"],
              sd["7.0.weight"], sd["7.0.bias"], sd["7.2.weight"], sd["7.2.bias"], sd["7.4.weight"], sd["7.4.bias"]]
    flat = np.concatenate([p.reshape(-1) for p in parts]).astype("<f4")
    with open(a.out, "wb") as fh:
        fh.write(b"HSSRMSK1"); fh.write(np.array([len(flat)], "<u4").tobytes()); fh.write(flat.tobytes())
    print(f"wrote {a.out}: {len(flat)} floats ({len(flat) * 4 / 1e6:.2f} MB)")


def dump_features(a):
    """stereo wav -> control-hop features [T,257,4] (float32, u32 T header) + the model's eligibility [T,257]
    (no calibration, no presence) for the C parity test."""
    import wave
    torch, net, roles, dev = load_model(a.model)
    net.calib = None
    roles.eligible = [roles.names.index("other")]
    with wave.open(a.wav, "rb") as w:
        x = np.frombuffer(w.readframes(w.getnframes()), "<i2").reshape(-1, w.getnchannels()).T.astype(np.float32) / 32768
    with torch.no_grad():
        X = stft(torch, torch.as_tensor(x[None], device=dev))
        f = features(torch, X[:, 0], X[:, 1])
        T = (f.shape[1] // CONTROL) * CONTROL
        f = f[:, CONTROL - 1:T:CONTROL]
        e = rear_eligibility(net.forward(f), roles)[0].cpu().numpy().astype("<f4")
    f = f[0].cpu().numpy().astype("<f4")
    with open(a.out + ".feat", "wb") as fh:
        fh.write(np.array([f.shape[0]], "<u4").tobytes()); fh.write(f.tobytes())
    with open(a.out + ".ref", "wb") as fh:
        fh.write(e.tobytes())
    print(f"{f.shape[0]} controls; reference eligibility mean {e.mean():.3f}")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("cache"); c.add_argument("--moisesdb", required=True); c.add_argument("--out", required=True); c.add_argument("--jobs", type=int, default=6)
    t = sub.add_parser("train"); t.add_argument("--cache", required=True); t.add_argument("--out", required=True)
    t.add_argument("--steps", type=int, default=3000); t.add_argument("--batch", type=int, default=16); t.add_argument("--seconds", type=float, default=6.0)
    t.add_argument("--lr", type=float, default=1e-3); t.add_argument("--seed", type=int, default=1)
    t.add_argument("--ctx", type=int, default=64); t.add_argument("--proj", type=int, default=8); t.add_argument("--hidden", type=int, default=32)
    t.add_argument("--eval-every", type=int, default=250); t.add_argument("--eval-songs", type=int, default=20)
    t.add_argument("--merge", default=DEFAULT_MERGE, help="output groups as name=cached+cached;...")
    t.add_argument("--neigh", type=int, default=0, help="+-bins of per-bin features fed to the MLP")
    t.add_argument("--arch", default="mlp", choices=("mlp", "tf", "conv2048", "conv2048g", "conv2048s", "probe", "probe_roles", "probe_ctx", "full", "full_probe", "freq"),
                   help="tf = per-bin GRUs over frequency and time; conv2048 = 2048-point analysis + frequency conv (ctx=channels, hidden=time GRU); "
                        "full = whole-spectrum strided conv + GRU bottleneck + per-cell decoder (proj=channels, hidden=GRU)")
    t.add_argument("--teacher-cache", help="htdemucs cache (teacher_label.py separate): protection-only supervision on confident vocal cells")
    t.add_argument("--teacher-every", type=int, default=2); t.add_argument("--w-teacher", type=float, default=0.3)
    t.add_argument("--teacher-conf", type=float, default=0.8, help="roles: teacher cells count only when a role holds more than this share")
    t.add_argument("--teacher-balance", type=int, default=1, help="roles: equal total weight per dominant role in every teacher batch")
    t.add_argument("--teacher-only", action="store_true", help="diagnostic: training windows from the teacher cache only")
    t.add_argument("--no-augment", action="store_true"); t.add_argument("--weight-decay", type=float, default=1e-4)
    t.add_argument("--purity-balance", action="store_true", help="astra 7 arm c: equal weight for pure and mixed cells within each role")
    t.add_argument("--teacher-songs", type=int, default=0, help="teacher-only: limit to the first N songs (overfit test)")
    t.add_argument("--eval-on-train", action="store_true", help="teacher-only: evaluate on the training songs themselves")
    t.add_argument("--teacher-mode", default="protect", choices=("protect", "vocal", "roles", "elig"),
                   help="protect = confident vocal cells only; vocal = soft vocal target everywhere; roles = full softmax target (4-stem teacher cache)")
    t.add_argument("--w-pres", type=float, default=0.5, help="full: weight of the band vocal-presence head")
    t.add_argument("--dec", type=int, default=24, help="full: decoder width"); t.add_argument("--loss-weight", default="valid", choices=("valid", "salience"))
    t.add_argument("--layers", type=int, default=1); t.add_argument("--bidir", action="store_true", help="full: non-causal GRU (ceiling study only)")
    t.add_argument("--loss", default="own", choices=("own", "balanced", "probe", "softmax", "softmax_ramp", "vocrow", "distill", "vocsplit"))
    t.add_argument("--init", help="warm start: checkpoint whose weights and feature stats to load (same arch)")
    t.add_argument("--start-step", type=int, default=0, help="with --init last.pt: continue the schedule from this step")
    t.add_argument("--target-hop", default="mean", choices=("mean", "single", "ewmean"))
    t.add_argument("--tctx", type=int, default=0, help="probe nets: previous controls stacked as extra inputs (causal, stateless)")
    t.add_argument("--ramp-start", type=int, default=1200, help="balanced: step where the leak penalty starts ramping in")
    t.add_argument("--ramp-steps", type=int, default=1000)
    t.add_argument("--only-vocal-head", action="store_true", help="conv2048 fine-tune: train the vocal row of the head only (use --weight-decay 0)")
    t.add_argument("--pin-w", type=float, default=0.0, help="vocrow: weight of holding the non-vocal rows at the --init net's outputs")
    t.add_argument("--pin-other", type=float, default=10.0, help="vocrow: the pin weight of the rear-eligible row")
    t.add_argument("--decide-late", type=int, default=0, help="vocsplit: the row of control t answers for control t - N (N controls of future context; the engine must look ahead as much)")
    t.add_argument("--tail-stride", type=int, default=1, help="conv2048g: the vocal tail runs every Nth control on the body's features; the body every control")
    t.add_argument("--uch", type=int, default=16, help="conv2048s: channels of the vocal room")
    t.add_argument("--uhid", type=int, default=8, help="conv2048s: its per-bin time GRU")
    t.add_argument("--voc-teacher", help="distill: conv2048g checkpoint whose vocal row the student follows")
    t.add_argument("--rock-dev", help="file of the fixed synthetic validation windows: read if it exists, else built (6 s, seed 20261116) and written")
    t.add_argument("--loaders", type=int, default=3, help="batch-building threads (the synthetic mixes are CPU work)")
    t.add_argument("--ctl-stride", type=int, default=1, help="the net runs every Nth control (10.7 ms each); targets are the mean over the N it answers for")
    t.add_argument("--rock-frac", type=float, default=0.0, help="share of every batch made by rock_windows() (pilot cache)")
    t.add_argument("--unrelated-p", type=float, default=0.0, help="of those, the share mixed from unrelated parts of any genre instead of a guitar wall")
    t.add_argument("--train-parts", default="", help="conv2048: comma list of c1,c2,c3,gru,head to train; empty = all")
    t.add_argument("--temp", type=float, default=1.0, help="own loss: train on warmed targets through logits / T, deploy at T = 1")
    e = sub.add_parser("export"); e.add_argument("--model", required=True); e.add_argument("--wav", required=True); e.add_argument("--out", required=True)
    pr = sub.add_parser("probe"); pr.add_argument("--cache", required=True); pr.add_argument("--songs", type=int, default=60)
    pr.add_argument("--seconds", type=float, default=30.0); pr.add_argument("--steps", type=int, default=3000); pr.add_argument("--merge", default=DEFAULT_MERGE)
    cb = sub.add_parser("calib"); cb.add_argument("--model", required=True); cb.add_argument("--cache", required=True)
    cb.add_argument("--songs", type=int, default=20); cb.add_argument("--seconds", type=float, default=60.0)
    cb.add_argument("--eligible", default="other"); cb.add_argument("--merge", default=DEFAULT_MERGE)
    cb.add_argument("--dominant", action="store_true", help="fit the temperature on cells one role owns > 0.6 (astra 7)")
    eb = sub.add_parser("export-blob"); eb.add_argument("--model", required=True); eb.add_argument("--out", required=True)
    df = sub.add_parser("dump-features"); df.add_argument("--model", required=True); df.add_argument("--wav", required=True); df.add_argument("--out", required=True)
    u = sub.add_parser("audit"); u.add_argument("--cache", required=True); u.add_argument("--steps", type=int, default=400); u.add_argument("--seconds", type=float, default=6.0)
    u.add_argument("--ctx", type=int, default=64); u.add_argument("--proj", type=int, default=8); u.add_argument("--hidden", type=int, default=32)
    u.add_argument("--neigh", type=int, default=0); u.add_argument("--arch", default="mlp", choices=("mlp", "tf", "conv2048")); u.add_argument("--merge", default=DEFAULT_MERGE)
    for k in ("leak", "leakp", "missed", "vocfp"):
        t.add_argument(f"--w-{k}", type=float, default=LOSS_W[k])
    a = ap.parse_args()
    if a.cmd == "train":
        LOSS_W.update(leak=a.w_leak, leakp=a.w_leakp, missed=a.w_missed, vocfp=a.w_vocfp)
        global LOSS_MODE, TARGET_HOP, CE_WEIGHT
        LOSS_MODE = a.loss; CE_WEIGHT = a.loss_weight
        global CE_PURITY_BALANCE
        CE_PURITY_BALANCE = a.purity_balance
        TARGET_HOP = a.target_hop
        global CTL_STRIDE
        CTL_STRIDE = a.ctl_stride
    {"cache": cache, "train": train, "export": export, "audit": audit, "probe": probe, "calib": calibrate,
     "export-blob": export_blob, "dump-features": dump_features}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
