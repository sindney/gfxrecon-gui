"""Opt-in pure file-format contracts against the real native window indexer.

Set GFXRECON_GLES_WINDOW_INDEX to the built host executable. No device, replay,
fake process service or Python runtime dependency is involved.
"""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INDEXER = os.environ.get("GFXRECON_GLES_WINDOW_INDEX", "")
spec = importlib.util.spec_from_file_location("gles_format", ROOT / "thirdparty/apitrace-android/tools/make_gles_fixtures.py")
codec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(codec)


def trace(pending=False, disorder=False):
    u = codec.varuint
    def string(text):
        data = text.encode("ascii")
        return u(len(data)) + data
    signatures = set()
    payload = bytearray(u(6) + u(6) + u(0))
    def enter(sig, name, args, thread=0):
        payload.extend(b"\x00" + u(thread) + u(sig))
        if sig not in signatures:
            payload.extend(string(name) + u(len(args)))
            for key, value in args:
                payload.extend(string(key))
            signatures.add(sig)
        for i, (key, value) in enumerate(args):
            payload.extend(b"\x01" + u(i) + b"\x04" + u(value))
        payload.extend(b"\x00")
    def leave(call):
        payload.extend(b"\x01" + u(call) + b"\x00")
    def swap():
        enter(1, "eglSwapBuffers", [("dpy", 1), ("surface", 2)])
    def bind(thread=0):
        enter(2, "glBindBuffer", [("target", 34962), ("buffer", 7)], thread)
    swap()  # call 0
    if pending:
        bind(1)  # enters in the prefix, returns in the window
        leave(0)
        leave(1)
        swap()
        leave(2)
    elif disorder:
        leave(0)
        bind(0)  # call 1 is pending while call 2 completes
        bind(1)
        leave(2)
        leave(1)
        swap()
        leave(3)
    else:
        leave(0)
        bind()
        leave(1)
        swap()
        leave(2)
    return b"at" + codec.snappy_literal(bytes(payload))


@unittest.skipUnless(INDEXER, "set GFXRECON_GLES_WINDOW_INDEX for native file-format contracts")
class WindowIndexTests(unittest.TestCase):
    def run_index(self, contents, window=1):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        directory = Path(self.temp.name)
        capture = directory / "input.trace"
        capture.write_bytes(contents)
        output, meta = directory / "window.dump", directory / "window.json"
        result = subprocess.run([INDEXER, str(capture), "1", str(window), str(output), str(meta)], capture_output=True, timeout=20)
        self.assertEqual(capture.read_bytes(), contents)
        return result, output, meta

    def test_exact_complete_window(self):
        result, output, meta = self.run_index(trace())
        self.assertEqual(result.returncode, 0, result.stderr)
        value = json.loads(meta.read_text())
        self.assertEqual((value["first_call"], value["last_call"], value["prefix_calls"], value["dumped_calls"]), (1, 2, 1, 2))
        lines = output.read_text().splitlines()
        self.assertEqual(len(lines), 2)
        self.assertIn("glBindBuffer(target = 34962, buffer = 7)", lines[0])
        self.assertFalse(list(output.parent.glob("*.partial")))

    def test_pending_entry_arguments_require_fallback(self):
        result, output, meta = self.run_index(trace(pending=True))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"window_index_fallback: A pending call", result.stderr)
        self.assertFalse(output.exists() or meta.exists() or list(output.parent.glob("*.partial")))

    def test_out_of_order_calls_require_fallback(self):
        result, output, meta = self.run_index(trace(disorder=True))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"window_index_fallback:", result.stderr)
        self.assertFalse(output.exists() or meta.exists() or list(output.parent.glob("*.partial")))

    def test_incomplete_window_never_publishes(self):
        result, output, meta = self.run_index(trace(), window=2)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"manifest_mismatch:", result.stderr)
        self.assertFalse(output.exists() or meta.exists() or list(output.parent.glob("*.partial")))


if __name__ == "__main__":
    unittest.main()
