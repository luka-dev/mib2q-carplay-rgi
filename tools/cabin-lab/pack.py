"""Build offline local kits. Keep hardware calibration and binaries out of git."""
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys
import zipfile

here = Path(__file__).resolve().parent
root = here.parents[1]/'build/cabin-test'
calfile = root / sys.argv[1]
kit = root/'kit'
assert re.fullmatch(r'CMM[0-9]+',calfile.stem)
cal = [[float(s) for s in line.split()] for line in calfile.read_text().splitlines()
       if line.strip() and not line.startswith('*')]
assert len(cal)>1 and all(0<a[0]<b[0] for a,b in zip(cal,cal[1:]))
signals = json.loads((kit/'Signals/signals.json').read_text())
html = (here/'index.html').read_text()
for key, value in dict(SERIAL=calfile.stem,CAL=json.dumps(cal),SIGNALS=json.dumps(signals),
                       DSP=(here/'dsp.js').read_text(), UI=(here/'ui.js').read_text()).items():
    html = html.replace('@@'+key+'@@',value)
assert '@@' not in html
(kit/'Cabin.html').write_text(html)
files = ['Cabin.html','Signals/signals.json']+['Signals/Cabin-'+s['name']+'.wav' for s in signals.values()]
(kit/'plan.html').write_text((here/'plan.html').read_text().replace('@@SERIAL@@',calfile.stem))
files.append('plan.html')
for f in (calfile,root/'plan.pdf',here/'README.md'):
    shutil.copyfile(f,kit/f.name)
    files.append(f.name)

def archive(label,folder,names):
    manifest = ''.join(hashlib.sha256((folder/f).read_bytes()).hexdigest()+'  '+f+'\n' for f in names)
    (folder/'SHA256SUMS').write_text(manifest)
    path = root/(label+'.zip')
    with zipfile.ZipFile(path,'w',zipfile.ZIP_DEFLATED) as z:
        for name in names+['SHA256SUMS']:
            z.write(folder/name,label+'/'+name)
    with zipfile.ZipFile(path) as z:
        assert z.testzip() is None
    print(path, path.stat().st_size)

archive('CarPlay-Cabin-Mac',kit,files)
if '--mmi' in sys.argv:
    lab = root/'mmi'
    shutil.copyfile(here/'README.md',lab/'README.md')
    archive('CarPlay-Cabin-QNX-LAB',lab,['README.md','cabin-rec','libcarplay_hook.so','libcarplay_apac.so','opus-LICENSE.txt'])
