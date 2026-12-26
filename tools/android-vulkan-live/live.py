"""Inspect and temporarily replace graphics pipelines in a debuggable Vulkan app."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import time

HELPER = "org.gfxrecon.gui.vklive"
CACHE = "cache/gfxrecon-vk-live"
VIEWS = ("solid", "tint", "program_id", "uv", "uv_density")


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Session:
    def __init__(self, args):
        self.adb = args.adb
        self.path = args.session.resolve() / "session.json"
        if args.command == "start":
            self.state = dict(serial=args.serial, app=args.package, nonce=secrets.token_hex(16),
                              written=[], selection=[], restored=False)
        else:
            self.state = json.loads(self.path.read_text(encoding="utf-8"))
        self.serial = self.state["serial"]
        self.app = self.state["app"]
        require(re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._:-]*", self.serial), "Invalid serial")
        require(re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+", self.app)
                and self.app != HELPER, "Invalid target package")
        require(re.fullmatch(r"[0-9a-f]{32}", self.state["nonce"]), "Invalid session")
        self.settings = {"gpu_debug_layer_app": HELPER, "gpu_debug_layers": "VK_LAYER_GFXRECON_live",
                         "gpu_debug_app": self.app, "enable_gpu_debug_layers": "1"}

    def save(self):
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.state, indent=2), encoding="utf-8")
        os.replace(tmp, self.path)

    def run(self, *args, binary=False, missing_ok=False):
        result = subprocess.run([self.adb, "-s", self.serial, *args], capture_output=True,
                                timeout=90 if args[0] == "install" else 20)
        if missing_ok and result.returncode == 1 and not (result.stderr or result.stdout):
            return ""
        require(not result.returncode, "ADB failed: " + result.stderr.decode(errors="replace")[:300])
        return result.stdout if binary else result.stdout.decode(errors="replace").strip()

    def shell(self, *args):
        return self.run("shell", *args)

    def own(self, command):
        return self.shell(f"run-as {self.app} sh -c '{command}'")

    def pid(self):
        value = self.run("shell", "pidof", self.app, missing_ok=True)
        require(not value or re.fullmatch(r"[1-9][0-9]*", value), "Expected one target process")
        return int(value) if value else None

    def device(self):
        value = self.shell("getprop", "ro.serialno")
        require(value and value != "unknown", "Cannot identify the device")
        return digest(value.encode())

    def read_settings(self):
        lines = self.shell("settings", "list", "global").splitlines()
        require(any("=" in line for line in lines), "Cannot read global settings")
        values = dict(line.split("=", 1) for line in lines if "=" in line)
        current = {key: values.get(key) for key in self.settings}
        for value in current.values():
            require(value is None or re.fullmatch(r"[a-zA-Z0-9._:]*", value),
                    "Unsupported existing GPU debug setting")
        return current

    def put(self, key, value):
        require(key in self.settings, "Unknown setting")
        if value is None:
            self.shell("settings", "delete", "global", key)
        else:
            require(re.fullmatch(r"[a-zA-Z0-9._:]*", value), "Invalid setting")
            self.shell("settings", "put", "global", key, value or "''")

    def installed(self):
        return "package:" + HELPER in self.shell("pm", "list", "packages", HELPER).splitlines()

    def verify_apk(self):
        match = re.fullmatch(r"package:(/data/app/[A-Za-z0-9._/+~=\-]+\.apk)",
                             self.shell("pm", "path", HELPER))
        require(match and self.shell("sha256sum", match[1]).split()[0] == self.state["apk"],
                "Unexpected layer APK, refusing to modify it")

    def start(self, apk):
        s = self.state
        api = int(self.shell("getprop", "ro.build.version.sdk"))
        require(api >= 29 and self.shell("getprop", "ro.product.cpu.abi") == "arm64-v8a",
                "Requires arm64 Android 10 or later")
        require(self.shell("am", "get-current-user") == "0", "Requires the primary Android user")
        info = self.shell("dumpsys", "package", self.app)
        require(re.search(r"^\s*(?:flags|pkgFlags)=\[[^\n\]]*\bDEBUGGABLE\b", info, re.M)
                and not re.search(r"primaryCpuAbi=(?:armeabi|x86)", info),
                "Install a debuggable arm64 build of the target")
        component = self.shell("cmd", "package", "resolve-activity", "--brief", "-a",
                               "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER",
                               self.app).splitlines()[-1]
        require(re.fullmatch(re.escape(self.app) + r"/[a-zA-Z0-9._]+", component), "No launcher activity")
        s.update(device=self.device(), previous=self.read_settings(), apk=digest(apk.read_bytes()))
        require(not s["previous"]["gpu_debug_layers"], "Another Vulkan layer is configured")
        require(not self.installed(), "Layer package already present. Recover the previous session first")
        require(self.own(f"if test -e {CACHE}; then echo busy; else echo free; fi") == "free",
                "App already has a diagnostics session")
        self.path.parent.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.save()
        try:
            s["installing"] = True
            self.save()
            flags = ["--force-queryable"] if api >= 30 else []
            require("Success" in self.run("install", *flags, str(apk)), "Layer installation failed")
            self.verify_apk()
            self.shell("am", "force-stop", self.app)
            s["cache"] = True
            self.save()
            self.own(f"mkdir -p cache && mkdir {CACHE} && echo {s['nonce']} > {CACHE}/session")
            for key, value in self.settings.items():
                if s["previous"][key] != value:
                    s["written"].append(key)
                    self.save()
                    self.put(key, value)
            require(self.read_settings() == self.settings, "Layer settings did not stick")
            s["launched"] = True
            self.save()
            self.shell("am", "start", "-n", component)
            deadline = time.monotonic() + 55
            while time.monotonic() < deadline:
                pid = self.pid()
                if pid and not s.get("pid"):
                    s["pid"] = pid
                    self.save()
                require(pid == s.get("pid"), "Target exited or restarted during startup")
                if pid and self.own(f"if test -s {CACHE}/status; then echo ready; fi") == "ready":
                    return self.summary(self.read())
                time.sleep(.4)
            raise RuntimeError("No Vulkan present. Check the graphics API and Android layer logs")
        except (Exception, KeyboardInterrupt):
            self.stop()
            raise

    def stop(self):
        s = self.state
        if s["restored"]:
            return {"restored": True}
        require(self.device() == s["device"], "Different device")
        current = self.read_settings()
        for key in s["written"]:
            require(current[key] in (s["previous"][key], self.settings[key]),
                    "External change to " + key + ". Session retained")
        if s.get("launched"):
            pid = self.pid()
            if pid:
                require(pid == s.get("pid"), "Refusing to stop a different process")
                self.shell("am", "force-stop", self.app)
                require(not self.pid(), "Target is still running")
        for key in reversed(s["written"]):
            if current[key] != s["previous"][key]:
                self.put(key, s["previous"][key])
        verified = self.read_settings()
        require(all(verified[k] == s["previous"][k] for k in s["written"]), "Settings not restored")
        if s.get("cache"):
            nonce = self.own(f"if test -e {CACHE}/session; then cat {CACHE}/session; fi")
            require(not nonce or nonce == s["nonce"], "Different app session")
            if nonce:
                self.own(f"cd {CACHE} && rm -f request request.tmp status status.tmp session && "
                         "cd .. && rmdir gfxrecon-vk-live")
            s["cache"] = False
            self.save()
        if s.get("installing") and self.installed():
            self.verify_apk()
            require("Success" in self.run("uninstall", HELPER) and not self.installed(), "Uninstall failed")
        s["restored"] = True
        self.save()
        return {"restored": True, "settings_verified": len(s["written"])}

    def read(self):
        status = json.loads(self.own(f"cat {CACHE}/status"))
        require(status["protocol"] == 1 and status["nonce"] == self.state["nonce"]
                and status["pid"] == self.state["pid"], "Stale layer status")
        return status

    def identity(self, pipeline):
        return f"vk:{self.state['nonce']}:{self.state['pid']}:{pipeline}"

    def summary(self, status):
        selected = status["selected"]
        rules = [{"identity": self.identity(selected), "view": status["mode"],
                  "color": f"#{status['rgb']:06x}"}] if selected else []
        return dict(app=self.app, pid=status["pid"], frame=status["frame"], counters=status["counters"],
                    rules=rules, failures=[status["error"]] if status["error"] else [])

    def sample(self, before):
        time.sleep(1)
        status = self.read()
        require(status["frame"] > before["frame"], "No new presents during sample")
        previous = {row[0]: row[1] for row in before["pipelines"]}
        rows = []
        for index, draws, last, editable, uv in status["pipelines"]:
            rows.append(dict(pipeline=index, identity=self.identity(index), draws=draws,
                             sample_count=draws - previous.get(index, 0), last_draw_frame=last,
                             editable=bool(editable), views=(VIEWS if uv else VIEWS[:3]) if editable else []))
        rows.sort(key=lambda row: row["sample_count"], reverse=True)
        self.state["selection"] = [row["identity"] for row in rows if row["editable"]]
        self.save()
        return dict(self.summary(status), pipelines=rows)

    def change(self, before, args):
        s = self.state
        index = rgb = 0
        view = "reset"
        if args.command == "reset":
            require(before["selected"] and s.get("rule") ==
                    [self.identity(before["selected"]), before["mode"], before["rgb"]],
                    "No matching owned rule")
        else:
            require(not before["selected"], "Reset the current rule first")
            require(args.identity in s["selection"], "Select an editable pipeline from this session")
            row = next((r for r in before["pipelines"] if self.identity(r[0]) == args.identity), None)
            require(row and row[3], "Pipeline expired or read-only")
            view = args.view
            require(row[4] or view not in VIEWS[3:], "No direct UV input")
            index = row[0]
            if view in ("solid", "tint"):
                require(re.fullmatch(r"#[a-fA-F0-9]{6}", args.color or ""), "Pass --color '#RRGGBB'")
                rgb = int(args.color[1:], 16)
            elif view == "program_id":
                rgb = 0x338ced  # GLES diagnostic palette slot 1
            s["rule"] = [args.identity, view, rgb]
            self.save()
        require(type(index) is int and type(before["ack"]) is int, "Invalid layer response")
        seq = before["ack"] + 1
        self.own(f"cd {CACHE} && echo {s['nonce']} {seq} {index} {view} {rgb} > request.tmp "
                 "&& mv request.tmp request")
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            time.sleep(.2)
            status = self.read()
            if status["ack"] < seq:
                continue
            require(status["ack"] == seq and not status["error"] and status["selected"] == index
                    and status["mode"] == view and (not index or status["rgb"] == rgb),
                    "Rule rejected: " + status["error"])
            if not index:
                s.pop("rule", None)
                self.save()
            return self.summary(status)
        raise RuntimeError("No rule acknowledgement. Inspect info before retrying")

    def frame(self, before, output):
        def focused():
            return " " + self.app + "/" in self.shell("dumpsys window | grep mCurrentFocus | head -1")
        require(focused(), "Bring the target to the foreground")
        data = self.run("exec-out", "screencap", "-p", binary=True)
        require(data.startswith(b"\x89PNG\r\n\x1a\n"), "Expected a PNG screenshot")
        after = self.read()
        require(focused() and self.pid() == after["pid"] and after["ack"] == before["ack"],
                "Target or rule changed during screenshot")
        with output.open("xb") as stream:
            stream.write(data)
        return dict(self.summary(after), sha256=digest(data), output=str(output))

    def execute(self, args):
        if args.command == "start":
            return self.start(args.apk)
        if args.command in ("stop", "recover"):
            return self.stop()
        require(not self.state["restored"] and self.device() == self.state["device"]
                and self.pid() == self.state.get("pid") and self.state.get("pid"), "Inactive session")
        status = self.read()
        if args.command == "info":
            return self.summary(status)
        if args.command == "pipelines":
            return self.sample(status)
        if args.command == "frame":
            return self.frame(status, args.output)
        return self.change(status, args)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--session", type=Path, required=True, help="New directory for start, reuse thereafter")
    sub = parser.add_subparsers(dest="command", required=True)
    start = sub.add_parser("start", help="Install layer and restart the app")
    start.add_argument("--serial", required=True)
    start.add_argument("--package", required=True)
    start.add_argument("--apk", type=Path, required=True)
    start.add_argument("--confirm", action="store_true", required=True)
    sub.add_parser("info")
    sub.add_parser("pipelines")
    sub.add_parser("frame").add_argument("--output", type=Path, required=True)
    mode = sub.add_parser("mode")
    mode.add_argument("view", choices=VIEWS)
    mode.add_argument("--identity", required=True)
    mode.add_argument("--color")
    sub.add_parser("reset")
    for command in ("stop", "recover"):
        sub.add_parser(command, help="Stop the target and restore device settings").add_argument(
            "--confirm", action="store_true", required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(Session(args).execute(args)))
    except (KeyError, IndexError, ValueError, OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(json.dumps({"error": str(error)}))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
