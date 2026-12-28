"""Exercise the command protocol with an isolated, in-memory Android device."""
import json
from pathlib import Path
import re
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import live


class FakeDevice:
    def __init__(self):
        self.original = {"enable_gpu_debug_layers": "1", "gpu_debug_layer_app": "existing.helper",
                         "gpu_debug_app": "existing.app"}
        self.settings = self.original.copy()
        self.serial = "test"
        self.layer = False
        self.apk = b"layer"
        self.pid = None
        self.fail = None
        self.cache = None
        self.focus = "test.game"
        self.status = dict(protocol=1, pid=42, frame=0, ack=0, mode="reset", rgb=0, error="",
                           selected=0, pipelines=[[1, 10, 10, 1, 1], [2, 5, 9, 1, 0], [3, 2, 1, 0, 0]],
                           counters={"build_failures": 0})

    def run(self, *args, **kwargs):
        cmd = " ".join(args)
        commands = {
            "shell getprop ro.serialno": self.serial,
            "shell getprop ro.build.version.sdk": "33",
            "shell getprop ro.product.cpu.abi": "arm64-v8a",
            "shell am get-current-user": "0",
            "shell dumpsys package test.game": "flags=[ DEBUGGABLE ]",
            "shell pm list packages " + live.HELPER: "package:" + live.HELPER if self.layer else "",
            "shell pm path " + live.HELPER: "package:/data/app/test/base.apk",
            "shell sha256sum /data/app/test/base.apk": live.digest(self.apk) + "  base.apk",
            "shell settings list global": "\n".join(k + "=" + v for k, v in self.settings.items()),
            "shell pidof test.game": str(self.pid or ""),
        }
        if cmd in commands:
            return commands[cmd]
        if cmd.startswith("shell cmd package resolve-activity"):
            return "test.game/.Main"
        if cmd.startswith("install --force-queryable "):
            self.layer = True
            return "Success"
        if cmd == "uninstall " + live.HELPER:
            self.layer = False
            return "Success"
        if cmd.startswith("shell settings put global "):
            key, value = args[4:]
            self.settings[key] = value
            if self.fail == key:
                self.fail = None
                raise RuntimeError("Interrupted write")
            return ""
        if cmd.startswith("shell settings delete global "):
            self.settings.pop(args[4], None)
            return ""
        if cmd == "shell am force-stop test.game":
            self.pid = None
            return ""
        if cmd == "shell am start -n test.game/.Main":
            self.pid = 42
            return ""
        if cmd.startswith("shell dumpsys window"):
            return "mCurrentFocus=Window{u0 " + self.focus + "/.Main}"
        if cmd == "exec-out screencap -p":
            self.focus = "other.app"
            return b"\x89PNG\r\n\x1a\n"
        if cmd.startswith("shell run-as test.game "):
            if "echo busy" in cmd:
                return "free" if not self.cache else "busy"
            if "mkdir -p" in cmd:
                self.cache = re.search(r"echo ([a-f0-9]{32})", cmd)[1]
                self.status["nonce"] = self.cache
                return ""
            if "echo ready" in cmd:
                return "ready"
            if "/status" in cmd:
                self.status["frame"] += 1
                self.status["pipelines"][0][1] += 1
                return json.dumps(self.status)
            if "> request.tmp" in cmd:
                nonce, seq, index, view, rgb = cmd.split("echo ")[1].split(" >")[0].split()
                if self.cache != nonce:
                    raise AssertionError("Wrong session")
                self.status.update(ack=int(seq), selected=int(index), mode=view, rgb=int(rgb))
                return ""
            if "/session" in cmd:
                return self.cache
            if "rmdir" in cmd:
                self.cache = None
                return ""
        raise AssertionError(cmd)


class LiveTests(unittest.TestCase):
    def setUp(self):
        self.device = FakeDevice()
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.apk = self.root / "live.apk"
        self.apk.write_bytes(self.device.apk)
        for p in [patch.object(live.Session, "run", self.device.run), patch.object(live.time, "sleep")]:
            p.start()
            self.addCleanup(p.stop)

    def request(self, command, **kwargs):
        args = SimpleNamespace(adb="adb", session=self.root / "test", command=command, serial="test",
                               package="test.game", apk=self.apk, **kwargs)
        return live.Session(args).execute(args)

    def check_restored(self):
        self.assertFalse(self.device.layer)
        self.assertIsNone(self.device.pid)
        self.assertIsNone(self.device.cache)
        self.assertEqual(self.device.settings, self.device.original)

    def test_views_and_reset(self):
        self.request("start")
        target, no_uv, read_only = self.request("pipelines")["pipelines"]
        self.assertEqual(target["sample_count"], 1)
        self.assertNotIn("uv", no_uv["views"])
        self.assertFalse(read_only["views"])
        for row in [read_only, no_uv]:
            with self.assertRaises(RuntimeError):
                self.request("mode", identity=row["identity"], view="uv")
        for view in live.VIEWS:
            edit = dict(view=view, identity=target["identity"], color="#ff00bf")
            rule, = self.request("mode", **edit)["rules"]
            self.assertEqual(rule["view"], view)
            self.assertEqual(rule["identity"], target["identity"])
            if view == "program_id":
                self.assertEqual(rule["color"], "#338ced")
            with self.assertRaisesRegex(RuntimeError, "Reset"):
                self.request("mode", **edit)
            self.assertEqual(self.request("reset")["rules"], [])
        self.request("stop")
        self.check_restored()

    def test_unrelated_layer(self):
        self.device.settings["gpu_debug_layers"] = "VK_LAYER_OTHER"
        with self.assertRaisesRegex(RuntimeError, "Another Vulkan"):
            self.request("start")
        self.assertFalse(self.device.layer)
        self.assertEqual(self.device.settings["gpu_debug_layers"], "VK_LAYER_OTHER")

    def test_rollback_partially_applied_settings(self):
        self.device.fail = "gpu_debug_layers"
        with self.assertRaisesRegex(RuntimeError, "Interrupted"):
            self.request("start")
        self.check_restored()

    def test_recovery_conflicts_and_process_exit(self):
        self.request("start")
        self.device.serial = "other"
        with self.assertRaisesRegex(RuntimeError, "Different device"):
            self.request("recover")
        self.device.serial = "test"
        self.device.settings["gpu_debug_app"] = "other.app"
        with self.assertRaisesRegex(RuntimeError, "External change"):
            self.request("stop")
        self.device.settings["gpu_debug_app"] = "test.game"
        self.device.pid = 73
        with self.assertRaisesRegex(RuntimeError, "different process"):
            self.request("stop")
        self.device.pid = None
        self.device.apk = b"foreign"
        with self.assertRaisesRegex(RuntimeError, "Unexpected layer"):
            self.request("recover")
        self.assertTrue(self.device.layer)
        self.device.apk = b"layer"
        self.request("recover")
        self.check_restored()

    def test_stale_pipeline_and_changed_foreground(self):
        self.request("start")
        identity = self.request("pipelines")["pipelines"][0]["identity"]
        self.device.status["pipelines"].pop(0)
        with self.assertRaisesRegex(RuntimeError, "expired"):
            self.request("mode", view="solid", identity=identity, color="#001122")
        png = self.root / "shot.png"
        with self.assertRaisesRegex(RuntimeError, "changed"):
            self.request("frame", output=png)
        self.assertFalse(png.exists())
        self.request("stop")
        self.check_restored()


if __name__ == "__main__":
    unittest.main()
