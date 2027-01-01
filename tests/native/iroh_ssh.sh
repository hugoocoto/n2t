#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
umask 077

# Keep pairing material out of shell tracing, logs and timeout diagnostics.
exec python3 -I - <<'PY'
import hashlib
import os
import pwd
import re
import select
import shutil
import signal
import socket
import struct
import subprocess as sp
import sys
import tempfile
import time
from contextlib import ExitStack, contextmanager
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

n2t = Path.cwd() / 'build/n2t'
iroh = n2t.with_name('n2t-iroh')
path = os.environ['PATH'] + ':/usr/sbin:/sbin'


def prerequisite(program):
    executable = shutil.which(str(program), path=path)
    if executable:
        return executable
    if any(os.path.lexists(Path(d) / program) for d in path.split(':')):
        sys.exit(f'{program} is not executable')
    if os.environ.get('N2T_IROH_SSH_REQUIRED') == '1':
        sys.exit(f'Required {program} is absent')
    print(f'SKIP: {program} is absent')
    sys.exit(0)


for program in (iroh, n2t, 'ssh', 'ssh-keygen', 'ssh-keyscan'):
    prerequisite(program)
sshd = prerequisite('sshd')


def interrupt(signum, frame):
    sys.exit(128 + signum)


for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT):
    signal.signal(sig, interrupt)


def wait_for_exit(child):
    try:
        return child.wait(timeout=5)
    except sp.TimeoutExpired:
        sys.exit(f'{Path(child.args[0]).name} timed out waiting for exit')


def stop(child):
    name = Path(child.args[0]).name
    assert child.poll() is None, f'{name} exited early'
    child.terminate()
    assert wait_for_exit(child) == 0, f'{name} failed to shut down cleanly'


@contextmanager
def process(*args, stdin=sp.DEVNULL, stdout=sp.PIPE):
    child = sp.Popen(args, env=env, stdin=stdin, stdout=stdout, stderr=sp.PIPE,
                     start_new_session=True)
    try:
        yield child
    except BaseException:
        # Include ProxyCommand and any helpers left behind by a timeout.
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        wait_for_exit(child)
        raise


def run(*args, status=0, input=None):
    with process(*args, stdin=sp.PIPE if input is not None else sp.DEVNULL) as child:
        try:
            out, err = child.communicate(input, timeout=30)
        except sp.TimeoutExpired:
            sys.exit(f'{Path(args[0]).name} timed out')
        if child.returncode != status:
            sys.exit(f'{Path(args[0]).name} exited {child.returncode}, expected {status}')
        if status:
            assert not out, f'{Path(args[0]).name} returned data on rejection'
            return err
        return out


def wait_for(child, ready, description):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        if child.poll() is not None:
            sys.exit(f'Exited {child.returncode} waiting for {description}')
        result = ready()
        if result:
            return result
        time.sleep(0.05)
    sys.exit(f'Timed out waiting for {description}')


def start_sshd(key):
    run('ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', key)
    pidfile = key.with_suffix('.pid')
    conf = key.with_suffix('.conf')
    conf.write_text(f"""ListenAddress 127.0.0.1:{port}
HostKey {key}
PidFile {pidfile}
AuthorizedKeysFile {authorized}
AllowUsers {user}
AuthenticationMethods publickey
UsePAM no
StrictModes no
DisableForwarding yes
PermitUserRC no
PermitTTY no
SetEnv HOME={home}
""")
    server = stack.enter_context(process(sshd, '-D', '-e', '-f', conf))
    wait_for(server, pidfile.exists, 'loopback sshd')
    return server


def reject(selector):
    err = run(iroh, 'dial', endpoint, '--enroll-selector', selector, status=1)
    assert re.search(rb'\b(?:closed|reset) by peer\b', err, re.I), 'Expected peer rejection'


def live_pair(scope):
    log = home / 'pair.out'
    with log.open('wb') as output:
        pair = scope.enter_context(process(n2t, 'pair', '--host', '127.0.0.1', '--port', str(port),
                                           '--hostkey', fingerprint, '--authorized-keys', authorized,
                                           stdout=output))
    uri_line = re.compile(rb'^(n2t://pair\?\S+)\n', re.M)
    match = wait_for(pair, lambda: uri_line.search(log.read_bytes()), 'live URI')
    uri = match[1].decode()
    fields = parse_qs(urlsplit(uri).query)
    assert fields['v'] == ['3'] and fields['iroh'] == [identity.read_text().strip()]
    assert fields['host'] == ['127.0.0.1'] and 'alt' not in fields and fields['port'] == [str(port)]
    assert marker.read_bytes() == f'{port}\n'.encode() and marker.stat().st_mode & 0o7777 == 0o600
    assert any(runtime.glob('enroll-*.sock')), 'Missing Iroh enrollment socket'
    return pair, uri, fields


def stop_auto_daemon():
    # The helper detached from pair's process group. Only signal the peer of our private socket.
    if not control.is_socket():
        return
    with socket.socket(socket.AF_UNIX) as peer:
        peer.connect(str(control))
        pid, uid, _ = struct.unpack('iII', peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        assert pid > 1 and uid == os.getuid()
        fd = os.pidfd_open(pid)
    try:
        signal.pidfd_send_signal(fd, signal.SIGTERM)
        if not select.select([fd], [], [], 5)[0]:
            signal.pidfd_send_signal(fd, signal.SIGKILL)
            sys.exit('Auto-started Iroh daemon failed to shut down cleanly')
    finally:
        os.close(fd)


with tempfile.TemporaryDirectory(prefix='n2t-ssh-', dir='/tmp') as tmp, ExitStack() as stack:
    home = Path(tmp)
    env = dict(PATH=path, HOME=tmp, LC_ALL='C',
               XDG_CONFIG_HOME=tmp+'/config', XDG_RUNTIME_DIR=tmp+'/run', XDG_STATE_HOME=tmp+'/state')
    user = pwd.getpwuid(os.getuid()).pw_name
    authorized = home / 'authorized_keys'
    config = home / 'config/n2t'
    runtime = home / 'run/n2t'
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    assert port > 1023
    address = f'127.0.0.1:{port}'
    server = start_sshd(home / 'host')
    fingerprint = run('ssh-keygen', '-l', '-E', 'sha256', '-f', home / 'host.pub').split()[1].decode()
    control = runtime / 'iroh.sock'
    identity = home / 'state/n2t/iroh.id'
    marker = identity.with_name('iroh.enabled')
    assert not any(file.exists() for file in (control, identity, marker))
    with ExitStack() as first:
        first.callback(stop_auto_daemon)
        pair, _, fields = live_pair(first)
        endpoint = fields['iroh'][0]
        pair.send_signal(signal.SIGINT)
        assert wait_for_exit(pair) == 130, 'First pairing did not cancel cleanly'
        assert not authorized.exists() and not any(runtime.glob('enroll-*.sock'))
        assert control.is_socket(), 'Auto-started daemon did not survive pairing'
    assert not control.exists(), 'Auto-started daemon left its socket behind'
    print('PASS: first live pair started Iroh and canceled cleanly')

    daemon = stack.enter_context(process(iroh, 'serve', '--ssh-addr', address))
    wait_for(daemon, control.is_socket, 'Iroh control socket')
    pair, uri, fields = live_pair(stack)
    assert fields['iroh'] == [endpoint], 'Explicit daemon changed endpoint identity'
    token = fields['enroll_token'][0]
    selector = hashlib.sha256(b'n2t-iroh-enroll:' + token.encode()).hexdigest()
    reject('0' * 64)
    assert not authorized.exists()

    # Block only LAN enrollment so n2t retries the host key scan and proof over Iroh.
    blocked = stack.enter_context(socket.socket())
    blocked.bind(('127.0.0.1', 0))
    blocked_port = blocked.getsockname()[1]
    forced, count = re.subn(r'&enroll_port=\d+(?=&|$)', f'&enroll_port={blocked_port}', uri)
    assert count == 1 and forced != uri, 'Failed to redirect LAN enrollment'
    run(n2t, 'pair', '--import', '-', '--name', 'testbox', input=(forced + '\n').encode())
    assert wait_for_exit(pair) == 0, 'Pairing server failed'
    assert authorized.read_bytes() == (config / 'id_ed25519.pub').read_bytes()
    saved = {file: file.read_bytes() for file in [authorized, *config.iterdir()] if file.is_file()}
    reject(selector)
    print('PASS: v3 Iroh enrollment and selector rejection')

    generated = config / 'ssh_config'
    ssh = ['ssh', '-T', '-o', 'BatchMode=yes', '-o', 'IdentityAgent=none', '-F']
    options = run(*ssh, generated, '-G', 'testbox').decode().splitlines()
    proxy = f"'{iroh}' dial {endpoint} --lan {address}"
    for option in (f'proxycommand {proxy}', 'hostkeyalias n2t-testbox',
                   f'identityfile {config}/id_ed25519', f'userknownhostsfile {config}/known_hosts'):
        assert option in options, f'Unexpected {option.split()[0]}'

    # A working Iroh route must not mask a broken LAN path.
    daemon.send_signal(signal.SIGSTOP)
    assert run(*ssh, generated, 'testbox', 'printf connected') == b'connected'
    daemon.send_signal(signal.SIGCONT)
    print('PASS: generated SSH config and LAN login')

    # Reuse the non-listening port for --lan in a copy of the config.
    fallback = home / 'fallback.conf'
    unreachable = f'127.0.0.1:{blocked_port}'
    original = generated.read_text()
    assert original.count(f'--lan {address}') == 1
    fallback.write_text(original.replace(f'--lan {address}', f'--lan {unreachable}'))
    assert run(*ssh, fallback, 'testbox', 'printf connected') == b'connected'
    print('PASS: Iroh fallback login')

    stop(server)
    server = start_sshd(home / 'replacement')
    err = run(*ssh, fallback, 'testbox', 'printf connected', status=255)
    assert b'REMOTE HOST IDENTIFICATION HAS CHANGED' in err and b'Host key verification failed' in err
    assert all(file.read_bytes() == data for file, data in saved.items()), 'Saved credentials changed'
    print('PASS: changed host key rejected over Iroh, credentials unchanged')

    stop(daemon)
    stop(server)
    assert not control.exists(), 'Iroh control socket left behind'
    print('PASS: clean daemon and sshd shutdown')
PY
