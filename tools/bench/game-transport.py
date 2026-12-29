"""Replay a private 60 Hz Annex B trace. See docs/remote-game-streaming.md#historical-ssh-credit-replay."""
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from math import ceil
from pathlib import Path
import pwd
import os
import select
import shutil
import struct
import subprocess
import sys
import tempfile
from threading import Barrier
from time import monotonic, monotonic_ns, sleep


def send():
    # The two endpoints share a monotonic clock. Delay credit at the sender.
    sys.stdout.buffer.write(b"R")
    sys.stdout.buffer.flush()
    window, delay, control = map(int, sys.stdin.buffer.readline().split())
    start = monotonic_ns()
    with open("frames.h264", "rb") as source:
        for i, size in enumerate(Path("sizes").read_text().split()):
            data = b"" if control else source.read(int(size))
            due = start + i * 10**9 // 60
            if i >= window:
                ack, = struct.unpack("!Q", sys.stdin.buffer.read(8))
                due = max(due, ack + delay * 10**6)
            sleep(max(0, due - monotonic_ns()) / 1e9)
            sys.stdout.buffer.write(struct.pack("!QQ", start, monotonic_ns()))
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
    # Drain the final credits before closing the channel.
    sys.stdin.buffer.read(8 * min(window, i + 1))


def fixture(root):
    for key in ("host", "user"):
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", root / key],
                       check=True)
    (root / "known").write_text("replay " + (root / "host.pub").read_text())
    shutil.copyfile(__file__, root / "send.py")
    (root / "server").write_text(f"""HostKey {root}/host
AuthorizedKeysFile {root}/user.pub
AllowUsers {pwd.getpwuid(os.getuid()).pw_name}
AuthenticationMethods publickey
UsePAM no
StrictModes no
DisableForwarding yes
PermitTTY no
PermitUserRC no
LogLevel ERROR
ForceCommand cd {root} && /usr/bin/python3 -I send.py --send
""")
    (root / "client").write_text(f"""ProxyCommand {shutil.which('sshd')} -i -e -f {root}/server
IdentityFile {root}/user
UserKnownHostsFile {root}/known
GlobalKnownHostsFile none
StrictHostKeyChecking yes
IdentityAgent none
IdentitiesOnly yes
BatchMode yes
""")


def replay(root, frames, window, delay, pause=False, barrier=None, control=False):
    rows = []
    ssh = subprocess.Popen(["ssh", "-F", root / "client", "-T", "replay", "send"],
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)

    def wait_pipe(reading):
        remaining = deadline - monotonic()
        if remaining <= 0 or not any(select.select([ssh.stdout] if reading else [],
                                                   [] if reading else [ssh.stdin], [], remaining)):
            raise TimeoutError("SSH replay read timed out" if reading else "SSH replay write timed out")

    def read_exact(size):
        data = bytearray()
        while len(data) < size:
            wait_pipe(True)
            chunk = ssh.stdout.read(size - len(data))
            if chunk == b"":
                raise EOFError("SSH sender closed early")
            if chunk:
                data.extend(chunk)
        return data

    def write(data):
        while data:
            wait_pipe(False)
            written = ssh.stdin.write(data)
            if written:
                data = data[written:]

    try:
        os.set_blocking(ssh.stdout.fileno(), False)
        os.set_blocking(ssh.stdin.fileno(), False)
        deadline = monotonic() + 5
        if read_exact(1) != b"R":
            raise RuntimeError("SSH sender did not start")
        if barrier:
            barrier.wait(timeout=5)
        # Allow the slower of frame pacing and credit return, plus stall and scheduling slack.
        deadline = monotonic() + len(frames) * max(1 / 60, delay / (1000 * window)) + 5
        write(f"{window} {delay} {int(control)}\n".encode())
        for i, frame in enumerate(frames):
            if control:
                frame = b""
            if pause and i == 60:
                deadline += .25
                sleep(.25)
            start, sent = struct.unpack("!QQ", read_exact(16))
            received = read_exact(len(frame))
            end = monotonic_ns()
            if received != frame:
                raise ValueError(f"frame {i} mismatch")
            write(struct.pack("!Q", end))
            rows.append(((sent - start) / 1e6, (end - start) / 1e6))
        if ssh.wait(timeout=5):
            raise RuntimeError("SSH failed")
    finally:
        ssh.stdin.close()
        ssh.stdout.close()
        if ssh.poll() is None:
            ssh.terminate()
            try:
                ssh.wait(timeout=1)
            except subprocess.TimeoutExpired:
                ssh.kill()
                ssh.wait(timeout=5)
    return rows, start


def model(frames, window, loss):
    # Optimistic payload-only link, 20 Mbit/s, 20 ms each way.
    ready = deque([0.] * window)
    wire = ordered = 0.
    rows = []
    for i, frame in enumerate(frames):
        start = max(i * 1000 / 60, wire, ready.popleft())
        wire = start + len(frame) / 2500
        arrival = wire + 20
        if loss and i == 75:
            arrival += 40
        ordered = max(ordered, arrival)
        ready.append(ordered + 20)
        rows.append((start, ordered))
    return rows


def report(label, rows, start=None):
    ages = sorted(end - i * 1000 / 60 for i, (_, end) in enumerate(rows))
    gaps = [b[1] - a[1] for a, b in zip(rows, rows[1:])]
    print(json.dumps(dict(case=label, start_ns=start, within40=sum(round(a, 6) <= 40 for a in ages),
                          p95_ms=ages[ceil(.95 * len(rows)) - 1], max_gap_ms=max(gaps),
                          last_ms=rows[-1][1], send_receive_ms=rows)), flush=True)


def main():
    source = Path(sys.argv[1])
    packets = subprocess.check_output(["ffprobe", "-v", "error", "-f", "h264",
                                       "-show_entries", "packet=size", "-of", "csv=p=0",
                                       source.resolve()], text=True)
    with source.open("rb") as f:
        frames = [f.read(int(size)) for size in packets.split()]
    if len(frames) != 180 or sum(map(len, frames)) != source.stat().st_size:
        raise ValueError("expected 180 contiguous access units")
    print(json.dumps(dict(sha256=hashlib.sha256(b"".join(frames)).hexdigest(),
                          sizes=list(map(len, frames)))))
    for window in (1, 2, 3, 4, 6):
        report(f"model-{window}", model(frames, window, False))
    report("model-6-hole", model(frames, 6, True))
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="n2t-replay-") as tmp:
        root = Path(tmp)
        fixture(root)
        shutil.copyfile(source, root / "frames.h264")
        (root / "sizes").write_text(packets)
        for window, delay in [(2, 0), (2, 50), (4, 50)]:
            report(f"ssh-{window}-{delay}", *replay(root, frames, window, delay))
        barrier = Barrier(2)
        with ThreadPoolExecutor(max_workers=1) as pool:
            control = pool.submit(replay, root, frames, 4, 50, False, barrier, True)
            report("ssh-stall", *replay(root, frames, 4, 50, True, barrier))
            report("ssh-independent-control", *control.result())


if __name__ == "__main__":
    if sys.argv[1:] == ["--send"]:
        send()
    elif len(sys.argv) == 2:
        main()
    else:
        sys.exit("usage: game-transport.py frames.h264")
