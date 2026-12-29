"""Local codec and stall checks for make build/game-video."""
from itertools import product
import json
import os
import runpy
from pathlib import Path
import select
import signal
import struct
import tempfile
import subprocess as sp
import time
import unittest
from unittest.mock import Mock, patch


DRIVER = "tools/bench/remote-game.py"
ENCODERS = ("libx264", "h264_nvenc", "h264_vaapi")
PAIRS = list(product(ENCODERS, ("software", "vaapi", "cuda")))


class VideoMatrix(unittest.TestCase):
    def test_fragmented_ssh_replay_timeout(self):
        replay = runpy.run_path("tools/bench/game-transport.py")["replay"]
        sender = Mock()
        sender.poll.return_value = None
        header = struct.pack("!QQ", 10, 20)
        sender.stdout.read.side_effect = [b"R", header[:5], header[5:], b"frame"]
        sender.stdin.write.side_effect = len
        ready = ([sender.stdout], [], [])
        writable = ([], [sender.stdin], [])
        with patch.object(sp, "Popen", return_value=sender), patch("os.set_blocking"), \
                patch.object(select, "select", side_effect=[
                    ready, writable, ready, ready, ready, writable, ([], [], [])]), \
                self.assertRaisesRegex(TimeoutError, "SSH replay read timed out"):
            replay(Path("."), [b"frame", b"next"], 1, 0)
        self.assertEqual(sender.stdin.write.call_count, 2)
        self.assertEqual(len(sender.stdin.write.call_args.args[0]), 8)  # First frame acknowledged.
        sender.stdin.close.assert_called_once()
        sender.stdout.close.assert_called_once()
        sender.terminate.assert_called_once()
        sender.wait.assert_called_once_with(timeout=1)

    def test_partial_production_compare(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            (root / "game").write_text("surface 1 0 10\n")
            (root / "server").write_text("n2t-bench-seconds 5\n")
            (root / "gui").touch()
            raw = dict(key=[], frame=[[10, 1, 0]], bytes=[[1, 0, 0]])
            (root / "viewer").write_text(json.dumps(dict(
                mode="viewer", production=True, complete=False, raw=raw, timed_out=True, gui_exit=1)))
            argv = [DRIVER, "compare", "--game-trace", str(root / "game"), "--viewer-json", str(root / "viewer"),
                    "--server-log", str(root / "server"), "--gui-log", str(root / "gui")]
            with patch("sys.argv", argv), patch("builtins.print") as output, self.assertRaises(SystemExit) as status:
                runpy.run_path(DRIVER, run_name="__main__")
            self.assertEqual(status.exception.code, 1)
            report = json.loads(output.call_args.args[0])
            self.assertEqual(report["viewer_ticks"], 1)
            self.assertFalse(report["viewer_complete"])
            self.assertIn("missing viewer response summary", report["errors"])
            self.assertNotIn("measurement", report)

    @patch.dict(os.environ)
    def test_routes(self):
        os.environ.pop("SDL_FRAMEBUFFER_ACCELERATION", None)
        for (encoder, decoder), remote, source in product(PAIRS, (False, True), ("synthetic", "n2t")):
            with self.subTest(encoder=encoder, decoder=decoder, remote=remote, source=source):
                override = "opengles2" if remote else ""
                os.environ["SDL_RENDER_DRIVER"] = override
                argv = [DRIVER, "video", "--encoder", encoder, "--decoder", decoder, "--source", source]
                if remote:
                    argv += ["--host", "fixture", "--config", "/config", "--remote", "/remote"]
                with patch("sys.argv", argv), patch("builtins.print"), patch.object(sp, "Popen") as start:
                    start.return_value.returncode = 0
                    with self.assertRaises(SystemExit) as exit_code:
                        runpy.run_path(str(Path(DRIVER).resolve()), run_name="__main__")
                self.assertEqual(exit_code.exception.code, 1)  # No trace from mock processes.
                host, viewer = start.call_args_list
                command = host.args[0]
                build = Path("/remote") if remote else Path("build").resolve()
                prefix = (["ssh", "-F", Path("/config"), "-S", "none", "-T", "-oBatchMode=yes",
                           "-oStrictHostKeyChecking=yes", "-oUpdateHostKeys=no",
                           "-oClearAllForwardings=yes", "-oForwardAgent=no", "-oForwardX11=no",
                           "-oIdentityAgent=none", "-oIdentitiesOnly=yes", "--", "fixture"] if remote else [])
                if source == "synthetic":
                    expected = [build / "game-video", "host", encoder]
                else:
                    driver = build / "remote-game.py" if remote else Path(DRIVER).resolve()
                    expected = ["python3", driver, "video-host", "--build", build, "--encoder", encoder]
                self.assertEqual(command, prefix + expected)
                if not remote:
                    self.assertIsNone(host.kwargs.get("env"))
                self.assertEqual(viewer.args[0], [Path("build/game-video").resolve(), "viewer", decoder])
                env = viewer.kwargs["env"]
                self.assertEqual("LIBGL_ALWAYS_SOFTWARE" in env, decoder == "software")
                renderer = override or ("software" if decoder == "software" else "opengles2")
                self.assertEqual(env["SDL_RENDER_DRIVER"], renderer)
                self.assertEqual(env.get("SDL_FRAMEBUFFER_ACCELERATION"), "0" if renderer == "software" else None)

    def test_viewer_ssh_wrapper(self):
        argv = [DRIVER, "viewer", "--host", "fixture", "--config", "/config", "--remote", "/remote"]

        def viewer(*args, **kwargs):
            command = Path("ssh").read_text().splitlines()[-1].split()
            for option in ("ClearAllForwardings=yes", "ForwardAgent=no", "ForwardX11=no",
                           "IdentityAgent=none", "IdentitiesOnly=yes"):
                self.assertIn("-o" + option, command)
            return Mock(returncode=1)

        with patch("sys.argv", argv), patch("builtins.print"), patch("shutil.which", return_value="/usr/bin/ssh"), \
                patch.object(sp, "check_output", return_value=""), patch.object(sp, "run"), \
                patch.object(sp, "Popen", viewer), patch.object(Path, "exists", return_value=False), \
                self.assertRaises(SystemExit) as status:
            runpy.run_path(str(Path(DRIVER).resolve()), run_name="__main__")
        self.assertEqual(status.exception.code, 1)

    def test_video_host(self):
        for encoder, status in product(ENCODERS, (0, 1, 70, 71, -signal.SIGPIPE, 243)):
            launches = []

            def launch(command, **kwargs):
                launches.append((command, kwargs.get("env", {}).copy()))
                return Mock(returncode=status if command[1] == "host" else 0, **{"poll.return_value": None})

            with self.subTest(encoder=encoder, status=status), patch("sys.argv", [DRIVER, "video-host", "--encoder", encoder]), \
                    patch("signal.signal"), patch.object(Path, "is_socket", return_value=True), \
                    patch.object(sp, "check_output", return_value=""), patch.object(sp, "Popen", launch), \
                    patch.object(sp, "run", launch):
                with self.assertRaises(SystemExit) as result:
                    runpy.run_path(str(Path(DRIVER).resolve()), run_name="__main__")
                self.assertEqual(result.exception.code, 71 if status == -signal.SIGPIPE else status)
                _, server, bridge, host = launches
                self.assertEqual([Path(cmd[0]).name for cmd, _ in launches],
                                 ["cc", "n2t-server", "n2t-wl", "game-video"])
                for _, env in (server, bridge):
                    self.assertEqual(env["LIBGL_ALWAYS_SOFTWARE"], "1")
                command, env = host
                self.assertEqual(command[1:], ["host", encoder, env["HOME"] + "/sock"])
                self.assertEqual(env.get("LIBGL_ALWAYS_SOFTWARE"), "1" if encoder == "libx264" else None)

    def test_live_pairs(self):
        driver = runpy.run_path(DRIVER)
        binary = Path("build/game-video").resolve()
        for encoder, decoder in PAIRS:
            with self.subTest(encoder=encoder, decoder=decoder), tempfile.TemporaryDirectory() as work:
                details = dict(probes=[])
                packet = None
                for role, codec in (("encoder", encoder), ("decoder", decoder)):
                    env = driver["trial_environment"](work) if role == "decoder" else None
                    packet = driver["probe"](role, codec, (), [binary, "probe-" + role],
                                             details, input=packet, env=env, cwd=work)
                    record = details["probes"][-1]
                    if record.get("exit") == driver["CODEC_ERROR"] and codec not in ("libx264", "software"):
                        self.skipTest(f"{codec} unavailable")
                    self.assertIsNotNone(packet, record)
                trial = sp.run(["python3", DRIVER, "video", "--encoder", encoder, "--decoder", decoder],
                               capture_output=True, text=True, timeout=35)
                self.assertEqual(trial.returncode, 0, trial.stderr)
                result = json.loads(trial.stdout)
                self.assertEqual((result["encoder"], result["decoder"]), (encoder, decoder))
                self.assertTrue(result["complete"])
                self.assertTrue(result["raw"]["frame"])


class AutoVideo(unittest.TestCase):
    def drive(self, options, codes, exits, packet=struct.pack("!II", 1, 32) + b"x", *, trace=None, expected=1):
        probes, launches, dirs = [], [], []
        codes, exits = iter(codes), iter(exits)

        def probe(command, **kwargs):
            probes.append(command)
            if command[-2] == "probe-decoder":
                self.assertEqual(kwargs["input"], packet)
                self.assertEqual("LIBGL_ALWAYS_SOFTWARE" in kwargs["env"], command[-1] == "software")
            self.assertEqual(kwargs["timeout"], 10)
            code = next(codes)
            if isinstance(code, Exception):
                raise code
            return sp.CompletedProcess(command, code, packet if command[-2] == "probe-encoder" else b"", b"private endpoint details")

        def launch(command, **kwargs):
            launches.append(command)
            if command[1] == "viewer":
                dirs.append(Path.cwd())
                Path("trace").write_text(trace or f"frame {len(dirs)} 1 0\n")
            return Mock(returncode=next(exits))

        with patch("sys.argv", [DRIVER, "video", *options]), patch("builtins.print") as output, \
                patch.object(sp, "run", probe), patch.object(sp, "Popen", launch):
            with self.assertRaises(SystemExit) as status:
                runpy.run_path(str(Path(DRIVER).resolve()), run_name="__main__")
        self.assertEqual(status.exception.code, expected)
        self.assertEqual(len(set(dirs)), len(dirs))
        return json.loads(output.call_args.args[0]), probes, launches

    def test_software_probes(self):
        binary = Path("build/game-video").resolve()
        with tempfile.TemporaryDirectory() as work:
            packet = sp.check_output([binary, "probe-encoder", "libx264"], cwd=work, timeout=10)
            self.assertEqual(struct.unpack("!I", packet[:4])[0], len(packet) - 8)
            sp.run([binary, "probe-decoder", "software"], input=packet, cwd=work, check=True, timeout=10)
            self.assertFalse(Path(work, "trace").exists())

    def test_malformed_decoder_input(self):
        for packet in (b"", struct.pack("!II", 1, 32) + b"x"):
            proc = sp.run(["build/game-video", "probe-decoder", "software"], input=packet,
                          capture_output=True, timeout=7)
            self.assertEqual(proc.returncode, 1, proc.stderr)

    def test_bad_probes_stop(self):
        for packet in (b"", b"garbage", struct.pack("!II", 2, 32) + b"x", struct.pack("!II", 1, 0) + b"x"):
            result, probes, launches = self.drive(["--encoder", "auto"], [0], [], packet)
            self.assertIn("invalid", result["probes"][0]["error"])
            self.assertEqual((len(probes), launches), (1, []))
        for codes in ([sp.TimeoutExpired("encoder", 10)], [0, sp.TimeoutExpired("decoder", 10)]):
            result, probes, launches = self.drive(["--encoder", "auto", "--decoder", "auto"], codes, [])
            self.assertEqual(result["probes"][-1]["error"], "timed out")
            self.assertIsNone(result["probes"][-1]["exit"])
            self.assertEqual((len(probes), launches), (len(codes), []))

    def test_timeout_prevents_retry(self):
        driver = runpy.run_path(DRIVER)
        trial = dict(timed_out=True, host_exit=70, gui_exit=71, encoder="h264_nvenc")
        self.assertIsNone(driver["fallback"](Mock(source_socket=None, encoder="auto"), trial))

    def test_endpoints(self):
        for remote, source in product((False, True), ("synthetic", "n2t")):
            options = ["--encoder", "auto", "--decoder", "auto", "--source", source]
            if remote:
                options += ["--host", "fixture", "--config", "/config", "--remote", "/remote"]
            result, probes, launches = self.drive(options, [70, 0, 0], [0, 0])
            self.assertEqual([cmd[-1] for cmd in probes], ["h264_nvenc", "h264_vaapi", "cuda"])
            self.assertEqual(probes[-1][0], Path("build/game-video").resolve())
            self.assertEqual(result["probes"][0]["error"], "unavailable")
            self.assertEqual((result["encoder"], result["decoder"]), ("h264_vaapi", "cuda"))
            host, viewer = launches
            self.assertEqual((host[-1], viewer[-1]), ("h264_vaapi", "cuda"))
            self.assertIn("video-host" if source == "n2t" else "host", host)
            if remote:
                self.assertEqual(probes[0][:-3], host[:host.index("fixture") + 1])
                self.assertIn("-oStrictHostKeyChecking=yes", probes[0])
                self.assertEqual(probes[0][-3], Path("/remote/game-video"))
            else:
                self.assertEqual(probes[0][0], probes[-1][0])

    def test_fresh_fallback_preserves_failures(self):
        result, _, launches = self.drive(["--encoder", "auto", "--decoder", "auto"],
                                         [0, 0], [70, 71, 71, 70, 70, 71])
        self.assertEqual([cmd[-1] for cmd in launches],
                         ["h264_nvenc", "cuda", "libx264", "cuda", "libx264", "software"])
        self.assertEqual(result["summary"]["failed_trials"], [1, 2, 3])
        self.assertEqual([t["raw"]["frame"][0][0] for t in result["trials"]], [1, 2, 3])
        self.assertEqual([t.get("fallback") for t in result["trials"]], ["encoder", "decoder", None])

    def test_simultaneous_errors(self):
        options = ["--encoder", "auto", "--decoder", "auto"]
        result, _, launches = self.drive(options, [0, 0], [70] * 4)
        self.assertEqual([cmd[-1] for cmd in launches], ["h264_nvenc", "cuda", "libx264", "software"])
        first, last = result["trials"]
        self.assertEqual(first["fallback"], "both")
        self.assertNotIn("fallback", last)
        self.assertEqual(first["codec_errors"], ["encoder", "decoder"])

    def test_trace_faults(self):
        for fault in ("bad", "key 1 1", "frame x 2 0", "key 1 2 1", "key 1 1 2",
                      "key 3 1 1\nkey 2 2 2", "key 2 1 2\nkey 3 2 1",
                      "key 5 1 5\nframe 2 2 1", "bytes 5 0 0\nbytes 4 0 0"):
            trace = f"frame 1 1 0\n{fault}\nframe 3 3 0\n"
            trial, _, launches = self.drive(["--encoder", "auto", "--decoder", "auto"],
                                            [0, 0], [70, 71], trace=trace)
            self.assertEqual(len(launches), 2)
            self.assertIn("error", trial)
            self.assertEqual((trial["host_exit"], trial["gui_exit"]), (70, 71))
            self.assertEqual((trial["encoder"], trial["decoder"]), ("h264_nvenc", "cuda"))
            self.assertEqual(len(trial["probes"]), 2)
            middle = [[2, 2, 1]] if "frame 2 2 1" in fault else []
            self.assertEqual(trial["raw"]["frame"], [[1, 1, 0], *middle, [3, 3, 0]])

    def test_stability_requires_ten_video_trials(self):
        for options in (["check"], ["video"], ["video", "--repeat", "9"], ["video", "--repeat", "11"]):
            with patch("sys.argv", [DRIVER, *options, "--stability-check"]), patch("sys.stderr"), \
                    patch.object(sp, "Popen") as start, self.assertRaises(SystemExit) as status:
                runpy.run_path(DRIVER, run_name="__main__")
            self.assertEqual(status.exception.code, 2)
            start.assert_not_called()

    def test_invalid_video_window(self):
        for start, end, size in [(0, 100, 5), (21, 100, 6), (0, 1, 6), (0, 20, 6)]:
            keys = "".join(f"key {i} {i} {i}\nframe {i+1} {i} {i}\n" for i in range(1, 21))
            trace = f"bytes {start} 5 0\n{keys}bytes {end} {size} 0\n"
            trial, _, _ = self.drive([], [], [0, 0], trace=trace)
            self.assertFalse(trial["complete"])
            self.assertNotIn("summary", trial)
            self.assertIn("error", trial)

    def test_stability(self):
        options = ["--repeat", "10", "--stability-check"]
        keys = "".join(f"key {i} {i} {i}\n" for i in range(1, 21))
        for duration, delay, size, passed in [
                (1000000000, 49999999, 3124999, True),
                (1000000001, 49000000, 3000000, False),
                (1000000000, 50000000, 3000000, False),
                (1000000000, 49000000, 3125000, False)]:
            frames = "".join(f"frame {delay+i} {i} {min(i, 20)}\n" for i in range(1, 58))
            trace = f"bytes 0 0 0\n{keys}{frames}bytes {duration} {size} 0\n"
            result, _, _ = self.drive(options, [], [0] * 20, trace=trace, expected=int(not passed))
            self.assertTrue(result["complete"])
            self.assertEqual(result["stability"]["passed"], passed)
            self.assertEqual(bool(result["stability"]["failures"]), not passed)
            if passed:
                good = result["trials"][0]
        check = runpy.run_path(DRIVER)["stability_check"]
        for change in (dict(encoder="h264_vaapi"), dict(complete=False), dict(summary={}),
                       dict(summary=dict(good["summary"], matched=19)),
                       dict(summary=dict(good["summary"], down_mbps=0)),
                       dict(summary=dict(good["summary"], down_mbps=None))):
            self.assertFalse(check([good] * 9 + [dict(good, **change)])["passed"])
        self.assertFalse(check([good] * 9)["passed"])
        self.assertFalse(check([good] * 10 + [dict(good, complete=False)])["passed"])

    def test_strict_and_unrelated(self):
        for options, codes, exits in [
                (["--encoder", "auto", "--decoder", "cuda"], [0], [70, 70]),
                (["--encoder", "h264_nvenc", "--decoder", "auto"], [0, 0], [70, 70]),
                (["--encoder", "auto", "--decoder", "cuda"], [0], [71, 70]),
                (["--encoder", "h264_nvenc", "--decoder", "auto"], [0, 0], [70, 71]),
                (["--decoder", "auto"], [0, 0], [255, 70]),
                (["--encoder", "auto"], [0], [1, 71]),
                (["--encoder", "auto", "--source-socket", "/sock"], [0], [70, 71]),
                (["--encoder", "auto"], [70, 70, 0], [70, 71]),
                (["--decoder", "auto"], [0, 70, 70, 0], [71, 70]),
                (["--encoder", "auto"], [255], []),
                (["--decoder", "auto"], [0, 1], [])]:
            with self.subTest(options=options, codes=codes):
                result, probes, launches = self.drive(options, codes, exits)
                self.assertEqual((len(probes), len(launches)), (len(codes), len(exits)))
                self.assertFalse(result["complete"])


class HostTimeout(unittest.TestCase):
    def host(self, pipesize=-1):
        host = sp.Popen(["build/game-video", "host", "libx264"],
                        stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.PIPE, pipesize=pipesize)
        self.addCleanup(host.communicate)
        self.addCleanup(host.kill)
        return host

    def startup_read(self, stream, size):
        deadline = time.monotonic() + 5
        data = bytearray()
        while len(data) < size:
            self.assertTrue(select.select([stream], [], [], max(0, deadline - time.monotonic()))[0])
            chunk = os.read(stream.fileno(), size - len(data))
            self.assertTrue(chunk)
            data.extend(chunk)
        return data

    def check_timeout(self, host, start, message):
        self.assertEqual(host.wait(timeout=6 - (time.monotonic() - start)), 1)
        self.assertIn(message, host.stderr.read())
        self.assertGreater(time.monotonic() - start, 4.5)

    def test_keys_without_ack(self):
        host = self.host()
        for _ in range(3):
            size, _ = struct.unpack("!II", self.startup_read(host.stdout, 8))
            self.startup_read(host.stdout, size)
        start = time.monotonic()
        for key in range(1, 5):
            time.sleep(0.5)
            host.stdin.write(bytes([key]))
            host.stdin.flush()
        self.check_timeout(host, start, b"viewer stalled")

    def test_blocked_output(self):
        host = self.host(pipesize=4096)
        self.assertEqual(len(self.startup_read(host.stdout, 8)), 8)
        self.check_timeout(host, time.monotonic(), b"video write timed out")


class ViewerFaults(unittest.TestCase):
    binary = Path("build/game-video").resolve()
    env = dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_RENDER_DRIVER="software")

    def test_close(self):
        for data, status, message in [(b"", 71, b"ended early"), (b"x", 1, b"truncated video header"),
                                      (struct.pack("!II", 2, 32) + b"x", 1, b"truncated access unit")]:
            with self.subTest(data=data), tempfile.TemporaryDirectory() as work:
                proc = sp.run([self.binary, "viewer", "software"], input=data, capture_output=True,
                              cwd=work, env=self.env, timeout=3)
                self.assertEqual(proc.returncode, status, proc.stderr)
                self.assertIn(message, proc.stderr)

    def test_read_stalls(self):
        for prefix, rest in [(b"", b""), (b"x", b""), (b"\0", struct.pack("!II", 8, 32)[1:] + b"x")]:
            with self.subTest(prefix=prefix), tempfile.TemporaryDirectory() as work:
                start = time.monotonic()
                proc = sp.Popen([self.binary, "viewer", "software"], cwd=work, env=self.env,
                                stdin=sp.PIPE, stdout=sp.DEVNULL, stderr=sp.PIPE)
                try:
                    proc.stdin.write(prefix)
                    proc.stdin.flush()
                    if rest:
                        time.sleep(2)  # Completing the header must not restart the deadline.
                        proc.stdin.write(rest)
                        proc.stdin.flush()
                    self.assertEqual(proc.wait(timeout=6.5 - (time.monotonic() - start)), 1)
                    self.assertGreater(time.monotonic() - start, 4.5)
                    self.assertIn(b"video read timed out", proc.stderr.read())
                finally:
                    proc.kill()
                    proc.communicate()

    def test_blocked_control(self):
        packet = sp.check_output([self.binary, "probe-encoder", "libx264"], timeout=10)
        read_fd, write_fd = os.pipe()
        with os.fdopen(read_fd, "rb"), os.fdopen(write_fd, "wb") as writer, tempfile.TemporaryDirectory() as work:
            os.set_blocking(write_fd, False)
            with self.assertRaises(BlockingIOError):
                while True:
                    os.write(write_fd, b"x" * 4096)
            os.set_blocking(write_fd, True)
            start = time.monotonic()
            proc = sp.run([self.binary, "viewer", "software"], input=packet, stdout=writer,
                          stderr=sp.PIPE, cwd=work, env=self.env, timeout=6.5)
            self.assertEqual(proc.returncode, 1, proc.stderr)
            self.assertGreater(time.monotonic() - start, 4.5)
            self.assertIn(b"control write timed out", proc.stderr)


class CodecDelay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = tempfile.TemporaryDirectory()
        cls.addClassCleanup(build.cleanup)
        cls.binary = Path(build.name) / "game-video"
        flags = sp.check_output(["pkg-config", "--cflags", "--libs", "sdl3", "libavcodec",
                                 "libavutil", "libswscale"], text=True).split()
        sp.run(["cc", "-O2", "tools/bench/test-game-video-delay.c", *flags,
                "-lm", "-o", cls.binary], check=True)

    def trial(self, excessive=None):
        with tempfile.TemporaryDirectory() as work:
            env = dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_RENDER_DRIVER="software")
            host = sp.Popen([self.binary, "host", "libx264"], stdin=sp.PIPE, stdout=sp.PIPE,
                            stderr=sp.PIPE, env=dict(env, EXCESSIVE="1") if excessive == "host" else env)
            self.addCleanup(host.communicate)
            self.addCleanup(host.kill)
            viewer = sp.run([self.binary, "viewer", "software"], cwd=work, stdin=host.stdout,
                            stdout=host.stdin, stderr=sp.PIPE, timeout=16,
                            env=dict(env, EXCESSIVE="1") if excessive == "viewer" else env)
            host.stdout.close()
            host.stdin.close()
            host.wait(timeout=3)
            errors = host.stderr.read() + viewer.stderr
            if excessive:
                codec = b"encoder" if excessive == "host" else b"decoder"
                self.assertEqual(host.returncode if excessive == "host" else viewer.returncode, 70, errors)
                self.assertIn(codec + b" delay exceeds", errors)
                return
            self.assertEqual((host.returncode, viewer.returncode), (0, 0), errors)
            ticks = [int(line.split()[2]) for line in Path(work, "trace").read_text().splitlines()
                     if line.startswith("frame ")]
            self.assertGreater(ticks[1] - ticks[0], 1)
            self.assertIn(f"drained {ticks[-1]}\n".encode(), errors)
            self.assertGreater(int(errors.split(b"unsent ")[1].split()[0]), ticks[-1])

    def test_delayed_round_trip(self):
        self.trial()

    def test_excessive_delay(self):
        for role in ("host", "viewer"):
            with self.subTest(role=role):
                self.trial(role)


if __name__ == "__main__":
    unittest.main()
