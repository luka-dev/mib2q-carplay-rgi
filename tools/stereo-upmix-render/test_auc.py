#!/usr/bin/env python3
"""A constant classifier must be chance, including through vocal inversion."""
import math
import torch
import mask_net as mn


def main():
    for p, n, expected, ties in [([.5, .5], [.5, .5], .5, 1.),
                                 ([.9, .8], [.2, .1], 1., 0.),
                                 ([.1, .2], [.8, .9], 0., 0.),
                                 ([.2, .5], [.2, .8], .375, .25)]:
        got = mn.score_auc(torch, torch.tensor(p), torch.tensor(n), with_ties=True)
        assert got == (expected, ties), (got, expected, ties)
    assert math.isnan(mn.score_auc(torch, torch.tensor([]), torch.tensor([.5])))
    # Compare against an independent pairwise definition on repeated discrete scores.
    g = torch.Generator().manual_seed(81)
    p, n = torch.randint(0, 7, (137,), generator=g), torch.randint(0, 7, (193,), generator=g)
    reference = float(((p[:, None] > n[None]).double()+.5*(p[:, None] == n[None]).double()).mean())
    before = torch.get_rng_state().clone()
    assert abs(mn.score_auc(torch, p, n)-reference) < 1e-12
    assert torch.equal(before, torch.get_rng_state())
    roles = mn.Roles(['vocals', 'drum_core', 'bass', 'other'])
    irm = torch.tensor([[[[1., 0., 0., 0.], [0., 0., 0., 1.]]]])
    score, weight = torch.full((1, 1, 2), .5), torch.ones((1, 1, 2))
    assert 1-mn.dev_auc_vo(torch, score, irm, weight, roles) == .5
    print('PASS exact AUC: chance constant, ties, ordering, vocal inversion, pairwise definition and no RNG mutation')


if __name__ == '__main__':
    main()
