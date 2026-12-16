#!/usr/bin/env python3
"""Real-process lifecycle checks; DNS-SD itself is exercised in the QNX fixture."""
import os
import fcntl
import re
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
DEPLOY = HERE.parents[1] / 'deploy/smartphone_integrator'


def sandbox_script(name, root):
    """Copy an SI callback with its absolute HU paths moved under root."""
    # One pass: root itself may live under /tmp and must not be rewritten.
    text = re.sub(r'(?<![\w.}])/(etc/scripts|tmp|ramdisk)/', lambda m: f'{root}{m.group(0)}',
                  (DEPLOY / name).read_text())
    script = root / name
    script.write_text(text)
    script.chmod(0o755)
    return script


def close_standard_fds():
    for fd in (0, 1, 2):
        try: os.close(fd)
        except OSError: pass


def script_checks(root):
    """SI cleanup callbacks: closed descriptors, generation log, managed mDNS."""
    for path in ('etc/scripts', 'tmp', 'ramdisk'):
        (root / path).mkdir(parents=True)
    calls = root / 'calls'
    def stub(name, rc=0, fenced=True):
        script = root / 'etc/scripts' / name
        # Writing to stdout/stderr must work even when SI passed none. Only a
        # generation-aware (fenced) stopncm.sh names NCM_EXPECT_GENERATION.
        generation = '${NCM_EXPECT_GENERATION:-}' if fenced else ''
        script.write_text('#!/bin/sh\necho out; echo err >&2\n'
                          f'echo "{name} gen={generation} delay=${{NCM_STOP_DELAY:-}} '
                          f'stdin=$(readlink /proc/$$/fd/0)" >> {calls}\nexit {rc}\n')
        script.chmod(0o755)
    def called(): return calls.read_text().splitlines() if calls.exists() else []
    log = root / 'tmp/carplay_wrapper.log'
    def logged(): return log.read_text().splitlines() if log.exists() else []
    def fresh():
        calls.unlink(missing_ok=True); log.unlink(missing_ok=True)
    def run(script, closed=False, env=None):
        return subprocess.run(['/bin/sh', str(script)], env=dict(os.environ, **(env or {})),
                              preexec_fn=close_standard_fds if closed else None,
                              stdin=None if closed else subprocess.DEVNULL,
                              stdout=None if closed else subprocess.DEVNULL,
                              stderr=None if closed else subprocess.DEVNULL, timeout=10)
    ncm = sandbox_script('carplay_ncm_cleanup.sh', root)
    generation = root / 'tmp/ncm_session_generation'
    for closed in (False, True):
        for rc in (0, 7):
            fresh(); stub('stopncm.sh', rc)
            generation.write_text('0:0x1:0x1:100\n')
            # The SI-visible result never depends on the descriptors or on the
            # background teardown, whose own result is logged with its generation.
            assert run(ncm, closed).returncode == 0
            wait_for(lambda: len(logged()) == 2)
            assert called() == ['stopncm.sh gen=0:0x1:0x1:100 delay=0 stdin=/dev/null'], called()
            first, second = sorted(logged(), key=lambda line: 'teardown rc=' in line)
            assert ' generation=0:0x1:0x1:100 source=session teardown_pid=' in first and first.endswith(' rc=0'), first
            assert second.endswith(f' generation=0:0x1:0x1:100 teardown rc={rc}'), second
            assert first.split()[1] == second.split()[1] and first.split()[1].startswith('pid=')
            assert not generation.exists()
    # Without a session record the interface generation is the fallback.
    fresh(); stub('stopncm.sh')
    (root / 'tmp/ncm_generation_carplay0').write_text('0:0x1:0x1:200\n')
    assert run(ncm, True).returncode == 0
    wait_for(lambda: len(logged()) == 2)
    assert called() == ['stopncm.sh gen=0:0x1:0x1:200 delay=0 stdin=/dev/null']
    assert any(' source=interface ' in line for line in logged())
    (root / 'tmp/ncm_generation_carplay0').unlink()
    # No generation at all: a fenced stopncm.sh must not run (it would destroy
    # carplay0 by name); an unfenced stock one keeps its stock call and result.
    fresh(); stub('stopncm.sh', 5)
    assert run(ncm, True).returncode == 0 and not called()
    assert logged()[0].endswith('generation=none; interface already gone rc=0')
    fresh(); stub('stopncm.sh', 5, fenced=False)
    assert run(ncm, True).returncode == 5
    assert called() == ['stopncm.sh gen= delay= stdin=/dev/null']
    fresh(); (root / 'tmp/carlife_active').touch(); generation.write_text('0:0x1:0x1:300\n')
    assert run(ncm, True).returncode == 5 and called() == ['stopncm.sh gen= delay= stdin=/dev/null']
    assert generation.exists() and logged()[0].endswith('carlife active; stock stopncm')
    (root / 'tmp/carlife_active').unlink(); generation.unlink()

    cleanup = sandbox_script('carplay_cleanup.sh', root)
    marker = root / 'tmp/carplay_mdns_managed'
    pps = root / 'ramdisk/pps/iap2/routeguidance'
    stub('carplay_cleanup.sh')
    owner = subprocess.Popen(['sleep', '30'])
    try:
        for closed in (False, True):
            for body in (f'{owner.pid}\n', f'{owner.pid}\n99999\n'):
                # A live runtime owns mdnsd: the stock script (slay mdnsd) is not
                # run, and its PPS reset is done here instead (1-line or 2-line marker).
                fresh(); pps.unlink(missing_ok=True); marker.write_text(body)
                assert run(cleanup, closed).returncode == 0
                assert not called() and pps.read_text() == 'msgId::0x0000\npayloadLen::0\npayloadHex::\n'
                assert f'managed by wireless_runtime pid={owner.pid}' in logged()[0]
    finally:
        owner.kill(); owner.wait()
    # Dead owner, garbage or no marker: stock cleanup exactly as before.
    for content in (f'{owner.pid}\n', 'not-a-pid\n', '', '-1\n', None):
        fresh(); marker.unlink(missing_ok=True)
        if content is not None: marker.write_text(content)
        assert run(cleanup, True).returncode == 0
        assert called() == ['carplay_cleanup.sh gen= delay= stdin=/dev/null'], (content, called())
    marker.unlink(missing_ok=True)



def wait_for(check, timeout=6):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if check(): return
        time.sleep(.03)
    raise AssertionError('process event timeout')


def stop(p):
    if p.poll() is None: p.terminate()
    try: p.wait(timeout=5)
    except subprocess.TimeoutExpired: p.kill(); p.wait(); raise


def main():
    with tempfile.TemporaryDirectory(prefix='mdns-runtime-') as temp:
        root = Path(temp)
        binary = root / 'wireless_runtime'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1',
                        '-fsanitize=address,undefined', str(HERE / 'wireless_runtime.c'), '-o', str(binary)], check=True)
        fake = root / 'fake.py'
        fake.write_text('#!' + sys.executable + '\n' + '''import os,signal,sys,time
from pathlib import Path
root=Path(os.environ['FAKE_ROOT']); mode=Path(sys.argv[0]).name
def log(text):
 with (root/'events').open('a') as f: f.write(text+'\\n')
if mode=='probe':
 if os.environ.get('HANG_PROBE'):
  signal.signal(signal.SIGTERM,signal.SIG_IGN)
  while True: time.sleep(1)
 if os.environ.get('BAD_PROBE'): sys.exit(1)
 plan = root/'probe_plan'
 if plan.exists():
  lines = plan.read_text().splitlines()
  if lines:
   action = lines.pop(0)
   tmp = root/'probe_plan.pop'
   tmp.write_text('\\n'.join(lines) + ('\\n' if lines else ''))
   os.replace(tmp, plan)
   log('probe ' + action)
   if action == 'kill_mdns_hang':
    mp = root/'mdns.pid'
    if mp.exists():
     try: os.kill(int(mp.read_text()), signal.SIGKILL)
     except ProcessLookupError: pass
    signal.signal(signal.SIGTERM,signal.SIG_IGN)
    while True: time.sleep(1)
   if action == 'hang':
    signal.signal(signal.SIGTERM,signal.SIG_IGN)
    while True: time.sleep(1)
   if action == 'bad': sys.exit(1)
   if action == 'absent': sys.exit(2)
   sys.exit(0)
 sys.exit(0 if (root/'ready').exists() else 2)
if mode=='supervisor':
 assert os.environ.get('CP_MDNS_MANAGED')=='1'
 assert os.environ.get('CP_MDNS_BINARY')==str(root/'mdns')
def done(n,f):
 log(mode+' stop')
 if mode=='mdns' and (root/'ready').exists(): (root/'ready').unlink()
 sys.exit(0)
signal.signal(signal.SIGTERM,done)
(root/(mode+'.pid')).write_text(str(os.getpid()))
log(mode+' start')
if mode=='mdns' and not os.environ.get('NO_READY'): (root/'ready').touch()
while True: time.sleep(.1)
''')
        fake.chmod(0o755)
        for name in ('probe', 'mdns', 'supervisor', 'daemon'):
            (root / name).symlink_to(fake)
        base = dict(os.environ, FAKE_ROOT=str(root), CP_MDNS_PROBE=str(root / 'probe'),
                    CP_MDNS_BINARY=str(root / 'mdns'), CP_MDNS_LOCK=str(root / 'lock'),
                    CP_MDNS_RUN_DIR=str(root / 'run'), CP_MDNS_PROBE_MS='500',
                    CP_MDNS_MARKER=str(root / 'managed'),
                    CP_MDNS_READY_MS='600', CP_MDNS_HEALTH_MS='200',
                    CP_RUNTIME_STOP_MS='1000', CARPLAY_DIO_OWNER_LOCK=str(root / 'owner'),
                    CARPLAY_DIO_WIRED_PRIORITY_LOCK=str(root / 'priority'))
        def events(): return (root / 'events').read_text().splitlines() if (root / 'events').exists() else []
        def reset():
            for name in ('events', 'ready', 'mdns.pid', 'supervisor.pid', 'probe_plan', 'probe_plan.tmp', 'probe_plan.pop'):
                (root / name).unlink(missing_ok=True)
        def write_plan(*actions):
            tmp = root / 'probe_plan.tmp'
            tmp.write_text('\n'.join(actions) + '\n')
            os.replace(tmp, root / 'probe_plan')
        def launch(extra=None):
            return subprocess.Popen([str(binary), str(root / 'supervisor')], env=base | (extra or {}),
                                    stderr=None)
        reset(); p = launch()
        try:
            wait_for(lambda: 'supervisor start' in events())
            mdns_pid = int((root / 'mdns.pid').read_text())
            # The marker names the supervising runtime (line 1) and owned mdnsd (line 2).
            assert (root / 'managed').read_text() == f'{p.pid}\n{mdns_pid}\n'
            other = launch(); assert other.wait(timeout=3) == 75
            assert (root / 'managed').read_text() == f'{p.pid}\n{mdns_pid}\n'
            stop(p)
            assert p.returncode == 0
            assert events() == ['mdns start', 'supervisor start', 'supervisor stop', 'mdns stop']
            assert not (root / 'managed').exists()
        finally: stop(p)
        reset(); p = launch()
        try:
            wait_for(lambda: 'supervisor start' in events())
            with (root/'owner').open('w') as owner, (root/'priority').open('w') as priority:
                fcntl.lockf(owner,fcntl.LOCK_EX|fcntl.LOCK_NB)
                fcntl.lockf(priority,fcntl.LOCK_EX|fcntl.LOCK_NB)
                wait_for(lambda: 'supervisor stop' in events())
                # A factory wired owner runs unsupervised: stock cleanup applies.
                assert not (root / 'managed').exists()
                # Factory wired DIO may stop discovery before releasing locks.
                os.kill(int((root/'mdns.pid').read_text()),signal.SIGTERM)
                wait_for(lambda: 'mdns stop' in events())
                assert p.poll() is None and events().count('supervisor start')==1
                assert events().count('mdns start')==1
            wait_for(lambda: events().count('supervisor start')==2)
            assert events().count('mdns start')==2
            mdns_pid2 = int((root / 'mdns.pid').read_text())
            assert (root / 'managed').read_text() == f'{p.pid}\n{mdns_pid2}\n'
            stop(p); assert p.returncode==0
            assert events()==['mdns start','supervisor start','supervisor stop','mdns stop',
                              'mdns start','supervisor start','supervisor stop','mdns stop']
        finally: stop(p)
        reset()
        external = subprocess.Popen([str(root / 'mdns'), '-f'], env=base)
        try:
            wait_for(lambda: (root / 'ready').exists())
            p = launch()
            try:
                wait_for(lambda: 'supervisor start' in events())
                # Adopted external responder: 1-line marker (no owned mdnsd pid).
                assert (root / 'managed').read_text() == f'{p.pid}\n'
                (root / 'ready').unlink()
                assert p.wait(timeout=5) == 1
                assert external.poll() is None and 'mdns stop' not in events()
            finally: stop(p)
        finally: stop(external)
        # A still-held DIO lock prevents teardown of our owned responder.
        reset()
        with (root / 'owner').open('w') as owner:
            fcntl.lockf(owner, fcntl.LOCK_EX | fcntl.LOCK_NB)
            p = launch()
            mdns_pid = None
            try:
                wait_for(lambda: 'supervisor start' in events())
                mdns_pid = int((root / 'mdns.pid').read_text())
                stop(p)
                assert p.returncode == 1 and 'mdns stop' not in events()
                os.kill(mdns_pid, 0)
            finally:
                stop(p)
                if mdns_pid:
                    os.kill(mdns_pid, signal.SIGTERM)
                    wait_for(lambda: 'mdns stop' in events())
        reset(); p = launch()
        try:
            wait_for(lambda: 'supervisor start' in events())
            os.kill(int((root / 'mdns.pid').read_text()), signal.SIGKILL)
            assert p.wait(timeout=5) == 1
            assert 'supervisor stop' in events()
        finally: stop(p)
        for extra in ({'HANG_PROBE': '1'}, {'BAD_PROBE': '1'}, {'NO_READY': '1'}):
            reset(); p = launch(extra)
            try:
                assert p.wait(timeout=5) == 1
                assert 'supervisor start' not in events()
                if 'NO_READY' in extra: assert events() == ['mdns start', 'mdns stop']
                else: assert not events()
            finally: stop(p)
        reset(); p = launch({'NO_READY': '1'})
        try:
            wait_for(lambda: 'mdns start' in events())
            stop(p)
            assert events() == ['mdns start', 'mdns stop']
        finally: stop(p)
        # Without an argument the runtime supervises the installed $H/wireless-daemon.
        (root / 'wireless-daemon').symlink_to(fake)
        reset(); p = subprocess.Popen([str(binary)], env=base | {'H': str(root)})
        try:
            wait_for(lambda: 'wireless-daemon start' in events())
            stop(p)
            assert p.returncode == 0 and 'wireless-daemon stop' in events()
        finally: stop(p)
        extra_args = subprocess.run([str(binary), str(root / 'daemon'), 'extra'], env=base)
        assert extra_args.returncode == 78
        # SI mode retains the bootstrap across wired ownership and replaces a
        # responder lost to factory teardown without restarting the daemon.
        reset()
        with (root/'owner').open('w') as owner, (root/'priority').open('w') as priority:
            fcntl.lockf(owner,fcntl.LOCK_EX|fcntl.LOCK_NB)
            fcntl.lockf(priority,fcntl.LOCK_EX|fcntl.LOCK_NB)
            p = subprocess.Popen([str(binary),str(root/'daemon')],
                env=base|{'CP_SI_CONTROL':str(root/'si.sock')})
            try:
                wait_for(lambda: 'daemon start' in events())
                old = int((root/'mdns.pid').read_text())
                assert (root / 'managed').read_text() == f'{p.pid}\n{old}\n'
                os.kill(old,signal.SIGTERM)
                wait_for(lambda: events().count('mdns start')==2)
                mid = int((root/'mdns.pid').read_text())
                assert mid != old
                assert events().count('daemon start')==1 and p.poll() is None
                # SI mode keeps supervising across wired ownership and updates mdns pid.
                wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{mid}\n')
                # Issue #179: wired dio_manager unlinks /var/run/mdnsd/mdnsd on teardown
                # while our foreground mdnsd child is STILL alive (orphaned socket).
                # SI mode must stop the orphaned child, respawn mdnsd, update line 2,
                # and keep wireless-daemon alive uninterrupted.
                (root / 'ready').unlink()
                wait_for(lambda: events().count('mdns start') == 3)
                new = int((root/'mdns.pid').read_text())
                assert new != mid
                assert events().count('mdns stop') == 2
                assert events().count('daemon start') == 1 and p.poll() is None
                wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new}\n')
            finally: stop(p)
            assert not (root / 'managed').exists()
            # The live native DIO owns discovery at shutdown; our runtime must
            # preserve that responder, even though bootstrap has exited.
            assert p.returncode==1 and events().count('daemon stop')==1
            os.kill(int((root/'mdns.pid').read_text()),signal.SIGTERM)
            wait_for(lambda: events().count('mdns stop')==3)
        # Issue #193: startup readiness loop tolerates a transient probe timeout
        # (status=124) after launching owned mdnsd and still becomes ready before deadline.
        reset()
        write_plan('absent', 'hang', 'ok')
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                         'CP_MDNS_PROBE_MS': '500',
                                         'CP_MDNS_READY_MS': '3000'})
        try:
            wait_for(lambda: 'daemon start' in events(), timeout=8)
            assert events().count('probe hang') == 1 and events().count('probe ok') == 1
            assert p.poll() is None
            stop(p)
            assert p.returncode == 0
        finally: stop(p)
        # Issue #193: tolerate up to 2 consecutive mDNS probe timeouts (status=124),
        # resetting on a healthy probe, and only stop the daemon on the 3rd consecutive timeout.
        reset()
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                         'CP_MDNS_PROBE_MS': '500',
                                         'CP_MDNS_HEALTH_MS': '200'})
        try:
            wait_for(lambda: 'daemon start' in events())
            # 2 timeouts -> healthy -> 2 more timeouts -> healthy: daemon must stay alive.
            write_plan('hang', 'hang', 'ok', 'hang', 'hang', 'ok')
            wait_for(lambda: events().count('probe ok') == 2, timeout=12)
            assert p.poll() is None
            assert events().count('daemon start') == 1 and 'daemon stop' not in events()
            assert events().count('probe hang') == 4
            # Owned mdnsd dying during the 3rd consecutive timeout must restore mdns
            # and keep daemon alive in si_mode (not tear down wireless-daemon), even
            # if the first restore discovery probe hits a transient timeout (status=124).
            write_plan('hang', 'hang', 'kill_mdns_hang', 'hang', 'absent', 'ok')
            wait_for(lambda: events().count('mdns start') == 2 and events().count('probe ok') == 3, timeout=12)
            assert p.poll() is None
            assert events().count('daemon start') == 1 and 'daemon stop' not in events()
            assert events().count('probe hang') == 7 and events().count('probe kill_mdns_hang') == 1
            # 3 consecutive timeouts with live mdnsd must fail with exit=1 and stop daemon cleanly.
            write_plan('hang', 'hang', 'hang')
            assert p.wait(timeout=12) == 1
            assert events().count('probe hang') == 10
            assert events().count('daemon stop') == 1
            assert not (root / 'managed').exists()
        finally: stop(p)
        # Permanently unresponsive mDNS endpoint during SI restore must fail bounded (exit=1).
        reset()
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                         'CP_MDNS_PROBE_MS': '500',
                                         'CP_MDNS_HEALTH_MS': '200'})
        try:
            wait_for(lambda: 'daemon start' in events())
            write_plan('kill_mdns_hang', 'hang', 'hang', 'hang')
            assert p.wait(timeout=12) == 1
            assert events().count('probe kill_mdns_hang') == 1
            assert events().count('probe hang') == 3
            assert events().count('daemon stop') == 1
            assert not (root / 'managed').exists()
        finally: stop(p)
        # Issue #193: in si_mode with wired locks held, 3 consecutive probe timeouts
        # must exit(1) immediately (preserving wired mDNS) rather than hanging in wired-suspend.
        reset()
        with (root / 'owner').open('w') as owner, (root / 'priority').open('w') as priority:
            fcntl.lockf(owner, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.lockf(priority, fcntl.LOCK_EX | fcntl.LOCK_NB)
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                             'CP_MDNS_PROBE_MS': '500',
                                             'CP_MDNS_HEALTH_MS': '200'})
            try:
                wait_for(lambda: 'daemon start' in events())
                mdns_pid = int((root / 'mdns.pid').read_text())
                write_plan('hang', 'hang', 'hang')
                assert p.wait(timeout=12) == 1
                assert events().count('probe hang') == 3
                assert events().count('daemon stop') == 1
                assert 'mdns stop' not in events()
                os.kill(mdns_pid, 0)
            finally:
                stop(p)
                if (root / 'mdns.pid').exists():
                    try: os.kill(int((root / 'mdns.pid').read_text()), signal.SIGTERM)
                    except ProcessLookupError: pass
                    wait_for(lambda: 'mdns stop' in events())
        # Non-timeout probe error (status=1) still fails immediately on the first check.
        reset()
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                         'CP_MDNS_PROBE_MS': '500',
                                         'CP_MDNS_HEALTH_MS': '200'})
        try:
            wait_for(lambda: 'daemon start' in events())
            write_plan('bad')
            assert p.wait(timeout=8) == 1
            assert events().count('probe bad') == 1
            assert events().count('daemon stop') == 1
        finally: stop(p)
        script_checks(root / 'scripts')
    print('SI cleanup scripts: closed stdio (EBADF), generation+rc log, fenced/stock/CarLife paths, managed mDNS preserved, stale marker ignored passed')
    print('runtime ASan/UBSan: managed-mDNS marker, ready ordering, wired suspension/discovery recovery, external adoption, exclusive owner, busy DIO preservation, IPC loss, crash, probe deadline and cleanup passed')


if __name__ == '__main__': main()
