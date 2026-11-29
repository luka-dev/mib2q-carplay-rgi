#!/usr/bin/env python3
"""Extract actual initialized vehicle SCENE frame settings from production C.

These are source presets, not readback of the car or a complete stream renderer.
Extracting them avoids copying a subset of tuning values into Python by hand.
"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import subprocess
import numpy as np
import frame_replay as fr

SOURCE=r'''
#include "stereo_upmix.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static struct spa_stereo_upmix st;
struct extracted_opts { float centre_frac, vocal_attack_ms, front_side_keep, place_commit, amb_uncold, tx_scale, centre_scale; int gate_on; };
int main(int argc,char **argv) {
 struct spa_stereo_upmix_config cfg; struct extracted_opts o; FILE *f; uint32_t sizes[3];
 if(argc!=3)return 1;
 spa_stereo_upmix_default_config(&cfg);cfg.backend=SPA_STEREO_UPMIX_SCENE;cfg.level=atoi(argv[1]);
 spa_stereo_upmix_config_set_vehicle_scene(&cfg);
 if(spa_stereo_upmix_init(&st,&cfg)!=SPA_STEREO_UPMIX_OK)return 2;
 o.centre_frac=st.config.scene_centre; o.vocal_attack_ms=30.0f;
 o.front_side_keep=st._runtime._scene.front_side_keep; o.place_commit=st._runtime._scene.place_commit;
 o.amb_uncold=st._runtime._scene.amb_uncold; o.tx_scale=st._runtime._scene.tx_scale;
 o.centre_scale=st._runtime._scene.centre_scale; o.gate_on=st._runtime._scene.gate_on;
 sizes[0]=sizeof st._runtime._scene.cfg;sizes[1]=sizeof o;sizes[2]=SCENE_BINS;
 f=fopen(argv[2],"wb");if(!f)return 3;
 fwrite(sizes,sizeof sizes,1,f);fwrite(&st._runtime._scene.cfg,sizeof st._runtime._scene.cfg,1,f);
 fwrite(&o,sizeof o,1,f);fwrite(st._runtime._scene.tx_top,sizeof(float),SCENE_BINS,f);fclose(f);return 0;
}
'''


def extract(root,out):
    root,out=Path(root).resolve(),Path(out).resolve();out.mkdir(parents=True,exist_ok=False)
    src=out/'extract_frame_presets.c';src.write_text(SOURCE);exe=out/'extract_frame_presets'
    audio=root/'hook/audio'
    sources=[audio/(f+'.c') for f in ('stereo_upmix','soundcheck','scene_engine_math','scene_clusters','scene_engine','scene_mask','scene_voc')]
    subprocess.run(['cc','-O2','-std=gnu99','-ffp-contract=off','-I'+str(audio),str(src),*[str(p) for p in sources],'-lm','-lpthread','-o',str(exe)],check=True)
    data={}
    for mode,level in [('normal',1),('intense',2)]:
        raw=out/(mode+'.bin');subprocess.run([str(exe),str(level),str(raw)],check=True)
        blob=raw.read_bytes();sizes=np.frombuffer(blob[:12],dtype=np.uint32)
        assert tuple(sizes)==(ctypes.sizeof(fr.SceneConfig),ctypes.sizeof(fr.FrameReplayOpts),513),sizes
        c0,c1=12,12+int(sizes[0]);o1=c1+int(sizes[1])
        cfg=fr.SceneConfig.from_buffer_copy(blob[c0:c1]);opts=fr.FrameReplayOpts.from_buffer_copy(blob[c1:o1])
        tx=np.frombuffer(blob[o1:],dtype=np.float32).copy();assert tx.shape==(513,)
        data[mode]=dict(config={k:getattr(cfg,k) for k,_ in fr.SceneConfig._fields_},
                        options={k:getattr(opts,k) for k,_ in fr.FrameReplayOpts._fields_},tx_top=tx.tolist())
    hashes={str(p.relative_to(root)) if p.is_relative_to(root) else p.name:hashlib.sha256(p.read_bytes()).hexdigest()
            for p in sources+list(audio.glob('*.h'))+[src,Path(__file__).resolve()]}
    result=dict(scope=__doc__,levels=data,source_hashes=hashes)
    (out/'presets.json').write_text(json.dumps(result,indent=2,allow_nan=False)+'\n')
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--root',default=str(Path(__file__).resolve().parents[2]));p.add_argument('--out',required=True)
    a=p.parse_args();r=extract(a.root,a.out)
    print(json.dumps({mode:{'alpha':x['config']['alpha'],'inst_alpha':x['config']['inst_alpha'],'front_keep_db':x['config']['front_keep_db'],'options':x['options']} for mode,x in r['levels'].items()},indent=2))
