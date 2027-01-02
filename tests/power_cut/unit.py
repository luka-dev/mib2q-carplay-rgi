"""A small synthetic MHI2Q unit and M.I.B. card for the installer power-cut test.

No firmware file is needed: every stock binary is a few bytes that the simulated patchers in
mp.py recognize. The shell scripts and their text patches, stock_guard.py and the file handling
of wifi_runtime.py are the real ones.
"""
import os
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mp import SI_STOCK, SI_STARTUP

ROOT = Path(__file__).resolve().parents[2]
SI_DIR = ROOT / 'deploy/smartphone_integrator'
NCM = ROOT / 'deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087'
JARS = 'app/eso/hmi/lsd/jars/'
HOOKS = 'app/root/hooks/'
WIFI = 'app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so'
TRAIN = 'MHI2Q_US_AUG22_P5087'

DIO = '''        "nmea":"0x0003",
        ## 0x5000/* StartNowPlayingUpdates */
        "MessagesSentByAccessory":["0x5000", "0x5002", "0x4C05"],
        "MessagesReceivedFromDevice":["0x4E09", "0x5001", "0x4C04"],
'''
SI_JSON = '''{
    "usb":{
        "otgStackCleanupScript":"/etc/scripts/stopncm.sh",
    },
    "children":{
        "carplay":{
            "exec":"/eso/bin/apps/dio_manager"
        }
    }
}
'''
MEDIA_JSON = '''{
    "controller":{
        "media_app":{
            "executable":"media",
            "path":"@UNIT@/mnt/app/eso/bin/apps",
            "envs":["GRAPHICS_ROOT=/proc/boot"]
        }
    }
}
'''
BOOT = '''#!/bin/sh
/etc/boot/setup.sh
/etc/boot/startup.sh &
echo boot done
'''
PF = re.compile(rb'pass in quick on carplay0 proto tcp from any to any port|# WLAN to WLAN traffic$|block in quick on \$wlan_if from any')


def elf(name):
    return b'\x7fELF' + ('stock ' + name + ' ').encode() * 40


def stock_files():
    """{path below /mnt: (mode, content)} of a unit that never had the mod."""
    files = {
        JARS + 'stock.jar': b'stock jar ' * 40,
        JARS + 'lang_data.zip': b'stock language tables ' * 40,
        'app/eso/bin/apps/smartphone_integrator': SI_STOCK,
        'app/eso/bin/apps/btstack': elf('btstack'),
        'app/eso/lib/libairplay.so': elf('libairplay'),
        'app/eso/lib/libdm_modMain.so': elf('libdm_modMain'),
        'app/armle/lib/dll/deva-ctrl-qc.so': elf('deva'),
        'app/armle/usr/sbin/mcd': elf('mcd'),
        WIFI: elf('wifi'),
        'system/etc/acdb/mmx2_8064/Speaker_cal.acdb': elf('acdb'),
        'system/etc/mcd.conf': (ROOT / 'mcd/mcd.conf.stock').read_bytes(),
        'system/etc/eso/production/smartphone_integrator.json': SI_JSON.encode(),
        'system/etc/eso/production/dio_manager.json': DIO.encode(),
        'system/etc/eso/production/medialauncher.json': MEDIA_JSON.encode(),
        # the two command lines patch_ncm looks for, instead of 350 lines to walk in every run
        'system/etc/usblauncher_otg.lua': b''.join(
            line for line in (NCM / 'stock/usblauncher_otg.lua').read_bytes().splitlines(True) if b'ncm.sh' in line),
        'system/etc/scripts/startncm.sh': (NCM / 'stock/startncm.sh').read_bytes(),
        'system/etc/scripts/stopncm.sh': (NCM / 'stock/stopncm.sh').read_bytes(),
        'system/etc/boot/boot.sh': BOOT.encode(),
    }
    for name in ('pf.conf', 'pf.ecm0.conf', 'pf.mlan0.conf', 'pf.ppp0.conf'):
        # only the lines patch_pf looks at: the whole profiles would triple the run time
        lines = (ROOT / 'deploy/pf/stock' / name).read_bytes().splitlines(True)
        files['system/etc/' + name] = b''.join(line for line in lines if PF.match(line))
    executable = re.compile(r'\.sh$|\.so$|/bin/|/sbin/')
    state = {p: (0o755 if executable.search(p) else 0o644, data) for p, data in files.items()}
    state['app/root'] = None
    return state


def payload_files(version):
    """{path below /: content} of the card's root tree, as prepare_install.sh stages it."""
    blob = lambda name: ('payload %s %s ' % (version, name)).encode() * 40
    # one or two files of each kind: every payload file takes the same path through the installer
    files = {'mnt/' + HOOKS + n: blob(n) for n in (
        'libcarplay_hook.so', 'maneuver_render', 'libcarplay_usb_upmix.so')}
    for path in [SI_DIR / 'carplay.env', SI_DIR / 'carplay_startup.sh', SI_DIR / 'carplay_ncm_cleanup.sh']:
        files['mnt/' + HOOKS + path.name] = path.read_bytes() + ('# %s\n' % version).encode()
    for name in ('carplay_hook.jar', 'carplay_hook_cn.jar'):
        files['mnt/' + JARS + name] = blob(name)
    files['mnt/app/eso/hmi/lsd/images/HMIEarlyAppsEvoHigh/2199999.png'] = blob('image')
    return files


def put(path, data, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    path.chmod(mode)


class Unit:
    """One unit tree in `base`, with the install and uninstall cards rewritten to act on it."""

    def __init__(self, base, shell):
        self.base = Path(base)
        self.shell = shell
        self.mnt = self.base / 'mnt'
        self.bin = self.base / 'bin'
        self.rules = self.base / 'rules'
        self.env = {
            'PATH': os.environ.get('PATH', ''), 'CARPLAY_SAVE_WAIT': '0', 'CARPLAY_WIFI_WAIT': '0',
            'CARPLAY_MICROPYTHON': str(self.bin / 'micropython'), 'CARPLAY_MFI_PROBE': str(self.bin / 'no_mfi'),
            'E2P_READ': 'cat %s/e2p' % self.base, 'E2P_USB_READ': 'echo 0x00000104 e4',
            'E2P_CAR_READ': 'echo 0x000000f1 11 94 53', 'E2P_AMP_READ': 'echo 0x000000fc 02',
        }
        train = TRAIN.encode() + bytes(25 - len(TRAIN))
        put(self.base / 'e2p', b'0x000003a0 ' + train.hex(' ').encode() + b'\n')
        for name in ('mount', 'slay'):
            put(self.bin / name, b'#!/bin/sh\nexit 0\n', 0o755)
        # /tmp is /dev/shmem on the unit, where mkdir and rename fail, and rmdir is avoided (docs/LANDMINES.md)
        put(self.rules / 'mkdir', ('#!/bin/sh\nfor a; do case $a in "%s"/tmp/*) echo "mkdir: $a: Function not implemented" >&2; '
                                   'exit 1;; esac; done\nexec /bin/mkdir "$@"\n' % self.base).encode(), 0o755)
        put(self.rules / 'mv', ('#!/bin/sh\nfor a; do case $a in "%s"/tmp/*) echo "mv: $a: Function not implemented" >&2; '
                                'exit 1;; esac; done\nexec /bin/mv "$@"\n' % self.base).encode(), 0o755)
        put(self.rules / 'rmdir', b'#!/bin/sh\necho "rmdir: not found" >&2\nexit 127\n', 0o755)
        put(self.bin / 'no_mfi', b'#!/bin/sh\nexit 1\n', 0o755)
        mp = Path(__file__).with_name('mp.py')
        put(self.bin / 'micropython',
            ('#!/bin/sh\nexec "%s" -I -S "%s" "%s" "$@"\n' % (sys.executable, mp, self.base)).encode(), 0o755)

    def shell_text(self, path):
        """A card script with every unit path moved below this tree."""
        text = path.read_text()
        text = text.replace('PATH=/proc/boot:', 'PATH=@UNIT@/bin:@UNIT@/rules:/proc/boot:')
        text = text.replace('dest=/${f#./}', 'dest=@UNIT@/${f#./}')
        text = text.replace('WIFI_STACK=/sbin/', 'WIFI_STACK=@UNIT@/sbin/')
        text = text.replace('sleep 1', '/bin/sleep 0.02')   # polls for a finished E2P read
        text = re.sub(r'(?<![\w}])/(mnt|tmp|net|HBpersistence|ramdisk)/', r'@UNIT@\g<0>', text)
        text = text.replace('/bin/sh "', self.shell + ' "')
        return text.replace('@UNIT@', str(self.base)).encode()

    def cards(self, version='new'):
        card = self.base / 'card' / version
        res = card / 'carplay'
        put(card / 'custom.sh', self.shell_text(ROOT / 'install_MoreIncredibleBash/mod/custom.sh'))
        payload = payload_files(version)
        for name, data in payload.items():
            put(res / 'root' / name, data)
        put(res / 'manifest.txt', ''.join('./%s\n' % n for n in sorted(payload)).encode())
        for name in ('installer_wifi.sh', 'rc_local_manage.sh'):
            put(res / name, self.shell_text(ROOT / 'wireless/integration' / name))
        put(res / 'stock_guard.sh', self.shell_text(ROOT / 'deploy/binpatch/stock_guard.sh'))
        for path in sorted((ROOT / 'deploy/binpatch').glob('*.py')):
            put(res / path.name, path.read_bytes())
        put(res / 'carplay_lang.py', b'')
        put(res / 'carplay_child.json', (SI_DIR / 'carplay_child.json').read_bytes())
        for kind in ('stock', 'payload'):
            for name in ('startncm.sh', 'stopncm.sh', 'usblauncher_otg.lua'):
                put(res / 'ncm' / kind / name, (NCM / kind / name).read_bytes())
        wireless = res / 'wireless'
        put(wireless / 'manifest.json', b'{}')
        put(wireless / 'si_startup', SI_STARTUP + version.encode(), 0o755)
        put(wireless / 'si/libsi_adapter.so', b'adapter ' + version.encode(), 0o755)
        for name in ('wireless-daemon', 'dio_owner_exec', 'wireless_runtime', 'mdns_probe',
                     'wireless_autoconf', 'carplay_install_prep', 'wireless_si_runtime.sh'):
            put(wireless / 'hooks' / name, ('hook %s %s' % (version, name)).encode(), 0o755)
        put(wireless / 'hooks/rc_local_manage.sh', (res / 'rc_local_manage.sh').read_bytes(), 0o755)
        put(wireless / 'mfi/certificate.p7b', b'certificate')
        put(wireless / 'mfi/identity.pk8', b'key')

        removal = self.base / 'card/uninstall'
        put(removal / 'custom.sh', self.shell_text(ROOT / 'uninstall_MoreIncredibleBash/mod/custom.sh'))
        for name in ('stock_guard.sh', 'stock_guard.py', 'rc_local_manage.sh'):
            put(removal / 'carplay' / name, (res / name).read_bytes())
        return card

    def normal(self, data):
        return data.replace(str(self.base).encode(), b'@UNIT@')

    def read(self):
        """The persistent part of the unit: {path: (mode, content)}, directories as None."""
        state = {}
        for path in self.mnt.rglob('*'):
            rel = path.relative_to(self.mnt).as_posix()
            state[rel] = None if path.is_dir() else (path.stat().st_mode & 0o777, self.normal(path.read_bytes()))
        return state

    def write(self, state):
        """Boot into `state`: /mnt as given, everything in RAM gone."""
        for name in ('mnt', 'tmp', 'ramdisk'):
            shutil.rmtree(self.base / name, ignore_errors=True)
            (self.base / name).mkdir()
        (self.mnt / 'persist').mkdir()
        for rel in sorted(state):
            if state[rel] is None:
                (self.mnt / rel).mkdir(parents=True, exist_ok=True)
            else:
                mode, data = state[rel]
                put(self.mnt / rel, data.replace(b'@UNIT@', str(self.base).encode()), mode)
