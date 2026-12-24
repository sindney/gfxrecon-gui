"""Device-free regression for the GLES program-binary count/list fix.

Runs the pinned apitrace wrapper generator in a scratch copy with the tracked
patch applied, and checks the emitted state-query wrappers route the two
program-binary pnames through the retention policy and size the format list from
the real driver count.

Run: python -m unittest tests.test_gles_program_binary_formats -v
"""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
APITRACE = REPO / "thirdparty" / "apitrace"
PATCH = REPO / "cmake" / "apitrace-android-program-formats.patch"
STATE_QUERIES = ("glGetIntegerv", "glGetInteger64v", "glGetInteger64vAPPLE",
                 "glGetBooleanv", "glGetFloatv", "glGetDoublev", "glGetFixedv")


def generated_wrappers() -> dict[str, str]:
    """Generate patched agent wrappers entirely in scratch; return per-function bodies."""
    with tempfile.TemporaryDirectory(prefix="gles-binary-formats-") as scratch:
        work = Path(scratch)
        for name in ("wrappers", "specs", "dispatch"):
            shutil.copytree(APITRACE / name, work / name)
        applied = subprocess.run(["git", "apply", "-"], cwd=str(work), input=PATCH.read_bytes(),
                                 capture_output=True)
        if applied.returncode != 0:
            raise AssertionError(f"patch does not apply: {applied.stderr.decode(errors='replace')}")
        result = subprocess.run([sys.executable, "wrappers/egltrace.py", "--gfxrecon-agent"],
                                cwd=str(work), capture_output=True, text=True, timeout=600)
        if result.returncode != 0 or not result.stdout.strip():
            raise AssertionError(f"generator failed: {result.stderr[-4000:]}")
        source = result.stdout
    bodies = {}
    for function in STATE_QUERIES:
        # Anchor on the definition, not the eglGetProcAddress dispatch table.
        match = re.search(rf"\n[^;\n]*APIENTRY {function}\([^{{}}]*\)\s*\{{(.*?)\n\}}\n",
                          source, re.S)
        if match is None:
            raise AssertionError(f"no generated wrapper for {function}")
        bodies[function] = match.group(1)
    return bodies


class ProgramBinaryFormatWrapperTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not PATCH.is_file():
            raise AssertionError(f"tracked patch is missing: {PATCH}")
        cls.bodies = generated_wrappers()

    def test_routing_and_list_length(self) -> None:
        for function, body in self.bodies.items():
            with self.subTest(function=function):
                # Both pnames are routed through the runtime retention policy.
                self.assertIn("GL_NUM_PROGRAM_BINARY_FORMATS", body)
                self.assertIn("GL_PROGRAM_BINARY_FORMATS", body)
                self.assertRegex(body, r"if \(!gfx::gles_agent::RetainShaderSources\(\)\) \{")
                # Retention on: the advertised count is answered as 0.
                self.assertIn("*params = 0;", body)
                # Retention off: the real driver result is forwarded, bypassing
                # the desktop glcaps override that hides formats unconditionally.
                self.assertRegex(body, rf"RetainShaderSources\(\)\) \{{\s*_{function}\(pname, params\);")
                # The list length comes from the driver count and is clamped,
                # never from the desktop _gl_param_size table.
                self.assertRegex(body, r"_glGetInteger\(GL_NUM_PROGRAM_BINARY_FORMATS\) : 0;")
                self.assertRegex(body, r"count > 0 \? count : 0")


if __name__ == "__main__":
    unittest.main(verbosity=2)
