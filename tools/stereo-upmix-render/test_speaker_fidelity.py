"""Reference signal distance must retain both amplitude and phase changes."""
import unittest
import sys
from pathlib import Path
import numpy as np
sys.path.insert(0,str(Path(__file__).resolve().parent))
from centre_speaker import waveform_error
class Fidelity(unittest.TestCase):
 def test_gain_and_phase(self):
  t=np.arange(16000)/48000;r=np.sin(2*np.pi*1000*t)[:,None]*np.array([[.2,.1]])
  same=waveform_error(r,r,windows=[(.1,.2)])[0]
  self.assertEqual(same['normalized_error'],[0.,0.])
  gain=waveform_error(1.1*r,r,windows=[(.1,.2)])[0]
  np.testing.assert_allclose(gain['normalized_error'],[.01,.01],rtol=1e-12)
  np.testing.assert_allclose(gain['projection_gain'],[1.1,1.1],rtol=1e-12)
  inverted=waveform_error(-r,r,windows=[(.1,.2)])[0]
  np.testing.assert_allclose(inverted['normalized_error'],[4.,4.],rtol=1e-12)
  np.testing.assert_allclose(inverted['projection_gain'],[-1.,-1.],rtol=1e-12)
  np.testing.assert_allclose(inverted['reference_mean_square'],inverted['candidate_mean_square'])
 def test_silent_reference(self):
  z=np.zeros((16000,2));r=waveform_error(z+1,z,windows=[(.1,.2)])[0]
  self.assertEqual(r['normalized_error'],[None,None]);self.assertEqual(r['projection_gain'],[None,None])
  self.assertEqual(r['error_mean_square'],[1.,1.])
 def test_common_delay(self):
  x=np.zeros((20000,2));x[4800:9600,0]=1.;x[7200:12000,1]=1.
  r=waveform_error(x,x,windows=[(.1,.2),(.2,.3)])
  np.testing.assert_allclose(r[0]['reference_mean_square'],[1.,.5])
  np.testing.assert_allclose(r[1]['reference_mean_square'],[0.,.5])
  with self.assertRaises(ValueError):waveform_error(x,x,delay=20000,windows=[(.1,.2)])
if __name__=='__main__':unittest.main()
