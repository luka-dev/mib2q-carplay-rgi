"""Exercise the production lab queue and recorder with synthetic data only."""
from pathlib import Path
import subprocess as sp
from tempfile import TemporaryDirectory
from uuid import uuid4

here = Path(__file__).resolve().parent
source = r"""
#define CARPLAY_CABIN_LAB
#include "pcm.h"
int main(int argc,char **argv) {
    float a[1024]={.25f};
    int16_t r[1024]={8192};
    int32_t b[4096]={268435456};
    unsigned mode=argc>1?CABIN_REALTIME:CABIN_BUFFERED;
    (void)argv;
    cabin_accepted(b,sizeof(b),512,8,0,mode==CABIN_REALTIME?CABIN_BUFFERED:CABIN_REALTIME);
    for(int i=0;i<200;i++){
        if(mode==CABIN_REALTIME)cabin_push(mode,r,512,2,48000,0,1);
        else cabin_push(mode,a,512,2,48000,0,1);
        cabin_accepted(b,sizeof(b),512,8,0,mode);
        usleep(2000);
    }
    return 0;
}
"""
check = """
const fs=require('node:fs'),assert=require('node:assert/strict');
const ab=parseAB(fs.readFileSync(process.argv[1]).buffer);
assert.equal(ab.mode,process.argv[2]);
assert.equal(ab.info[1].trimmed,1);
for(const x of [ab.a,ab.b]){
  assert.equal(x[0].length,200*512);
  for(let j=0;j<200;j++)assert.equal(x[0][j*512],x===ab.a ? .25 : .125);
}
"""
with TemporaryDirectory() as tmp:
    folder=Path(tmp)
    flags=['cc','-Wall','-Wextra','-Werror','-O2','-I',str(here),
           '-DCABIN_NAME="/lab-'+uuid4().hex+'"']
    sp.run(flags+[here/'capture.c','-o',folder/'rec'],check=True)
    sp.run(flags+['-x','c','-','-o',folder/'feed'],input=source,text=True,check=True)
    for mode in ['buffered','realtime']:
        path=folder/(mode+'.cpab')
        with sp.Popen([folder/'rec',mode,'2',path],stdout=sp.PIPE,text=True) as rec:
            assert rec.stdout.readline().startswith('Recording')
            sp.run([folder/'feed']+(['rt'] if mode=='realtime' else []),check=True)
            assert rec.wait(timeout=5)==0
            print(mode,rec.stdout.read())
        sp.run(['node','-e',(here/'dsp.js').read_text()+check,path,mode],check=True)
        assert sp.run([folder/'rec',mode,'2',path],stderr=sp.PIPE).returncode==1
