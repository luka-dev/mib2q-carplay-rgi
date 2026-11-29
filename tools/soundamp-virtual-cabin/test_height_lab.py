import unittest
import numpy as np

from height_lab import (load_setup, cascade, allpass, analyse, synthesise, selective_mask,
                        run_pair, tail_finish, HEIGHT)
from amp_b_filters import LibraryFilterCascade
from amp_b_decorrelator import NestedAllpass, Allpass, BTwoChannelTailReference
from amp_b_output import BOutputFinishReference
from amp_dsp_chain import delay_channels


class HeightLabTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.chain, cls.bound, cls.gain, cls.meta = load_setup()

    def test_fast_tail_matches_existing_instruction_derived_reference(self):
        x = np.random.default_rng(3).normal(size=(3072,2))*.02
        p, f = self.bound['two_tail'], self.bound['finish']
        ref = BTwoChannelTailReference(**p).process(x)
        expected = BOutputFinishReference(**f).process(np.zeros((len(x),6)),np.zeros((len(x),4)),ref)[:,6:8]
        expected = delay_channels(expected,[1024,1024])
        np.testing.assert_allclose(tail_finish(x,self.bound),expected,rtol=2e-9,atol=2e-12)

    def test_nested_and_single_polynomials_match_recovered_recurrences(self):
        x = np.zeros(2000); x[0]=1
        for p in [dict(delay1=67,gain1=-.3,delay2=101,gain2=.25),
                  dict(delay1=5,gain1=.2,delay2=5,gain2=-.2),
                  dict(delay1=0,gain1=0.,delay2=96,gain2=-.3,allow_zero_delay_cells=True)]:
            np.testing.assert_allclose(allpass(x,p,True),NestedAllpass(**p).process(x),atol=2e-14)
        p=dict(delay=31,gain=.4)
        np.testing.assert_allclose(allpass(x,p,False),Allpass(**p).process(x),atol=2e-14)

    def test_odd_first_order_filter_rule(self):
        records=[[.8,.1,.9,-.2,1e-7]]
        x=np.random.default_rng(4).normal(size=(100,2))
        np.testing.assert_allclose(cascade(x,records),LibraryFilterCascade(records,2).process(x),atol=1e-14)

    def test_retained_wola_has_known_hop_latency_and_no_new_gain(self):
        x=np.pad(np.random.default_rng(5).normal(size=(2300,2)),((0,1024),(0,0)))
        y=synthesise(analyse(x),len(x))
        np.testing.assert_allclose(y,delay_channels(x,[512,512]),atol=8e-7,rtol=8e-7)

    def test_candidate_rejects_coherent_and_one_sided_but_passes_diffuse(self):
        rng=np.random.default_rng(8)
        x=rng.normal(size=(24000,2))*.1
        for coherent in [np.column_stack((x[:,0],x[:,0])),np.column_stack((x[:,0],-x[:,0])),
                         np.column_stack((x[:,0],np.zeros(len(x))))]:
            self.assertLess(np.max(selective_mask(analyse(coherent))),1e-6)
        m=selective_mask(analyse(x))
        self.assertGreater(np.mean(m[20:,20:180]),.2)
        self.assertTrue(np.all((m>=0)&(m<=1)))

    def test_frozen_mask_attribution_is_additive_and_nonheight_is_unchanged(self):
        rng=np.random.default_rng(12)
        a=rng.normal(size=(4096,6))*.002
        b=rng.normal(size=(4096,6))*.002
        mixed,mb,mask=run_pair(a+b,self.chain,self.bound,self.gain)
        aa,ab,_=run_pair(a,self.chain,self.bound,self.gain,mask)
        bb,bbus,_=run_pair(b,self.chain,self.bound,self.gain,mask)
        for name in ['retained','selective']:
            np.testing.assert_allclose(ab[name]+bbus[name],mb[name],atol=1e-10)
            np.testing.assert_allclose(aa[name]+bb[name],mixed[name],atol=1e-10)
        other=[i for i in range(16) if i not in HEIGHT]
        np.testing.assert_array_equal(mixed['retained'][:,other],mixed['selective'][:,other])
        self.assertGreater(np.max(abs(mixed['retained'][:,HEIGHT])),1e-7)

    def test_invalid_mask_does_not_silently_render(self):
        with self.assertRaises(ValueError):
            run_pair(np.zeros((512,6)),self.chain,self.bound,self.gain,np.ones((1,513))*2)


if __name__ == '__main__': unittest.main()
