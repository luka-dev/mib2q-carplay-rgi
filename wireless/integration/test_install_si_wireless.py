#!/usr/bin/env python3
"""Exercise SI Stage 2 unified installer + idempotent rc.local autostart & rollback."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]
RC_LOCAL_REAL = REPO.parent / 'wifi_fix/rc.local'
INT = REPO / 'wireless/integration'


def write_checksums(stage: Path) -> None:
    lines = []
    for p in sorted(stage.rglob('*')):
        if p.is_file() and p.name != 'checksums.txt':
            lines.append(f'{hashlib.sha256(p.read_bytes()).hexdigest()} {p.relative_to(stage)}\n')
    (stage / 'checksums.txt').write_text(''.join(lines))


def build_mock_stage(stage: Path) -> tuple[dict[str, bytes], dict[str, bytes]]:
    replaced_payloads = {
        'bin/btstack': ('/mnt/app/eso/bin/apps/btstack', 'reference/btstack', b'GRAFT-BTSTACK'),
        'si/si_startup': ('/mnt/app/eso/bin/apps/smartphone_integrator', 'reference/smartphone_integrator', b'SI-STARTUP-EXEC'),
        'pf/pf.conf': ('/mnt/system/etc/pf.conf', 'reference/pf.conf', b'pf-wireless-main\n'),
        'pf/pf.ecm0.conf': ('/mnt/system/etc/pf.ecm0.conf', 'reference/pf.ecm0.conf', b'pf-wireless-ecm0\n'),
        'pf/pf.mlan0.conf': ('/mnt/system/etc/pf.mlan0.conf', 'reference/pf.mlan0.conf', b'pf-wireless-mlan0\n'),
        'pf/pf.ppp0.conf': ('/mnt/system/etc/pf.ppp0.conf', 'reference/pf.ppp0.conf', b'pf-wireless-ppp0\n'),
        'integration/carplay_startup.sh': ('/mnt/app/root/hooks/carplay_startup.sh', 'reference/carplay_startup.sh', b'#!/bin/sh\n# wireless-wrapper\n'),
    }
    originals: dict[str, bytes] = {}
    for rel, (target, ref_rel, new_bytes) in replaced_payloads.items():
        (stage / rel).parent.mkdir(parents=True, exist_ok=True)
        (stage / rel).write_bytes(new_bytes)
        orig_bytes = b'ORIG:' + target.encode() + b'\n'
        (stage / ref_rel).parent.mkdir(parents=True, exist_ok=True)
        (stage / ref_rel).write_bytes(orig_bytes)
        originals[target] = orig_bytes

    owned_payloads = {
        'si/smartphone_integrator': b'SI-STAGE2-ELF',
        'si/libsi_adapter.so': b'SI-ADAPTER-SO',
        'bin/dio_owner_exec': b'DIO-OWNER-EXEC',
        'bin/wireless_runtime': b'WIRELESS-RUNTIME',
        'bin/mhi2q_mdns_probe': b'MDNS-PROBE',
        'lib/libdio_receiver_bridge.so': b'BRIDGE-SO',
        'lib/libcarplay_wireless_stock210.so': b'WIRELESS-HOOK-SO',
        'lib/libcarplay_wireless_apac.so': b'WIRELESS-APAC-SO',
    }
    for rel, data in owned_payloads.items():
        (stage / rel).parent.mkdir(parents=True, exist_ok=True)
        (stage / rel).write_bytes(data)

    daemon = stage / 'bin/mhi2q-wireless-daemon'
    daemon.write_text('#!/bin/sh\n[ "$1" = --check-config ] && [ -n "${MHI2Q_CP_MODEL:-}" ]\n')
    daemon.chmod(0o755)

    for script_name in ('wireless_si_runtime.sh', 'pf_reload_wireless.sh', 'rc_local_manage.sh', 'install_si_wireless.sh'):
        dst = stage / 'integration' / script_name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(INT / script_name, dst)
        dst.chmod(0o755)

    (stage / 'integration/wireless_carplay.env').write_text(
        "export MHI2Q_CP_RECEIVER=stock210\n"
        "export MHI2Q_CP_SOURCE_VERSION=210.81\n"
        "export MHI2Q_CP_AIRPLAY_PORT=5000\n"
        "export MHI2Q_CP_SI_CONTROL=/tmp/mhi2q_si_control.sock\n"
        "export MHI2Q_CP_WIRELESS_HOOK=/mnt/app/root/hooks/libcarplay_wireless_stock210.so\n"
        "export MHI2Q_CP_WIRELESS_APAC=/mnt/app/root/hooks/libcarplay_wireless_apac.so\n"
        "export MHI2Q_CP_PAIRING_DIR=/mnt/persist/mhi2q-carplay/pairing\n"
        "export MHI2Q_CP_MODEL=''\n"
    )
    (stage / 'baseline-status.txt').write_text('pending\n')

    protected = {
        '/mnt/app/root/hooks/libcarplay_hook.so': b'EXISTING-WIRED-HOOK',
        '/mnt/app/root/hooks/libcarplay_apac.so': b'EXISTING-WIRED-APAC',
    }
    (stage / 'untouched.txt').write_text(''.join(
        f'{hashlib.sha256(data).hexdigest()} {path}\n' for path, data in protected.items()
    ))
    write_checksums(stage)
    return originals, protected


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='si-wireless-install-') as temp:
        stage, root = Path(temp) / 'stage', Path(temp) / 'root'
        stage.mkdir(); root.mkdir()
        originals, protected = build_mock_stage(stage)

        boot_stock = (
            b'#!/bin/sh\n'
            b'waitfor_quick /mnt/persist/img_ver.txt $TIMEOUT\n'
            b'waitfor_quick /mnt/media $TIMEOUT\n\n'
            b'sh /etc/boot/startup.sh &\n'
        )
        boot_with_hook = (
            boot_stock
            + b'[ -x /mnt/app/root/rc.local ] && on -p 10 /mnt/app/root/rc.local &\n'
        )
        rc_orig = (
            RC_LOCAL_REAL.read_bytes()
            if RC_LOCAL_REAL.is_file()
            else b'#!/bin/sh\nLOG=/tmp/rc.local.log\nrespawn() { :; }\nrespawn /bin/sh /eso/bin/wlan_watchdog.sh\necho "rc.local: done" >> "$LOG"\n'
        )
        for path, data in {
            **originals,
            **protected,
            '/mnt/app/root/rc.local': rc_orig,
            '/mnt/system/etc/boot/boot.sh': boot_with_hook,
        }.items():
            target = root / path.lstrip('/')
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
        (root / 'mnt/persist').mkdir(parents=True)
        (root / 'tmp').mkdir()

        installer = stage / 'integration/install_si_wireless.sh'
        rc_mgr = stage / 'integration/rc_local_manage.sh'
        rc_target = root / 'mnt/app/root/rc.local'
        boot_target = root / 'mnt/system/etc/boot/boot.sh'

        def run(action: str, ok: bool, fail_path: str = '') -> str:
            res = subprocess.run(
                ['sh', str(installer), action],
                text=True, capture_output=True,
                env=dict(os.environ, MHI2Q_STAGE=str(stage), MHI2Q_TARGET_ROOT=str(root),
                         MHI2Q_TEST_FAIL_PATH=fail_path),
            )
            assert (res.returncode == 0) == ok, (action, res.returncode, res.stdout, res.stderr)
            return res.stdout + res.stderr

        def assert_clean(expected_rc: bytes | None = rc_orig, expected_boot: bytes = boot_with_hook) -> None:
            for path, data in {**originals, **protected}.items():
                assert (root / path.lstrip('/')).read_bytes() == data, path
            if expected_rc is None:
                assert not rc_target.exists(), 'installer-created rc.local not removed on rollback'
            else:
                assert rc_target.read_bytes() == expected_rc, 'rc.local not restored byte-identically'
            assert boot_target.read_bytes() == expected_boot, 'boot.sh not restored byte-identically'
            assert not list(root.rglob('*.si-wireless-prev'))
            assert not list(root.rglob('*.si-wireless-created'))
            assert not list(root.rglob('*.carplay-stock'))
            assert not list(root.rglob('*.carplay-created'))
            assert not list(root.rglob('.mhi2q-si-new.*'))
            assert not (root / 'mnt/persist/.mhi2q_si_wireless_install.lock').exists()
            assert not (root / 'mnt/app/root/si-wireless-stage2/libsi_adapter.so').exists()

        # 1. Preflight guards
        assert 'baseline not captured' in run('preflight', False)
        (stage / 'baseline-status.txt').write_text('verified\n')
        write_checksums(stage)
        assert 'incomplete' in run('preflight', False)
        env_file = stage / 'integration/wireless_carplay.env'
        env_file.write_text(env_file.read_text().replace("MHI2Q_CP_MODEL=''", "MHI2Q_CP_MODEL=MHI2Q"))
        write_checksums(stage)
        run('preflight', True)
        assert_clean()

        # 2. Injected mid-install failures trigger full atomic rollback
        for fail_path in (
            '/mnt/app/root/si-wireless-stage2/libsi_adapter.so',
            '/mnt/app/eso/bin/apps/smartphone_integrator',
            '/mnt/system/etc/pf.conf',
            '/mnt/app/root/rc.local',
            '/mnt/system/etc/boot/boot.sh',
        ):
            assert 'automatic rollback' in run('install', False, fail_path)
            assert_clean()

        # 3. Clean install + idempotent rc.local verification (existing boot.sh hook untouched)
        run('install', True)
        rc_after = rc_target.read_text()
        assert 'wlan_watchdog.sh' in rc_after
        assert 'wireless_si_runtime.sh' in rc_after
        assert 'pf_reload_wireless.sh' in rc_after
        assert rc_after.index('wireless_si_runtime.sh') < rc_after.index('echo "rc.local: done"')
        assert boot_target.read_bytes() == boot_with_hook
        assert not (root / 'mnt/system/etc/boot/boot.sh.carplay-stock').exists()
        assert not (root / 'mnt/system/etc/boot/boot.sh.si-wireless-prev').exists()
        assert (root / 'mnt/app/root/rc.local.carplay-stock').read_bytes() == rc_orig
        subprocess.run(['sh', '-n', str(rc_target)], check=True)
        assert (root / 'mnt/app/root/hooks/wireless_carplay.env').stat().st_mode & 0o777 == 0o600
        assert (root / 'mnt/persist/mhi2q-carplay').stat().st_mode & 0o777 == 0o700
        assert (root / 'mnt/persist/mhi2q-carplay/pairing').stat().st_mode & 0o777 == 0o700
        assert (root / 'mnt/app/root/si-wireless-stage2/libsi_adapter.so').read_bytes() == b'SI-ADAPTER-SO'
        assert (root / 'mnt/app/eso/bin/apps/smartphone_integrator').read_bytes() == b'SI-STARTUP-EXEC'

        # Re-running rc_local_manage.sh install must be 100% idempotent
        subprocess.run(['sh', str(rc_mgr), 'install', str(rc_target), str(boot_target)], check=True)
        assert rc_target.read_text() == rc_after, 'rc_local_manage install not idempotent'
        assert rc_target.read_text().count('# >>> mhi2q-wireless-carplay-autostart >>>') == 1
        assert boot_target.read_bytes() == boot_with_hook

        # 4. Rollback restores everything cleanly (and double rollback is idempotent)
        run('rollback', True)
        assert_clean()
        run('rollback', True)
        assert_clean()

        # 5. User edits rc.local AFTER install -> rollback preserves user's new line!
        run('install', True)
        custom_line = '# user custom line after install\nrespawn /bin/sh /mnt/app/root/my_tool.sh\n'
        rc_target.write_text(rc_target.read_text() + custom_line)
        run('rollback', True)
        rc_post = rc_target.read_text()
        assert '# >>> mhi2q-wireless-carplay-autostart >>>' not in rc_post
        assert 'wireless_si_runtime.sh' not in rc_post
        assert 'my_tool.sh' in rc_post and 'wlan_watchdog.sh' in rc_post
        assert boot_target.read_bytes() == boot_with_hook
        subprocess.run(['sh', '-n', str(rc_target)], check=True)

        # 6. Pure stock HU: NO rc.local AND unhooked stock boot.sh -> creates rc.local + hooks boot.sh,
        #    and full rollback deletes installer-created rc.local and restores stock boot.sh byte-identically!
        rc_target.unlink()
        boot_target.write_bytes(boot_stock)
        run('preflight', True)
        assert_clean(expected_rc=None, expected_boot=boot_stock)
        run('install', True)
        rc_fresh = rc_target.read_text()
        boot_fresh = boot_target.read_text()
        assert 'respawn()' in rc_fresh and 'wireless_si_runtime.sh' in rc_fresh
        assert '[ -x /mnt/app/root/rc.local ] && on -p 10 /mnt/app/root/rc.local &' in boot_fresh
        assert boot_fresh.index('sh /etc/boot/startup.sh &') < boot_fresh.index('/mnt/app/root/rc.local')
        assert (root / 'mnt/system/etc/boot/boot.sh.carplay-stock').read_bytes() == boot_stock
        assert (root / 'mnt/app/root/rc.local.carplay-created').exists()
        subprocess.run(['sh', '-n', str(rc_target)], check=True)
        subprocess.run(['sh', '-n', str(boot_target)], check=True)
        subprocess.run(['sh', str(rc_mgr), 'check', str(rc_target), str(boot_target)], check=True)
        # Re-run install idempotently on stock-created rc.local + hooked boot.sh
        subprocess.run(['sh', str(rc_mgr), 'install', str(rc_target), str(boot_target)], check=True)
        assert rc_target.read_text() == rc_fresh
        assert boot_target.read_text() == boot_fresh
        # Rollback returns stock HU to exact clean state (no rc.local, stock boot.sh)
        run('rollback', True)
        assert_clean(expected_rc=None, expected_boot=boot_stock)

        # 6b. Stock HU where user adds custom line to installer-created rc.local -> rollback keeps both rc.local and boot hook
        run('install', True)
        rc_target.write_text(rc_target.read_text() + custom_line)
        run('rollback', True)
        assert rc_target.exists()
        assert 'wireless_si_runtime.sh' not in rc_target.read_text()
        assert 'my_tool.sh' in rc_target.read_text()
        assert '/mnt/app/root/rc.local' in boot_target.read_text()
        assert not (root / 'mnt/system/etc/boot/boot.sh.carplay-stock').exists()
        assert not (root / 'mnt/app/root/rc.local.carplay-created').exists()
        assert not (root / 'mnt/system/etc/boot/boot.sh.si-wireless-prev').exists()
        assert not (root / 'mnt/app/root/rc.local.si-wireless-created').exists()

        # 6c. Legacy .si-wireless-prev / .si-wireless-created markers migrate cleanly on rollback
        rc_target.unlink()
        boot_target.write_bytes(boot_stock)
        run('install', True)
        (root / 'mnt/system/etc/boot/boot.sh.carplay-stock').rename(
            root / 'mnt/system/etc/boot/boot.sh.si-wireless-prev'
        )
        (root / 'mnt/app/root/rc.local.carplay-created').rename(
            root / 'mnt/app/root/rc.local.si-wireless-created'
        )
        run('rollback', True)
        assert_clean(expected_rc=None, expected_boot=boot_stock)

        # 7. Corrupted bundle rejected before mutation
        (stage / 'pf/pf.conf').write_bytes(b'corrupted')
        assert 'checksum mismatch' in run('preflight', False)

    print('SI Stage 2 installer + idempotent rc.local/boot.sh autostart & rollback: ALL PASS')


if __name__ == '__main__':
    main()
