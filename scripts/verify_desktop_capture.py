"""Exercise desktop capture, replay, GUI startup, and controller shutdown."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import queue
import subprocess
import tempfile
import threading
import time


def run(command, *, cwd, env=None, code=0, timeout=60):
    result = subprocess.run(command, cwd=cwd, env=env, capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=timeout)
    if result.returncode != code:
        raise ValueError(f"{command} exited {result.returncode}, expected {code}:\n{result.stdout}\n{result.stderr}")
    return result


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def request(inbox, request_id, body="{}"):
    target = inbox / (request_id + ".json")
    pending = target.with_suffix(".tmp")
    pending.write_text(body, encoding="utf-8")
    os.replace(pending, target)


class Controller:
    def __init__(self, command, scratch, environment, label):
        self.stderr = scratch / f"controller-{label}.log"
        with self.stderr.open("w", encoding="utf-8") as log:
            self.process = subprocess.Popen(command, cwd=scratch, env=environment, stdout=subprocess.PIPE,
                                            stderr=log, text=True, encoding="utf-8", errors="replace")
        self.output = queue.Queue()
        self.events = []
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        with self.process.stdout as stream:
            for line in stream:
                self.output.put(line)
        self.output.put(None)

    def event(self, name, request_id=None):
        try:
            line = self.output.get(timeout=65)
        except queue.Empty:
            line = None
        require(line is not None, f"Missing {name}. Events: {self.events}\n{self.stderr.read_text(encoding='utf-8')}")
        event = json.loads(line)
        self.events.append(event)
        require(event.get("schema") == "gfxrecon-desktop-session/1" and event.get("event") == name and
                (request_id is None or event.get("request_id") == request_id), f"Expected {name} for {request_id}, got {event}")
        return event

    def finish(self):
        require(self.process.wait(timeout=15) == 0, f"Controller failed: {self.events}")
        self.reader.join(timeout=3)
        require(self.output.get(timeout=3) is None, "Controller printed data after session_ended")

    def cleanup(self, stop):
        if self.process.poll() is None:
            if stop.parent.is_dir():
                stop.touch()
            try:
                self.process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=8)
        self.reader.join(timeout=3)


def verify(cli, gui, gfxr, fixture, scratch, environment=None, tools=None, vulkan_exe=None, vulkan_cwd=None):
    scratch = scratch.resolve()
    settings = scratch / "settings"
    common = ["--settings-dir", settings, "--quiet"]
    if tools:
        common += ["--tools", tools]

    def invoke(*words):
        result = run([cli, *words, *common], cwd=scratch, env=environment)
        document = json.loads(result.stdout)
        require(document["ok"], document)
        return document["result"]

    def open_in_gui(*words, code=0):
        # The GUI discovers tools independently from the CLI.
        result = run([gui, "--settings-dir", settings, "--open", *words, "--quit-when-ready"],
                     cwd=scratch, env=environment, code=code)
        return result.stdout + result.stderr

    capabilities = invoke("doctor", "desktop")
    described = invoke("describe")
    require(described["desktop_capture"] == capabilities, "describe and doctor disagree on desktop capability")
    require(capabilities["apis"]["opengl"]["available"], capabilities)
    if os.name != "nt":
        require(capabilities["apis"]["vulkan"]["code"] == "unsupported_platform", capabilities)
        unsupported = run([cli, "capture", "desktop", "--api", "vulkan", "--exe", fixture, *common],
                          cwd=scratch, env=environment, code=4)
        failed, ended = [json.loads(line) for line in unsupported.stdout.splitlines()]
        require(failed["error"]["code"] == "unsupported_platform" and ended["event"] == "session_ended",
                "Unsupported Vulkan launch did not report its capability")

    require("recorded calls across 3 frames" in open_in_gui(gfxr), "GUI did not index the direct .gfxr launch")
    require("requires a capture path" in open_in_gui(code=1), "Missing --open argument did not reach the problem dialog")
    require("Capture file does not exist" in open_in_gui(scratch / "missing.trace", code=1),
            "Invalid --open path did not reach the problem dialog")

    def captures(api, executable, cwd, arguments, label, close=False):
        session = scratch / label
        stop = session / "stop"
        command = [cli, "capture", "desktop", "--api", api, "--exe", executable, "--cwd", cwd,
                   "--out", session, "--frames", "3", "--timeout", "55", *arguments, *common]
        if close:
            command.append("--close-app")
        controller = Controller(command, scratch, environment, label)
        launcher_pid = None
        try:
            armed = controller.event("armed")
            launcher_pid = armed["launcher_pid"]
            inbox = Path(armed["requests"])
            require(Path(armed["stop_file"]) == stop and armed["frames_per_capture"] == 3, armed)
            request(inbox, "invalid", "[]")
            controller.event("capture_failed", "invalid")
            output = []
            for request_id in ("first", "second"):
                request(inbox, request_id)
                controller.event("recording", request_id)
                complete = controller.event("capture_complete", request_id)
                path = Path(complete["capture_path"])
                frames = complete["frame_range"]
                require(complete["status"] == "complete" and complete["api"] == api and path.is_absolute() and
                        path.is_file() and frames["count"] == 3 and frames["first"] > 1 and
                        frames["last"] == frames["first"] + 2, complete)
                if output:
                    require(frames["first"] > output[-1]["frame_range"]["last"] and
                            complete["capture_path"] != output[-1]["capture_path"], "Captures overlap")
                output.append(complete)
            request(inbox, "first")
            duplicate = controller.event("capture_failed", "first")
            require(duplicate["error"]["code"] == "duplicate_request_id", duplicate)
            stop.touch()
            ended = controller.event("session_ended")
            require(ended["game_running"] == (not close) and ended["reason"] == "stopped", ended)
            controller.finish()
            return Path(output[-1]["capture_path"])
        except Exception as error:
            logs = []
            for name in ("game.log", "layer.log"):
                log = session / name
                if log.is_file():
                    with log.open("rb") as stream:
                        stream.seek(max(0, log.stat().st_size - 8192))
                        logs.append(f"{name}\n{stream.read(8192).decode('utf-8', errors='replace')}")
            raise ValueError(f"{error}\n" + "\n".join(logs)) from error
        finally:
            controller.cleanup(stop)
            if api == "vulkan" and launcher_pid and not close:
                run(["taskkill", "/f", "/t", "/pid", str(launcher_pid)], cwd=scratch, env=environment)

    game = scratch / "game control"
    game.mkdir()
    try:
        trace = captures("opengl", fixture, fixture.parent, ["--arg", game], "OpenGL session")
        initial_ticks = (game / "ticks").stat().st_size
        deadline = time.monotonic() + 8
        while (game / "ticks").stat().st_size == initial_ticks and time.monotonic() < deadline:
            time.sleep(0.04)
        require((game / "ticks").stat().st_size > initial_ticks, "OpenGL app stopped presenting after its controller ended")
    finally:
        (game / "exit").touch()

    require("recorded calls across 3 frames" in open_in_gui(trace), "GUI did not use the adjacent OpenGL frame-window manifest")
    capture_info = invoke("info", "--capture", trace)
    require(capture_info["frame_count"] == 3 and capture_info["header"]["replay"]["warmup_frames"] > 0, capture_info)
    for selector in (("--frame", "1"), ("--execution", "1")):
        replay = invoke("replay", "opengl", "--capture", trace, *selector)
        require(replay["image_aspect"] == "color" and Path(replay["image"]).is_file(), replay)
        run([fixture, "--check-pixel", replay["image"]], cwd=scratch, env=environment)

    close_game = scratch / "close control"
    close_game.mkdir()
    try:
        captures("opengl", fixture, fixture.parent, ["--arg", close_game], "close", close=True)
    finally:
        (close_game / "exit").touch()

    if vulkan_exe:
        trace = captures("vulkan", vulkan_exe, vulkan_cwd, [], "vulkan")
        info = invoke("info", "--capture", trace)
        require(info["frame_count"] == 3 and info["draw_executions"] > 0, info)
        result = invoke("replay", "frame", "--capture", trace, "--frame", "1", "--target", "local",
                        "--out", scratch / "vulkan-frame")
        require(Path(result["image_png"]).is_file(), result)
    print("Desktop session verification passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("cli", "gui", "gfxr", "fixture"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--tools", type=Path)
    parser.add_argument("--vulkan-exe", type=Path)
    parser.add_argument("--vulkan-cwd", type=Path)
    args = parser.parse_args()
    if bool(args.vulkan_exe) != bool(args.vulkan_cwd):
        parser.error("--vulkan-exe and --vulkan-cwd must be supplied together")
    if args.tools:
        args.tools = args.tools.resolve()
    with tempfile.TemporaryDirectory(prefix="gfx-desktop-") as scratch:
        scratch = Path(scratch)
        if args.tools:
            settings = scratch / "settings"
            settings.mkdir()
            (settings / "gfxrecon_tools.json").write_bytes(args.tools.read_bytes())
        verify(args.cli.resolve(), args.gui.resolve(), args.gfxr.resolve(), args.fixture.resolve(), scratch,
               tools=args.tools, vulkan_exe=args.vulkan_exe.resolve() if args.vulkan_exe else None,
               vulkan_cwd=args.vulkan_cwd.resolve() if args.vulkan_cwd else None)


if __name__ == "__main__":
    main()
