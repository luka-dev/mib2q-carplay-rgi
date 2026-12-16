#!/usr/bin/env python3
"""Real-process lifecycle checks; DNS-SD itself is exercised in the QNX fixture."""
import os
import fcntl
import re
import socket
import struct
import threading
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
        strip_env = {'CP_MDNS_PRELOAD', 'CP_SI_CONTROL', 'CP_MDNS_IPC_HEALTH_MS',
                     'CP_MDNS_PROBE_TIMEOUT_LIMIT', 'HANG_PROBE', 'BAD_PROBE', 'NO_READY'}
        base = {k: v for k, v in os.environ.items() if k not in strip_env}
        base.update(FAKE_ROOT=str(root), CP_MDNS_PROBE=str(root / 'probe'),
                    CP_MDNS_BINARY=str(root / 'mdns'), CP_MDNS_LOCK=str(root / 'lock'),
                    CP_MDNS_RUN_DIR=str(root / 'run'), DNSSD_UDS_PATH=str(root / 'run/mdnsd'),
                    CP_MDNS_PROBE_MS='500', CP_MDNS_MARKER=str(root / 'managed'),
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
        # Issue #193 + Part #2: tolerate up to 2 consecutive mDNS probe timeouts (status=124),
        # resetting on a healthy probe; on the 3rd consecutive timeout when idle in si_mode,
        # restart ONLY the wedged owned mdnsd while keeping wireless-daemon alive uninterrupted.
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
            # 3 consecutive timeouts with live owned mdnsd while idle in si_mode must kill
            # and respawn ONLY mdnsd, update marker line 2, and keep daemon alive uninterrupted.
            mid_pid = int((root / 'mdns.pid').read_text())
            write_plan('hang', 'hang', 'hang')
            wait_for(lambda: events().count('mdns start') == 3 and events().count('mdns stop') == 1, timeout=12)
            new_pid = int((root / 'mdns.pid').read_text())
            assert new_pid != mid_pid
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n')
            assert p.poll() is None
            assert events().count('probe hang') == 10
            assert events().count('daemon start') == 1 and 'daemon stop' not in events()
            stop(p)
            assert p.returncode == 0
            assert events().count('daemon stop') == 1
            assert not (root / 'managed').exists()
        finally: stop(p)
        # Adopted external mdnsd (not owned) timing out 3 times in si_mode must fail closed
        # without ever signalling or killing the external responder.
        reset()
        external = subprocess.Popen([str(root / 'mdns'), '-f'], env=base)
        try:
            wait_for(lambda: (root / 'ready').exists())
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                             'CP_MDNS_PROBE_MS': '500',
                                             'CP_MDNS_HEALTH_MS': '200'})
            try:
                wait_for(lambda: 'daemon start' in events())
                assert (root / 'managed').read_text() == f'{p.pid}\n'
                write_plan('hang', 'hang', 'hang')
                assert p.wait(timeout=12) == 1
                assert events().count('probe hang') == 3
                assert events().count('daemon stop') == 1
                assert external.poll() is None and 'mdns stop' not in events()
            finally: stop(p)
        finally: stop(external)
        # Non-SI mode still fails closed on 3 consecutive probe timeouts.
        reset()
        p = launch({'CP_MDNS_PROBE_MS': '500', 'CP_MDNS_HEALTH_MS': '200'})
        try:
            wait_for(lambda: 'supervisor start' in events())
            write_plan('hang', 'hang', 'hang')
            assert p.wait(timeout=12) == 1
            assert events().count('probe hang') == 3
            assert events().count('supervisor stop') == 1
            assert events().count('mdns stop') == 1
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
        # Part #2: during an active CarPlay session (CARPLAY_DIO_OWNER_LOCK held) in si_mode,
        # mDNS probe timeouts must NEVER kill wireless-daemon or mdnsd; recovery is deferred
        # until the session ends, and triggers only after a fresh idle probe confirms the hang.
        reset()
        owner_f = (root / 'owner').open('w')
        try:
            fcntl.lockf(owner_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                             'CP_MDNS_PROBE_MS': '400',
                                             'CP_MDNS_HEALTH_MS': '200',
                                             'CP_MDNS_PROBE_TIMEOUT_LIMIT': '3'})
            try:
                wait_for(lambda: 'daemon start' in events())
                mdns_pid = int((root / 'mdns.pid').read_text())
                # 5 consecutive timeouts during active session: keep both daemon and mdns alive.
                write_plan('hang', 'hang', 'hang', 'hang', 'hang')
                wait_for(lambda: events().count('probe hang') == 5, timeout=12)
                assert p.poll() is None
                assert events().count('daemon start') == 1 and 'daemon stop' not in events()
                assert events().count('mdns start') == 1 and 'mdns stop' not in events()
                os.kill(mdns_pid, 0)
                # Once mDNS recovers during session, ACTUALLY releasing lock must NOT restart mdns.
                write_plan('ok')
                wait_for(lambda: events().count('probe ok') == 1, timeout=6)
                owner_f.close()
                time.sleep(0.7)
                assert p.poll() is None
                assert events().count('mdns start') == 1 and 'mdns stop' not in events()
                assert int((root / 'mdns.pid').read_text()) == mdns_pid
                # Re-lock owner, trigger deferral, then unlock WHILE a busy-started hang is
                # in flight followed by 'ok': busy-started hang must NOT restart mdns!
                owner_f = (root / 'owner').open('w')
                fcntl.lockf(owner_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                write_plan('hang', 'hang', 'hang', 'hang', 'ok')
                wait_for(lambda: events().count('probe hang') == 9, timeout=12)
                owner_f.close()
                wait_for(lambda: events().count('probe ok') == 2, timeout=8)
                assert p.poll() is None
                assert events().count('mdns start') == 1 and 'mdns stop' not in events()
                assert int((root / 'mdns.pid').read_text()) == mdns_pid
                # Re-lock owner, trigger deferral, then unlock with persistent hangs:
                # a fresh idle hang must restart ONLY owned mdns and keep daemon alive.
                owner_f = (root / 'owner').open('w')
                fcntl.lockf(owner_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                write_plan('hang', 'hang', 'hang', 'hang', 'hang', 'hang')
                wait_for(lambda: events().count('probe hang') == 13, timeout=12)
                assert p.poll() is None and events().count('mdns start') == 1
                write_plan('hang', 'hang')
                owner_f.close()
                wait_for(lambda: events().count('mdns start') == 2 and events().count('mdns stop') == 1, timeout=12)
                new_pid = int((root / 'mdns.pid').read_text())
                assert new_pid != mdns_pid
                wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n')
                assert p.poll() is None
                assert events().count('daemon start') == 1 and 'daemon stop' not in events()
                stop(p)
                assert p.returncode == 0
            finally: stop(p)
        finally:
            if not owner_f.closed: owner_f.close()
        # SI restore timeouts while CARPLAY_DIO_OWNER_LOCK is held must defer instead of
        # killing wireless-daemon, retain marker line 1, and recover cleanly once unlocked.
        reset()
        owner_f = (root / 'owner').open('w')
        try:
            fcntl.lockf(owner_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                             'CP_MDNS_PROBE_MS': '400',
                                             'CP_MDNS_HEALTH_MS': '200',
                                             'CP_MDNS_PROBE_TIMEOUT_LIMIT': '3'})
            try:
                wait_for(lambda: 'daemon start' in events())
                write_plan('kill_mdns_hang', 'hang', 'hang', 'hang', 'hang', 'hang')
                wait_for(lambda: events().count('probe hang') >= 4, timeout=12)
                assert p.poll() is None
                assert events().count('daemon start') == 1 and 'daemon stop' not in events()
                assert (root / 'managed').read_text().splitlines()[0] == str(p.pid)
                write_plan('absent', 'absent', 'ok')
                owner_f.close()
                wait_for(lambda: events().count('mdns start') == 2 and events().count('probe ok') == 1, timeout=12)
                new_pid = int((root / 'mdns.pid').read_text())
                wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n')
                assert p.poll() is None
                assert events().count('daemon start') == 1 and 'daemon stop' not in events()
                stop(p)
                assert p.returncode == 0
            finally: stop(p)
        finally:
            if not owner_f.closed: owner_f.close()
        # In si_mode with wired locks held during deferred timeout, SIGTERM still exits
        # promptly (exit=1 preserving wired mDNS) rather than hanging in wired-suspend.
        reset()
        with (root / 'owner').open('w') as owner, (root / 'priority').open('w') as priority:
            fcntl.lockf(owner, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.lockf(priority, fcntl.LOCK_EX | fcntl.LOCK_NB)
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=base | {'CP_SI_CONTROL': str(root / 'si.sock'),
                                             'CP_MDNS_PROBE_MS': '400',
                                             'CP_MDNS_HEALTH_MS': '200'})
            try:
                wait_for(lambda: 'daemon start' in events())
                mdns_pid = int((root / 'mdns.pid').read_text())
                write_plan('hang', 'hang', 'hang', 'hang')
                wait_for(lambda: events().count('probe hang') == 4, timeout=10)
                assert p.poll() is None
                stop(p)
                assert p.returncode == 1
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
        uds_checks(binary, root, fake)
        script_checks(root / 'scripts')
    print('SI cleanup scripts: closed stdio (EBADF), generation+rc log, fenced/stock/CarLife paths, managed mDNS preserved, stale marker ignored passed')
    print('in-process UDS probe: fork-isolated 42-byte DaemonVersion wire frame, fragmented replies, fast stat() + IPC cadence, stalled SIGKILL & shutdown stale-socket recovery (SI + non-SI + interrupted readiness + early restore death), replacement listener preservation (SI + non-SI + immediate swap + mid-stall swap + rename-back re-adoption), active-session & priority-lock serialization, busy readiness deferral & pending-child retention, unstable-reply rejection, steady-state transport_drop normalization, SIGCHLD=SIG_IGN safety, fail-closed unknown stale/non-socket/invalid-length/error replies and SIGPIPE safety passed')
    print('runtime ASan/UBSan: managed-mDNS marker, ready ordering, wired suspension/discovery recovery, external adoption, exclusive owner, busy DIO preservation, active-session timeout & restore deferral, busy-started probe guard, idle owned-mDNS restart, IPC loss, crash, probe deadline and cleanup passed')


def uds_checks(binary, parent_root, fake):
    """Real AF_UNIX fork-isolated DaemonVersion IPC probe (CP_MDNS_PROBE unset) & stat() cadence."""
    expected_req = struct.pack('>IIIIQI', 1, 14, 0, 13, 0, 0) + b'DaemonVersion\x00'
    assert len(expected_req) == 42

    root = parent_root / 'uds'
    root.mkdir()
    run_dir = root / 'run'
    sock_path = run_dir / 'mdnsd'
    assert len(str(sock_path).encode()) < 100, f'TMPDIR too long for sun_path: {sock_path}'
    (root / 'daemon').symlink_to(fake)

    uds_mdns = root / 'uds_mdns.py'
    uds_mdns.write_text('#!' + sys.executable + '\n' + '''import os, signal, socket, struct, sys, time
from pathlib import Path
root = Path(os.environ['UDS_ROOT'])
sock_path = Path(os.environ['DNSSD_UDS_PATH'])
expected = struct.pack('>IIIIQI', 1, 14, 0, 13, 0, 0) + b'DaemonVersion\\x00'
def log(msg):
    with (root / 'uds_events').open('a') as f: f.write(msg + '\\n')
ignore_term = (root / 'ignore_term').exists()
if ignore_term:
    (root / 'ignore_term').unlink(missing_ok=True)
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
else:
    def on_term(n, f):
        log('uds_mdns stop')
        # Mimic stock MU1316 mdnsd udsserver_exit: blindly unlink configured path on SIGTERM!
        sock_path.unlink(missing_ok=True)
        sys.exit(0)
    signal.signal(signal.SIGTERM, on_term)
(root / 'uds_mdns.pid').write_text(str(os.getpid()))
log('uds_mdns launch')
if (root / 'delay_bind').exists():
    (root / 'delay_bind').unlink(missing_ok=True)
    time.sleep(1.1)
sock_path.unlink(missing_ok=True)
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(str(sock_path))
if (root / 'delay_listen').exists():
    (root / 'delay_listen').unlink(missing_ok=True)
    time.sleep(0.25)
srv.listen(8)
log('uds_mdns start')
die_after_accept = (root / 'die_after_accept').exists()
if die_after_accept:
    (root / 'die_after_accept').unlink(missing_ok=True)
while True:
    conn, _ = srv.accept()
    if die_after_accept:
        log('uds_die_after_accept')
        os.kill(os.getpid(), signal.SIGKILL)
    mode = (root / 'uds_mode').read_text().strip() if (root / 'uds_mode').exists() else 'ok'
    if mode == 'drop':
        log('uds_req drop')
        conn.close()
        continue
    if mode == 'drop_slow':
        log('uds_req drop_slow')
        time.sleep(0.25)
        conn.close()
        continue
    req = b''
    while len(req) < 42:
        chunk = conn.recv(42 - len(req))
        if not chunk: break
        req += chunk
    if not req:
        # Connect-only UDS_OP_IDENT peer-PID check.
        conn.close()
        continue
    if req != expected:
        log(f'uds_bad_req {req.hex()}')
        conn.close()
        continue
    mode = (root / 'uds_mode').read_text().strip() if (root / 'uds_mode').exists() else 'ok'
    log(f'uds_req {mode}')
    with (root / 'uds_req_times').open('a') as tf:
        tf.write(f'{time.monotonic():.4f} {mode}\\n')
    if mode == 'stall':
        try:
            conn.settimeout(2.0)
            while conn.recv(16): pass
        except OSError:
            pass
        conn.close()
    elif mode == 'frag':
        reply = struct.pack('>III', 0, 4, 0x005f6e16)
        for i in range(len(reply)):
            conn.sendall(reply[i:i+1])
            time.sleep(0.005)
        conn.close()
    else:
        conn.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
        conn.close()
''')
    uds_mdns.chmod(0o755)

    strip_uds = {'CP_MDNS_PROBE', 'CP_MDNS_PRELOAD', 'CP_MDNS_IPC_HEALTH_MS',
                 'CP_MDNS_PROBE_TIMEOUT_LIMIT', 'HANG_PROBE', 'BAD_PROBE', 'NO_READY'}
    uds_env = {k: v for k, v in os.environ.items() if k not in strip_uds}
    uds_env.update(
        FAKE_ROOT=str(root),
        UDS_ROOT=str(root),
        DNSSD_UDS_PATH=str(sock_path),
        CP_MDNS_RUN_DIR=str(run_dir),
        CP_MDNS_BINARY=str(uds_mdns),
        CP_MDNS_LOCK=str(root / 'lock'),
        CP_MDNS_MARKER=str(root / 'managed'),
        CP_SI_CONTROL=str(root / 'si.sock'),
        CP_MDNS_READY_MS='2500',
        CP_MDNS_PROBE_MS='400',
        CP_MDNS_HEALTH_MS='200',
        CP_MDNS_IPC_HEALTH_MS='6000',
        CP_MDNS_PROBE_TIMEOUT_LIMIT='3',
        CP_RUNTIME_STOP_MS='1000',
        CARPLAY_DIO_OWNER_LOCK=str(root / 'owner'),
        CARPLAY_DIO_WIRED_PRIORITY_LOCK=str(root / 'priority'),
    )
    def uevents():
        return (root / 'uds_events').read_text().splitlines() if (root / 'uds_events').exists() else []
    def fevents():
        return (root / 'events').read_text().splitlines() if (root / 'events').exists() else []
    def ureset():
        for f in ('uds_events', 'uds_req_times', 'events', 'uds_mode', 'ignore_term',
                  'delay_listen', 'delay_bind', 'die_after_accept',
                  'uds_mdns.pid', 'daemon.pid', 'managed'):
            (root / f).unlink(missing_ok=True)
        sock_path.unlink(missing_ok=True)
        (run_dir / 'mdnsd.foreign').unlink(missing_ok=True)
        (run_dir / 'mdnsd.saved').unlink(missing_ok=True)

    # UDS-1 & UDS-2: exact 42-byte DaemonVersion request, fragmented 1-byte reply,
    # startup bind()-delay-listen() ECONNREFUSED tolerance, CP_MDNS_PROBE="" fallback,
    # fast stat() avoiding unnecessary IPC between CP_MDNS_IPC_HEALTH_MS (6s) ticks, and
    # sub-2s stat() ENOENT recovery when socket is unlinked (#179) while daemon stays alive.
    ureset()
    (root / 'uds_mode').write_text('frag')
    (root / 'delay_listen').touch()
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_PROBE': '', 'CP_MDNS_PROBE_MS': '1000'})
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        assert not any(e.startswith('uds_bad_req') for e in uevents()), uevents()
        initial_reqs = sum(1 for e in uevents() if e.startswith('uds_req '))
        assert initial_reqs >= 1, uevents()
        # Over ~0.9s (>4 health_ms ticks, <<6000ms ipc_ms), fast stat() must issue 0 extra IPCs.
        time.sleep(0.9)
        after_idle_reqs = sum(1 for e in uevents() if e.startswith('uds_req '))
        assert after_idle_reqs == initial_reqs, (initial_reqs, after_idle_reqs, uevents())
        # Unlinking the UDS socket must be caught by fast stat() ENOENT well before 6s ipc_ms.
        old_pid = int((root / 'uds_mdns.pid').read_text())
        t0 = time.monotonic()
        sock_path.unlink()
        wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=2.5)
        elapsed = time.monotonic() - t0
        assert elapsed < 2.0, f'fast stat() took too long: {elapsed:.2f}s'
        new_pid = int((root / 'uds_mdns.pid').read_text())
        assert new_pid != old_pid
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n', timeout=4)
        assert sum(1 for e in uevents() if e.startswith('uds_req ')) >= initial_reqs + 1, uevents()
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        assert p.poll() is None
        time.sleep(0.05)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-3: Real stalled UDS server ignoring SIGTERM -> SIGKILL leaves stale owned socket ->
    # wireless_runtime verifies (st_dev, st_ino) + ECONNREFUSED, removes own stale socket,
    # respawns fresh uds_mdns, and keeps daemon alive uninterrupted. Also verify CP_MDNS_IPC_HEALTH_MS < health_ms clamping.
    ureset()
    (root / 'ignore_term').touch()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_IPC_HEALTH_MS': '50'})
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        # Verify CP_MDNS_IPC_HEALTH_MS=50 was clamped up to health_ms=200 (not firing every 50ms).
        wait_for(lambda: uevents().count('uds_req ok') >= 3, timeout=4)
        ok_times = [float(line.split()[0]) for line in (root / 'uds_req_times').read_text().splitlines()
                    if line.endswith(' ok')]
        assert len(ok_times) >= 3 and min(ok_times[i+1] - ok_times[i] for i in range(len(ok_times)-1)) >= 0.15, ok_times
        old_pid = int((root / 'uds_mdns.pid').read_text())
        (root / 'uds_mode').write_text('stall')
        wait_for(lambda: uevents().count('uds_req stall') >= 3, timeout=8)
        (root / 'uds_mode').write_text('ok')
        wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=8)
        new_pid = int((root / 'uds_mdns.pid').read_text())
        assert new_pid != old_pid
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n')
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        # Spontaneous SIGKILL of owned uds_mdns must also clean owned stale socket and respawn!
        os.kill(new_pid, signal.SIGKILL)
        wait_for(lambda: uevents().count('uds_mdns start') == 3, timeout=8)
        third_pid = int((root / 'uds_mdns.pid').read_text())
        assert third_pid != new_pid
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{third_pid}\n')
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        assert p.poll() is None
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-4: Unknown stale socket (ECONNREFUSED) AND non-socket regular file at fresh startup
    # must fail closed (exit=1) without launching any responder or unlinking the foreign file.
    for kind in ('stale_sock', 'regular_file'):
        ureset()
        run_dir.mkdir(exist_ok=True)
        if kind == 'stale_sock':
            stale_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            stale_srv.bind(str(sock_path))
            stale_srv.close()
        else:
            sock_path.write_text('not a socket')
        assert sock_path.exists()
        t0 = time.monotonic()
        p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
        try:
            assert p.wait(timeout=4) == 1, kind
            assert time.monotonic() - t0 < 2.0, kind
            assert sock_path.exists(), f'foreign {kind} must not be unlinked'
            assert not uevents() and not fevents(), kind
        finally: stop(p)
        sock_path.unlink(missing_ok=True)

    # UDS-5: Forced SI shutdown of TERM-ignoring owned uds_mdns must clean up its own stale
    # socket so the very next fresh wireless_runtime launch succeeds immediately!
    ureset()
    (root / 'ignore_term').touch()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        stop(p)
        assert p.returncode == 0
        assert not sock_path.exists(), 'forced SI shutdown left stale owned socket behind'
    finally: stop(p)
    # Fresh launch without resetting sock_path must succeed immediately.
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
    try:
        wait_for(lambda: fevents().count('daemon start') == 2, timeout=6)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-6: Atomic replacement by a foreign listener across all 4 shutdown/failure paths:
    # - 'stalled' (SI): foreign stalls -> runtime exits 1, SIGKILLs detached child, preserves foreign
    # - 'healthy' (SI): healthy foreign -> marker drops line 2, SIGTERM SIGKILLs detached child
    # - 'immediate_swap' (SI): atomic swap right before SIGTERM (zero intervening health ticks) ->
    #   done: retire_mdns() UDS_OP_IDENT catches foreign peer/inode and SIGKILLs detached child
    # - 'non_si_healthy' (non-SI): detached child gets SIGKILL (not SIGTERM), foreign preserved!
    for foreign_mode in ('stalled', 'healthy', 'immediate_swap', 'non_si_healthy'):
        ureset()
        (root / 'uds_mode').write_text('ok')
        env6 = dict(uds_env)
        if foreign_mode == 'immediate_swap':
            env6.update(CP_MDNS_HEALTH_MS='5000', CP_MDNS_IPC_HEALTH_MS='10000')
        elif foreign_mode == 'non_si_healthy':
            env6.pop('CP_SI_CONTROL', None)
            env6.update(CP_MDNS_IPC_HEALTH_MS='200')
        else:
            env6.update(CP_MDNS_IPC_HEALTH_MS='200', CP_MDNS_PROBE_TIMEOUT_LIMIT='1')
        p = subprocess.Popen([str(binary), str(root / 'daemon')], env=env6)
        foreign_srv = None
        stop_ev = threading.Event()
        ft = None
        tmp_sock = run_dir / 'mdnsd.foreign'
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            old_mdns_pid = int((root / 'uds_mdns.pid').read_text())
            tmp_sock.unlink(missing_ok=True)
            foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            foreign_srv.bind(str(tmp_sock))
            foreign_srv.listen(4)
            foreign_srv.settimeout(0.2)
            os.replace(tmp_sock, sock_path)
            foreign_ino = os.lstat(sock_path).st_ino
            def serve_foreign(srv=foreign_srv, fmode=foreign_mode, sev=stop_ev):
                while not sev.is_set():
                    try: c, _ = srv.accept()
                    except socket.timeout: continue
                    except OSError: break
                    try:
                        c.settimeout(1.5)
                        buf = b''
                        while len(buf) < 42:
                            ch = c.recv(42 - len(buf))
                            if not ch: break
                            buf += ch
                        if fmode != 'stalled' and len(buf) == 42:
                            c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
                        else:
                            time.sleep(0.8)
                    except OSError:
                        pass
                    finally:
                        c.close()
            ft = threading.Thread(target=serve_foreign, daemon=True)
            ft.start()
            if foreign_mode == 'stalled':
                assert p.wait(timeout=8) == 1, foreign_mode
            elif foreign_mode == 'immediate_swap':
                # Immediately SIGTERM without waiting for any health tick.
                stop(p)
                assert p.returncode == 0, foreign_mode
            else:
                wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n', timeout=4)
                stop(p)
                assert p.returncode == 0, foreign_mode
            # Detached old mdnsd MUST have been SIGKILLed (never SIGTERM'd -> no 'uds_mdns stop')!
            assert 'uds_mdns stop' not in uevents(), (foreign_mode, uevents())
            try:
                os.kill(old_mdns_pid, 0)
                raise AssertionError(f'{foreign_mode}: detached mdnsd {old_mdns_pid} still alive')
            except ProcessLookupError:
                pass
            assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino, foreign_mode
            probe_cli = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            probe_cli.settimeout(1.0)
            probe_cli.connect(str(sock_path))
            probe_cli.close()
        finally:
            stop(p)
            stop_ev.set()
            if foreign_srv: foreign_srv.close()
            if ft: ft.join(timeout=2)
            tmp_sock.unlink(missing_ok=True)
            sock_path.unlink(missing_ok=True)

    # UDS-7: UDS-mode active-session deferral with CP_MDNS_IPC_HEALTH_MS (5s) >> CP_MDNS_HEALTH_MS (200ms):
    # must defer while owner lock is held, NOT tear down daemon, and wake up on release well before 5s ipc_ms.
    ureset()
    (root / 'uds_mode').write_text('ok')
    owner_f = (root / 'owner').open('w')
    try:
        fcntl.lockf(owner_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=uds_env | {'CP_MDNS_PROBE_MS': '300',
                                            'CP_MDNS_HEALTH_MS': '200',
                                            'CP_MDNS_IPC_HEALTH_MS': '5000',
                                            'CP_MDNS_PROBE_TIMEOUT_LIMIT': '2'})
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            old_pid = int((root / 'uds_mdns.pid').read_text())
            (root / 'uds_mode').write_text('stall')
            wait_for(lambda: uevents().count('uds_req stall') >= 2, timeout=10)
            assert p.poll() is None
            assert uevents().count('uds_mdns start') == 1
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            # Ensure the 2nd 300ms stall probe definitely finished while locked, then unlock:
            # next health tick (200ms, << 5000ms ipc_ms) must fire fresh idle probe -> restart!
            time.sleep(0.5)
            t_unlock = time.monotonic()
            owner_f.close()
            wait_for(lambda: uevents().count('uds_req stall') >= 3, timeout=3.0)
            assert time.monotonic() - t_unlock < 2.5, 'deferred wake-up waited for 5s ipc_ms'
            (root / 'uds_mode').write_text('ok')
            wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=8)
            new_pid = int((root / 'uds_mdns.pid').read_text())
            assert new_pid != old_pid
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n', timeout=4)
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            time.sleep(0.05)
            stop(p)
            assert p.returncode == 0
        finally: stop(p)
    finally:
        if not owner_f.closed: owner_f.close()

    # UDS-8: Wire-protocol edge cases on an external UDS server:
    # - 4-byte-only non-zero status (-65540 BadParam) -> fail closed immediately (not timeout)
    # - status -65563 from a live listener -> fail closed (never launch duplicate over live peer)
    # - status 0 + prop_len=0 held open -> fail closed immediately (not 124 timeout!)
    # - bad prop_len (8) / zero version (0) / truncated EOF / immediate close (SIGPIPE safety) -> fail closed (1)
    for case, payload, hold_open in [
        ('badparam_4b', struct.pack('>i', -65540), True),
        ('svc_not_running_live', struct.pack('>i', -65563), True),
        ('zero_len_held', struct.pack('>II', 0, 0), True),
        ('bad_len', struct.pack('>III', 0, 8, 123), False),
        ('zero_ver', struct.pack('>III', 0, 4, 0), False),
        ('eof_short', b'\x00\x00\x00\x00\x00', False),
        ('close_reset', b'', False),
    ]:
        ureset()
        run_dir.mkdir(exist_ok=True)
        stop_ev = threading.Event()
        ready_ev = threading.Event()
        accepted_ev = threading.Event()
        got_req_ev = threading.Event()
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(str(sock_path))
        srv.listen(4)
        srv.settimeout(0.2)
        def serve(srv=srv, payload=payload, hold_open=hold_open, stop_ev=stop_ev,
                  ready_ev=ready_ev, accepted_ev=accepted_ev, got_req_ev=got_req_ev):
            ready_ev.set()
            while not stop_ev.is_set():
                try:
                    c, _ = srv.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                accepted_ev.set()
                try:
                    if payload:
                        c.settimeout(1.0)
                        buf = b''
                        while len(buf) < 42:
                            ch = c.recv(42 - len(buf))
                            if not ch: break
                            buf += ch
                        if buf == expected_req:
                            got_req_ev.set()
                        c.sendall(payload)
                        if hold_open:
                            time.sleep(1.2)
                except OSError:
                    pass
                finally:
                    c.close()
        t = threading.Thread(target=serve, daemon=True)
        t.start()
        ready_ev.wait(timeout=2)
        try:
            t0 = time.monotonic()
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=uds_env | {'CP_MDNS_PROBE_MS': '1500'})
            try:
                assert p.wait(timeout=4) == 1, case
                assert accepted_ev.is_set(), f'{case}: probe never connected to server'
                if payload:
                    assert got_req_ev.is_set(), f'{case}: server did not receive full 42-byte request'
                if hold_open:
                    assert time.monotonic() - t0 < 1.1, f'{case} stalled: {time.monotonic() - t0:.2f}s'
                assert not uevents() and not fevents(), case
            finally: stop(p)
        finally:
            stop_ev.set()
            srv.close()
            t.join(timeout=2)
            sock_path.unlink(missing_ok=True)

    # UDS-9: Inherited SIGCHLD=SIG_IGN must NOT make failed UDS probes read as ready (exit 0)
    # nor break normal child reaping on healthy startup.
    ureset()
    run_dir.mkdir(exist_ok=True)
    sock_path.write_text('not a socket')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env,
                         preexec_fn=lambda: signal.signal(signal.SIGCHLD, signal.SIG_IGN))
    try:
        assert p.wait(timeout=4) == 1, 'SIGCHLD=SIG_IGN misread non-socket probe as ready'
        assert not uevents() and not fevents()
    finally: stop(p)
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env,
                         preexec_fn=lambda: signal.signal(signal.SIGCHLD, signal.SIG_IGN))
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-10: Contention on CARPLAY_DIO_WIRED_PRIORITY_LOCK alone (without owner lock) must
    # defer idle owned-mdnsd restart rather than killing mdnsd mid-handoff; release triggers
    # restart while holding priority across replacement launch and 2-line marker publication.
    ureset()
    (root / 'uds_mode').write_text('ok')
    prio_f = (root / 'priority').open('w')
    try:
        fcntl.lockf(prio_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=uds_env | {'CP_MDNS_PROBE_MS': '300',
                                            'CP_MDNS_HEALTH_MS': '200',
                                            'CP_MDNS_IPC_HEALTH_MS': '200',
                                            'CP_MDNS_PROBE_TIMEOUT_LIMIT': '2'})
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            old_pid = int((root / 'uds_mdns.pid').read_text())
            (root / 'uds_mode').write_text('stall')
            wait_for(lambda: uevents().count('uds_req stall') >= 3, timeout=8)
            assert p.poll() is None
            assert uevents().count('uds_mdns start') == 1
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            (root / 'delay_listen').touch()
            prio_f.close()
            # Keep mode='stall' until runtime commits to stopping old mdnsd (avoids race).
            wait_for(lambda: 'uds_mdns stop' in uevents(), timeout=6)
            (root / 'uds_mode').write_text('ok')
            # During the 250ms delay_listen outage, priority lock must remain held by runtime!
            with (root / 'priority').open('r+') as contender:
                try:
                    fcntl.lockf(contender, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    contender_blocked = False
                except BlockingIOError:
                    contender_blocked = True
            assert contender_blocked, 'priority lock was released before replacement launch/ready'
            wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=8)
            new_pid = int((root / 'uds_mdns.pid').read_text())
            assert new_pid != old_pid
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n', timeout=4)
            # Once 2-line marker is published, priority lock must be released cleanly.
            with (root / 'priority').open('r+') as after_f:
                fcntl.lockf(after_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            stop(p)
            assert p.returncode == 0
        finally: stop(p)
    finally:
        if not prio_f.closed: prio_f.close()

    # UDS-11: SI busy readiness deadline with delayed bind() (ready == 2) must defer recovery
    # WITHOUT recycling the pending child or tearing down wireless-daemon, keep marker 1-line
    # until verified, and adopt THAT EXACT pending child via peer-PID once it finishes binding.
    ureset()
    (root / 'uds_mode').write_text('ok')
    err11 = root / 'uds11.err'
    err11.unlink(missing_ok=True)
    owner_f = (root / 'owner').open('w')
    try:
        with err11.open('w') as ef:
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=uds_env | {'CP_MDNS_READY_MS': '500',
                                                'CP_MDNS_PROBE_MS': '200',
                                                'CP_MDNS_HEALTH_MS': '200',
                                                'CP_MDNS_IPC_HEALTH_MS': '4000'},
                                 stderr=ef)
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            old_pid = int((root / 'uds_mdns.pid').read_text())
            fcntl.lockf(owner_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            (root / 'delay_bind').touch()
            os.kill(old_pid, signal.SIGKILL)
            # Capture pid2 as soon as the delayed replacement launches (before delay_bind finishes).
            wait_for(lambda: uevents().count('uds_mdns launch') == 2, timeout=6)
            pid2 = int((root / 'uds_mdns.pid').read_text())
            assert pid2 != old_pid
            wait_for(lambda: 'mDNS readiness timed out during active session' in err11.read_text(), timeout=6)
            # While pid2 is still sleeping in delay_bind, marker must be runtime-only (1 line).
            assert (root / 'managed').read_text() == f'{p.pid}\n'
            # Wait for pid2 itself to finish delay_bind and come up — must NOT have been recycled!
            wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=6)
            assert uevents().count('uds_mdns launch') == 2, uevents()
            assert 'stopping orphaned mDNS' not in err11.read_text(), err11.read_text()
            assert int((root / 'uds_mdns.pid').read_text()) == pid2
            assert p.poll() is None
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            # Pending child is adopted via peer-PID and marker line 2 names pid2.
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{pid2}\n', timeout=4)
            owner_f.close()
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            stop(p)
            assert p.returncode == 0
        finally: stop(p)
    finally:
        if not owner_f.closed: owner_f.close()

    # UDS-12: Steady-state SI transport_drop (EOF/reset without reply) must be normalized to
    # transient timeout (tolerated below limit, restarting only owned mdnsd at limit).
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_PROBE_MS': '300',
                                        'CP_MDNS_HEALTH_MS': '200',
                                        'CP_MDNS_IPC_HEALTH_MS': '200',
                                        'CP_MDNS_PROBE_TIMEOUT_LIMIT': '3'})
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        old_pid = int((root / 'uds_mdns.pid').read_text())
        (root / 'uds_mode').write_text('drop')
        wait_for(lambda: uevents().count('uds_req drop') >= 1, timeout=4)
        # Below limit (<3) must NOT restart mdnsd or kill daemon.
        (root / 'uds_mode').write_text('ok')
        wait_for(lambda: uevents().count('uds_req ok') >= 2, timeout=4)
        assert uevents().count('uds_mdns start') == 1
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        # Sustained transport drops hitting limit (3/3) while idle must restart ONLY mdnsd.
        drops_before = uevents().count('uds_req drop')
        (root / 'uds_mode').write_text('drop')
        wait_for(lambda: uevents().count('uds_req drop') >= drops_before + 3, timeout=6)
        (root / 'uds_mode').write_text('ok')
        wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=6)
        new_pid = int((root / 'uds_mdns.pid').read_text())
        assert new_pid != old_pid
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n', timeout=4)
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-13: Atomic foreign replacement arriving MID-STALL (after probe connected to old mdnsd,
    # before timeout completes): runtime must detect !stat_same on the timed-out probe, NOT
    # SIGTERM old mdnsd (preserving foreign socket!), keep bootstrap alive, and adopt healthy foreign.
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_PROBE_MS': '500',
                                        'CP_MDNS_HEALTH_MS': '200',
                                        'CP_MDNS_IPC_HEALTH_MS': '200',
                                        'CP_MDNS_PROBE_TIMEOUT_LIMIT': '1'})
    foreign_srv = None
    stop_ev = threading.Event()
    foreign_served = threading.Event()
    ft = None
    tmp_sock = run_dir / 'mdnsd.foreign'
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        old_pid = int((root / 'uds_mdns.pid').read_text())
        (root / 'uds_mode').write_text('stall')
        wait_for(lambda: 'uds_req stall' in uevents(), timeout=4)
        # Swap while the 500ms probe is actively stalled inside old uds_mdns!
        foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        foreign_srv.bind(str(tmp_sock))
        foreign_srv.listen(4)
        foreign_srv.settimeout(0.2)
        os.replace(tmp_sock, sock_path)
        foreign_ino = os.lstat(sock_path).st_ino
        def serve_mid(srv=foreign_srv, sev=stop_ev, served=foreign_served):
            while not sev.is_set():
                try: c, _ = srv.accept()
                except socket.timeout: continue
                except OSError: break
                try:
                    c.settimeout(1.0)
                    buf = b''
                    while len(buf) < 42:
                        ch = c.recv(42 - len(buf))
                        if not ch: break
                        buf += ch
                    if buf == expected_req:
                        c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
                        served.set()
                except OSError:
                    pass
                finally:
                    c.close()
        ft = threading.Thread(target=serve_mid, daemon=True)
        ft.start()
        wait_for(lambda: foreign_served.is_set(), timeout=4)
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n', timeout=4)
        assert p.poll() is None
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        assert 'uds_mdns stop' not in uevents(), uevents()
        stop(p)
        assert p.returncode == 0
        assert 'uds_mdns stop' not in uevents(), uevents()
        try:
            os.kill(old_pid, 0)
            raise AssertionError(f'UDS-13: detached mdnsd {old_pid} still alive')
        except ProcessLookupError:
            pass
        assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino
    finally:
        stop(p)
        stop_ev.set()
        if foreign_srv: foreign_srv.close()
        if ft: ft.join(timeout=2)
        tmp_sock.unlink(missing_ok=True)
        sock_path.unlink(missing_ok=True)

    # UDS-14: Non-SI built-in UDS mode cleans its OWN verified stale socket on both SIGKILL crash
    # and ignore_term forced shutdown, so immediate relaunch without manual unlink succeeds!
    non_si_env = {k: v for k, v in uds_env.items() if k != 'CP_SI_CONTROL'}
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=non_si_env)
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        old_pid = int((root / 'uds_mdns.pid').read_text())
        os.kill(old_pid, signal.SIGKILL)
        assert p.wait(timeout=6) == 1
        assert not sock_path.exists(), 'non-SI SIGKILL left own stale socket behind'
    finally: stop(p)
    # Immediate relaunch without resetting sock_path must succeed!
    (root / 'ignore_term').touch()
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=non_si_env)
    try:
        wait_for(lambda: fevents().count('daemon start') == 2, timeout=6)
        stop(p)
        assert p.returncode == 0
        assert not sock_path.exists(), 'non-SI forced shutdown left own stale socket behind'
    finally: stop(p)
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=non_si_env)
    try:
        wait_for(lambda: fevents().count('daemon start') == 3, timeout=6)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-15: SIGTERM arriving during readiness after mdnsd bound+listened (before first reply):
    # UDS_OP_IDENT positively identifies peer_pid == mdns, stops it cleanly and leaves no stale socket!
    ureset()
    (root / 'uds_mode').write_text('stall')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_READY_MS': '5000', 'CP_MDNS_PROBE_MS': '1500'})
    try:
        wait_for(lambda: 'uds_mdns start' in uevents(), timeout=6)
        stop(p)
        assert not sock_path.exists(), 'SIGTERM during readiness left own bound stale socket'
    finally: stop(p)
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-16: SI restore replacement dies by SIGKILL right after accepting its first probe:
    # cleanup_owned_stale_socket removes mdns2's stale socket so mdns3 recovers without dropping daemon!
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        pid1 = int((root / 'uds_mdns.pid').read_text())
        (root / 'die_after_accept').touch()
        os.kill(pid1, signal.SIGKILL)
        wait_for(lambda: 'uds_die_after_accept' in uevents(), timeout=6)
        wait_for(lambda: uevents().count('uds_mdns start') == 3, timeout=8)
        pid3 = int((root / 'uds_mdns.pid').read_text())
        assert pid3 != pid1
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{pid3}\n', timeout=4)
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-17: Detached original mdnsd socket renamed back after foreign listener departs:
    # runtime re-adopts its original child via peer-PID, restores marker line 2, and cleans up on stop!
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_IPC_HEALTH_MS': '200'})
    foreign_srv = None
    stop_ev = threading.Event()
    ft = None
    saved_sock = run_dir / 'mdnsd.saved'
    tmp_sock = run_dir / 'mdnsd.foreign'
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        orig_pid = int((root / 'uds_mdns.pid').read_text())
        os.replace(sock_path, saved_sock)
        foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        foreign_srv.bind(str(tmp_sock))
        foreign_srv.listen(4)
        foreign_srv.settimeout(0.2)
        os.replace(tmp_sock, sock_path)
        def serve_tmp(srv=foreign_srv, sev=stop_ev):
            while not sev.is_set():
                try: c, _ = srv.accept()
                except socket.timeout: continue
                except OSError: break
                try:
                    c.settimeout(1.0)
                    buf = b''
                    while len(buf) < 42:
                        ch = c.recv(42 - len(buf))
                        if not ch: break
                        buf += ch
                    if buf == expected_req:
                        c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
                except OSError:
                    pass
                finally:
                    c.close()
        ft = threading.Thread(target=serve_tmp, daemon=True)
        ft.start()
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n', timeout=4)
        # Swap original owned socket back into place -> must re-adopt and restore line 2!
        os.replace(saved_sock, sock_path)
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{orig_pid}\n', timeout=4)
        stop(p)
        assert p.returncode == 0
        assert not sock_path.exists()
    finally:
        stop(p)
        stop_ev.set()
        if foreign_srv: foreign_srv.close()
        if ft: ft.join(timeout=2)
        saved_sock.unlink(missing_ok=True)
        tmp_sock.unlink(missing_ok=True)
        sock_path.unlink(missing_ok=True)

    # UDS-18: Unstable success where an external listener unlinks sock_path before sending a valid reply:
    # must NOT adopt a vanished endpoint; sees ENOENT and launches own uds_mdns cleanly.
    ureset()
    run_dir.mkdir(exist_ok=True)
    (root / 'uds_mode').write_text('ok')
    stop_ev = threading.Event()
    ready_ev = threading.Event()
    unlinked_ev = threading.Event()
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(4)
    srv.settimeout(0.2)
    def serve_vanish(srv=srv, stop_ev=stop_ev, ready_ev=ready_ev, unlinked_ev=unlinked_ev):
        ready_ev.set()
        while not stop_ev.is_set():
            try: c, _ = srv.accept()
            except socket.timeout: continue
            except OSError: break
            try:
                c.settimeout(1.0)
                buf = b''
                while len(buf) < 42:
                    ch = c.recv(42 - len(buf))
                    if not ch: break
                    buf += ch
                sock_path.unlink(missing_ok=True)
                unlinked_ev.set()
                if buf == expected_req:
                    c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
            except OSError:
                pass
            finally:
                c.close()
    vt = threading.Thread(target=serve_vanish, daemon=True)
    vt.start()
    ready_ev.wait(timeout=2)
    try:
        p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            assert unlinked_ev.is_set()
            assert uevents().count('uds_mdns start') == 1, 'adopted vanished endpoint instead of launching mdnsd'
            stop(p)
            assert p.returncode == 0
        finally: stop(p)
    finally:
        stop_ev.set()
        srv.close()
        vt.join(timeout=2)
        sock_path.unlink(missing_ok=True)

    # UDS-19: (a) Re-adoption occurring on a stalled/timed-out probe must still restore
    # marker line 2 once the child recovers to healthy IPC; (b) SIGTERM landing in the
    # bind()-before-listen() window after an ENOENT launch must still clean up the stale socket!
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_PROBE_MS': '250',
                                        'CP_MDNS_HEALTH_MS': '200',
                                        'CP_MDNS_IPC_HEALTH_MS': '200',
                                        'CP_MDNS_PROBE_TIMEOUT_LIMIT': '3'})
    foreign_srv = None
    stop_ev = threading.Event()
    ft = None
    saved_sock = run_dir / 'mdnsd.saved'
    tmp_sock = run_dir / 'mdnsd.foreign'
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        orig_pid = int((root / 'uds_mdns.pid').read_text())
        os.replace(sock_path, saved_sock)
        foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        foreign_srv.bind(str(tmp_sock))
        foreign_srv.listen(4)
        foreign_srv.settimeout(0.2)
        os.replace(tmp_sock, sock_path)
        def serve_tmp2(srv=foreign_srv, sev=stop_ev):
            while not sev.is_set():
                try: c, _ = srv.accept()
                except socket.timeout: continue
                except OSError: break
                try:
                    c.settimeout(1.0)
                    buf = b''
                    while len(buf) < 42:
                        ch = c.recv(42 - len(buf))
                        if not ch: break
                        buf += ch
                    if buf == expected_req:
                        c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
                except OSError:
                    pass
                finally:
                    c.close()
        ft = threading.Thread(target=serve_tmp2, daemon=True)
        ft.start()
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n', timeout=4)
        # Put original child in stall mode BEFORE renaming it back -> re-adopts on timeout (124),
        # then recovers to ok -> marker line 2 MUST be restored!
        (root / 'uds_mode').write_text('stall')
        os.replace(saved_sock, sock_path)
        wait_for(lambda: 'uds_req stall' in uevents(), timeout=4)
        (root / 'uds_mode').write_text('ok')
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{orig_pid}\n', timeout=4)
        stop(p)
        assert p.returncode == 0
    finally:
        stop(p)
        stop_ev.set()
        if foreign_srv: foreign_srv.close()
        if ft: ft.join(timeout=2)
        saved_sock.unlink(missing_ok=True)
        tmp_sock.unlink(missing_ok=True)
        sock_path.unlink(missing_ok=True)

    # UDS-19b: SIGTERM right after bind() but BEFORE listen() -> retire_mdns() uses SIGKILL
    # (no 'uds_mdns stop'!) and cleanup_after_absent_launch removes the refused socket!
    ureset()
    (root / 'delay_listen').touch()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
    try:
        wait_for(lambda: sock_path.exists(), timeout=4)
        stop(p)
        assert 'uds_mdns stop' not in uevents(), 'bind-before-listen stop sent SIGTERM instead of SIGKILL'
        assert not sock_path.exists(), 'SIGTERM in bind-before-listen window left stale socket'
    finally: stop(p)
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=uds_env)
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-20: Atomic foreign replacement arriving MID-EOF (transport_drop) at limit=1:
    # swapped_mid_probe covers transport_drop as well as 124 -> runtime stays up, probes
    # the replacement, never sends SIGTERM to old mdnsd, and preserves foreign on stop!
    ureset()
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')],
                         env=uds_env | {'CP_MDNS_PROBE_MS': '500',
                                        'CP_MDNS_HEALTH_MS': '200',
                                        'CP_MDNS_IPC_HEALTH_MS': '200',
                                        'CP_MDNS_PROBE_TIMEOUT_LIMIT': '1'})
    foreign_srv = None
    stop_ev = threading.Event()
    foreign_served = threading.Event()
    ft = None
    tmp_sock = run_dir / 'mdnsd.foreign'
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        old_pid = int((root / 'uds_mdns.pid').read_text())
        (root / 'uds_mode').write_text('drop_slow')
        wait_for(lambda: 'uds_req drop_slow' in uevents(), timeout=4)
        foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        foreign_srv.bind(str(tmp_sock))
        foreign_srv.listen(4)
        foreign_srv.settimeout(0.2)
        os.replace(tmp_sock, sock_path)
        foreign_ino = os.lstat(sock_path).st_ino
        def serve_drop_swap(srv=foreign_srv, sev=stop_ev, served=foreign_served):
            while not sev.is_set():
                try: c, _ = srv.accept()
                except socket.timeout: continue
                except OSError: break
                try:
                    c.settimeout(1.0)
                    buf = b''
                    while len(buf) < 42:
                        ch = c.recv(42 - len(buf))
                        if not ch: break
                        buf += ch
                    if buf == expected_req:
                        c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
                        served.set()
                except OSError:
                    pass
                finally:
                    c.close()
        ft = threading.Thread(target=serve_drop_swap, daemon=True)
        ft.start()
        wait_for(lambda: foreign_served.is_set(), timeout=4)
        wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n', timeout=4)
        assert p.poll() is None
        assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
        assert 'uds_mdns stop' not in uevents(), uevents()
        stop(p)
        assert p.returncode == 0
        assert 'uds_mdns stop' not in uevents(), uevents()
        try:
            os.kill(old_pid, 0)
            raise AssertionError(f'UDS-20: detached mdnsd {old_pid} still alive')
        except ProcessLookupError:
            pass
        assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino
    finally:
        stop(p)
        stop_ev.set()
        if foreign_srv: foreign_srv.close()
        if ft: ft.join(timeout=2)
        tmp_sock.unlink(missing_ok=True)
        sock_path.unlink(missing_ok=True)

    # UDS-21: Foreign listener arriving BETWEEN ENOENT detection and orphan retirement
    # must be adopted after retiring the orphan (re-entering discovery) instead of
    # being overwritten by a duplicate mdnsd launch.
    ureset()
    (root / 'uds_mode').write_text('ok')
    err21 = root / 'uds21.err'
    foreign_srv = None
    stop_ev = threading.Event()
    foreign_served = threading.Event()
    bound_ev = threading.Event()
    foreign_ino = None
    wt = None
    ft = None
    tmp_sock = run_dir / 'mdnsd.foreign21'
    try:
        with err21.open('w') as ef:
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=uds_env | {'CP_MDNS_HEALTH_MS': '200',
                                                'CP_MDNS_IPC_HEALTH_MS': '200'},
                                 stderr=ef)
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            old_pid = int((root / 'uds_mdns.pid').read_text())
            foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            foreign_srv.bind(str(tmp_sock))
            foreign_srv.listen(4)
            foreign_srv.settimeout(0.2)
            def watch_and_bind():
                nonlocal foreign_ino
                deadline_t = time.monotonic() + 5.0
                while time.monotonic() < deadline_t and not stop_ev.is_set():
                    if 'stopping orphaned mDNS' in err21.read_text():
                        os.replace(tmp_sock, sock_path)
                        foreign_ino = os.lstat(sock_path).st_ino
                        bound_ev.set()
                        return
                    time.sleep(0.001)
            def serve_21(srv=foreign_srv, sev=stop_ev, served=foreign_served):
                while not sev.is_set():
                    try: c, _ = srv.accept()
                    except socket.timeout: continue
                    except OSError: break
                    try:
                        c.settimeout(1.0)
                        buf = b''
                        while len(buf) < 42:
                            ch = c.recv(42 - len(buf))
                            if not ch: break
                            buf += ch
                        if buf == expected_req:
                            c.sendall(struct.pack('>III', 0, 4, 0x005f6e16))
                            served.set()
                    except OSError:
                        pass
                    finally:
                        c.close()
            wt = threading.Thread(target=watch_and_bind, daemon=True)
            ft = threading.Thread(target=serve_21, daemon=True)
            wt.start()
            ft.start()
            # Unlink owned socket while old_pid stays alive -> ENOENT -> stopping orphaned mDNS.
            sock_path.unlink()
            wait_for(lambda: bound_ev.is_set(), timeout=5)
            wait_for(lambda: foreign_served.is_set(), timeout=5)
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n', timeout=4)
            assert 'stopping orphaned mDNS' in err21.read_text()
            assert uevents().count('uds_mdns launch') == 1, uevents()
            assert 'uds_mdns stop' not in uevents(), uevents()
            assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino
            try:
                os.kill(old_pid, 0)
                raise AssertionError(f'UDS-21: orphaned mdnsd {old_pid} still alive')
            except ProcessLookupError:
                pass
            stop(p)
            assert p.returncode == 0
            assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino
        finally: stop(p)
    finally:
        stop_ev.set()
        if foreign_srv: foreign_srv.close()
        if wt: wt.join(timeout=2)
        if ft: ft.join(timeout=2)
        tmp_sock.unlink(missing_ok=True)
        sock_path.unlink(missing_ok=True)

    # UDS-22: Tight readiness deadline with a stalled child (including short step_ms
    # tail probes that hit stage-0 worker_unavail) must never detach an owned child
    # or leave behind a stale socket after readiness-timeout exit.
    for ready_ms in (500, 505, 510):
        ureset()
        (root / 'uds_mode').write_text('stall')
        p = subprocess.Popen([str(binary), str(root / 'daemon')],
                             env=non_si_env | {'CP_MDNS_READY_MS': str(ready_ms),
                                               'CP_MDNS_PROBE_MS': '150'})
        try:
            assert p.wait(timeout=8) == 1
            assert not sock_path.exists(), f'readiness timeout ({ready_ms}ms) left stale socket'
        finally: stop(p)
    (root / 'uds_mode').write_text('ok')
    p = subprocess.Popen([str(binary), str(root / 'daemon')], env=non_si_env)
    try:
        wait_for(lambda: 'daemon start' in fevents(), timeout=6)
        stop(p)
        assert p.returncode == 0
    finally: stop(p)

    # UDS-23: Unlink failure (EACCES on read-only run_dir) preserves pending-cleanup
    # state across SI retries (retaining bootstrap instead of probing our own stale
    # socket as foreign), recovers once writable, and warns on unresolved shutdown.
    if os.geteuid() != 0:
        ureset()
        (root / 'uds_mode').write_text('ok')
        err23 = root / 'uds23.err'
        try:
            with err23.open('w') as ef:
                p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                     env=uds_env | {'CP_MDNS_HEALTH_MS': '200',
                                                    'CP_MDNS_IPC_HEALTH_MS': '200'},
                                     stderr=ef)
            try:
                wait_for(lambda: 'daemon start' in fevents(), timeout=6)
                old_pid = int((root / 'uds_mdns.pid').read_text())
                os.chmod(run_dir, 0o555)
                os.kill(old_pid, signal.SIGKILL)
                wait_for(lambda: 'UDS cleanup pending' in err23.read_text(), timeout=5)
                assert p.poll() is None
                assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
                assert sock_path.exists()
                os.chmod(run_dir, 0o755)
                wait_for(lambda: 'removed stale socket left by killed owned mDNS' in err23.read_text(), timeout=5)
                wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=6)
                new_pid = int((root / 'uds_mdns.pid').read_text())
                assert new_pid != old_pid
                wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{new_pid}\n', timeout=4)
                # Now verify unresolved-cleanup shutdown warning when EACCES persists at exit.
                os.chmod(run_dir, 0o555)
                os.kill(new_pid, signal.SIGKILL)
                wait_for(lambda: err23.read_text().count('UDS cleanup pending') >= 2, timeout=5)
                stop(p)
                assert 'warning: owned stale socket cleanup unresolved at shutdown' in err23.read_text()
            finally:
                os.chmod(run_dir, 0o755)
                stop(p)
        finally:
            os.chmod(run_dir, 0o755)
            sock_path.unlink(missing_ok=True)

        # UDS-23b: Pre-listen SIGKILL with failed unlink pins cleanup strictly to that
        # first refused socket's (dev, ino) so a replacement foreign socket bound before
        # retry (even in bind()-before-listen() state!) is NEVER unlinked.
        ureset()
        (root / 'uds_mode').write_text('ok')
        err23b = root / 'uds23b.err'
        foreign_srv = None
        tmp_sock = run_dir / 'mdnsd.foreign23b'
        try:
            with err23b.open('w') as ef:
                p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                     env=uds_env | {'CP_MDNS_HEALTH_MS': '200',
                                                    'CP_MDNS_IPC_HEALTH_MS': '200'},
                                     stderr=ef)
            try:
                wait_for(lambda: 'daemon start' in fevents(), timeout=6)
                pid1 = int((root / 'uds_mdns.pid').read_text())
                (root / 'delay_listen').touch()
                os.kill(pid1, signal.SIGKILL)
                wait_for(lambda: uevents().count('uds_mdns launch') == 2 and sock_path.exists(), timeout=6)
                pid2 = int((root / 'uds_mdns.pid').read_text())
                assert pid2 != pid1
                # Kill pid2 before listen() while run_dir is read-only -> cleanup pins pid2's inode.
                os.chmod(run_dir, 0o555)
                os.kill(pid2, signal.SIGKILL)
                wait_for(lambda: 'UDS cleanup pending' in err23b.read_text(), timeout=5)
                # Make writable and atomically swap in a DIFFERENT foreign socket BEFORE listen()!
                os.chmod(run_dir, 0o755)
                foreign_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                foreign_srv.bind(str(tmp_sock))
                os.replace(tmp_sock, sock_path)
                foreign_ino = os.lstat(sock_path).st_ino
                # Hold refused for 350ms (> health_ms) so pinned cleanup retries and MUST skip it!
                time.sleep(0.35)
                assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino, \
                    'pinned cleanup retry unlinked replacement foreign socket'
                stop(p)
                assert sock_path.exists() and os.lstat(sock_path).st_ino == foreign_ino
            finally:
                os.chmod(run_dir, 0o755)
                stop(p)
        finally:
            os.chmod(run_dir, 0o755)
            if foreign_srv: foreign_srv.close()
            tmp_sock.unlink(missing_ok=True)
            sock_path.unlink(missing_ok=True)

    # UDS-24: (a) First idle restart with a TERM-ignoring child refreshes held_prio_until
    # after retire_mdns() so the replacement STILL launches under CARPLAY_DIO_WIRED_PRIORITY_LOCK;
    # (b) Repeated idle restart (restart_streak > 0) releases priority during backoff, carries
    # reacquire_prio across contention deferral, and reacquires priority before launch once free.
    ureset()
    (root / 'uds_mode').write_text('ok')
    (root / 'ignore_term').touch()
    err24 = root / 'uds24.err'
    prio_hold = None
    try:
        with err24.open('w') as ef:
            p = subprocess.Popen([str(binary), str(root / 'daemon')],
                                 env=uds_env | {'CP_MDNS_PROBE_MS': '200',
                                                'CP_MDNS_HEALTH_MS': '200',
                                                'CP_MDNS_IPC_HEALTH_MS': '200',
                                                'CP_MDNS_PROBE_TIMEOUT_LIMIT': '1'},
                                 stderr=ef)
        try:
            wait_for(lambda: 'daemon start' in fevents(), timeout=6)
            pid1 = int((root / 'uds_mdns.pid').read_text())
            # (a) First idle restart on TERM-ignoring pid1 (exhausts full 1500ms TERM grace -> SIGKILL):
            (root / 'delay_listen').touch()
            (root / 'uds_mode').write_text('stall')
            wait_for(lambda: 'restarting unresponsive owned mDNS' in err24.read_text(), timeout=6)
            (root / 'uds_mode').write_text('ok')
            wait_for(lambda: uevents().count('uds_mdns launch') == 2, timeout=8)
            with (root / 'priority').open('r+') as contender:
                try:
                    fcntl.lockf(contender, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    first_blocked = False
                except BlockingIOError:
                    first_blocked = True
            assert first_blocked, 'priority lock expired before first-restart launch after TERM-ignoring child'
            wait_for(lambda: uevents().count('uds_mdns start') == 2, timeout=6)
            pid2 = int((root / 'uds_mdns.pid').read_text())
            assert pid2 != pid1
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{pid2}\n', timeout=4)
            # (b) Repeated idle restart (restart_streak == 1) with contention during backoff:
            (root / 'delay_listen').touch()
            (root / 'uds_mode').write_text('stall')
            wait_for(lambda: 'uds_mdns stop' in uevents(), timeout=6)
            # Grab priority the instant runtime releases it for the 200ms backoff sleep!
            prio_hold = (root / 'priority').open('r+')
            fcntl.lockf(prio_hold, fcntl.LOCK_EX)
            (root / 'uds_mode').write_text('ok')
            wait_for(lambda: 'priority lock busy after backoff' in err24.read_text(), timeout=6)
            time.sleep(0.55)
            assert uevents().count('uds_mdns launch') == 2, 'launched mdnsd while priority contention continued'
            assert p.poll() is None
            # Release contention -> next retry reacquires priority and holds it across launch!
            prio_hold.close()
            prio_hold = None
            wait_for(lambda: uevents().count('uds_mdns launch') == 3, timeout=6)
            with (root / 'priority').open('r+') as contender:
                try:
                    fcntl.lockf(contender, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    contender_blocked = False
                except BlockingIOError:
                    contender_blocked = True
            assert contender_blocked, 'priority lock was not reacquired for repeated restart launch/readiness'
            wait_for(lambda: uevents().count('uds_mdns start') == 3, timeout=6)
            pid3 = int((root / 'uds_mdns.pid').read_text())
            assert pid3 != pid2
            wait_for(lambda: (root / 'managed').read_text() == f'{p.pid}\n{pid3}\n', timeout=4)
            with (root / 'priority').open('r+') as after_f:
                fcntl.lockf(after_f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            assert fevents().count('daemon start') == 1 and 'daemon stop' not in fevents()
            stop(p)
            assert p.returncode == 0
        finally: stop(p)
    finally:
        if prio_hold and not prio_hold.closed: prio_hold.close()


if __name__ == '__main__': main()
