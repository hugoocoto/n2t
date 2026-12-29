"""Exercise matrix exit status and retention without hardware or SSH."""
import contextlib
import io
import json
from itertools import product
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import patch


class VideoPairs(unittest.TestCase):
    def test_matrix(self):
        faults = (None, "empty", "unstable", "encoder", "decoder", "fallback")
        for repeated, fault in product((False, True), faults):
            def drive(command, **kwargs):
                trial = dict(encoder=command[-3], decoder=command[-1])
                result = dict(complete=True, stability=dict(passed=True))
                if repeated:
                    result["trials"] = [trial.copy()] * 9 + [trial]
                if command[-3:] == ["h264_nvenc", "--decoder", "cuda"]:
                    if fault == "empty":
                        return subprocess.CompletedProcess(command, 2, b"")
                    if fault == "unstable":
                        result["stability"]["passed"] = False
                    if fault == "encoder":
                        trial["encoder"] = "libx264"
                    if fault == "decoder":
                        trial["decoder"] = "software"
                    if fault == "fallback":
                        trial["fallback"] = "both"
                if not repeated:
                    result.update(trial)
                return subprocess.CompletedProcess(command, 0, json.dumps(result).encode())

            argv = ["video-pairs.py"] + (["--stability-check"] if repeated else [])
            output = io.StringIO()
            directory = tempfile.TemporaryDirectory()
            self.addCleanup(directory.cleanup)
            work = Path(directory.name)
            with patch("tempfile.mkdtemp", return_value=work), \
                    patch("sys.argv", argv), \
                    patch("subprocess.run", side_effect=drive) as run, \
                    contextlib.redirect_stdout(output), self.assertRaises(SystemExit) as status:
                runpy.run_path(str(Path(__file__).with_name("video-pairs.py")))
            self.assertEqual(status.exception.code, int(bool(fault) and (repeated or fault != "unstable")))
            for suffix in ("json", "log"):
                self.assertEqual(len(list(work.glob(f"*.{suffix}"))), 9)
            for call in run.call_args_list:
                self.assertEqual("--repeat" in call.args[0], repeated)
                self.assertEqual("10" in call.args[0], repeated)
                self.assertNotIn("auto", call.args[0])
            if fault in ("encoder", "decoder", "fallback"):
                self.assertIn("complete=False", output.getvalue())


if __name__ == "__main__":
    unittest.main()
