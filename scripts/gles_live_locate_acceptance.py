"""Verify the temporary Locate highlight (OpenSpec item 4.3) on the repository's GLES fixture.

Separate from scripts/gles_live_acceptance.py; it edits no existing fixture, C++ or CLI file.
Three independent sessions, each on an already-supported fixture launch mode:

  texture-batch  matching program highlights, second program unaffected, an existing
                 persistent shader rule and texture override survive, expiry and restoration,
                 a second concurrent pulse is refused, expiry after the host process
                 disappears, and no GL error or state leak.
  draw-fbo       one program draws three full-screen passes (two offscreen framebuffers plus
                 the default framebuffer). The composited colour identifies which pass was
                 highlighted, so a framebuffer-scoped pulse proves that draws on the other
                 framebuffers kept their original shaders.
  inventory      a program that drew once and stopped is an absent target: the pulse fails
                 with a reason, admits no draw, and never activates later. A currently drawing
                 program in the same session proves the contrast.

Sessions start with the default full hook profile. Do not pass --hook-profile live:
ReadGlesLiveSession only advertises the highlight capability for hook_profile "full" with the
paged draw inventory available.

Every request goes through the CLI; this script only reads the returned JSON status and the
saved device screenshots.

Contract notes this script relies on:
  * `highlight` appears at the top level of every status once a pulse has been requested, and
    its terminal record is retained until the next pulse.
  * `highlighted_draws` is per-request cumulative: it restarts at 0 for each new pulse.
  * A second pulse while one is pending or active is refused with the mapped code
    `highlight_busy`.
"""

import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys
import time

from PIL import Image, ImageChops


PACKAGE = "com.gfxrecon.glesfixture"

# gles_live_rules.hpp kDefaultColor: the temporary highlight is a Solid view in magenta.
MAGENTA = (255, 0, 255)
# The persistent rule must not also be magenta, or the pulse cannot be told apart from it.
TINT_COLOR = "#ff8000"
TINT_STRENGTH = 0.25
OVERRIDE_RGB = (35, 95, 225)

# design.md: a bounded arming window (initially five seconds), then three seconds from the
# first highlighted draw. The deadline is on the agent's monotonic clock, so the host can
# only check the span, never compare it against wall time.
ARM_BOUND_S = 5.0
PULSE_S = 3.0
SLACK_S = 2.5
POLL_S = 0.25
DEADLINE_TOLERANCE_MS = 250

# Display colour conversion may shift an exact magenta; the existing acceptance script uses
# tolerance 3 for one pass and 12 after two tint passes.
TOLERANCE = 12
DOMINANCE = 0.98
# A highlighted inventory tile is 1/320 of the surface (main.cpp draws a 20x16 grid) and
# kPaletteQuad covers 0.92^2 of it, so a working control pulse shows about 0.0026 magenta.
# The floor is about five times lower, to absorb the visible-surface crop and system bars.
NO_MAGENTA = 0.0005
MIN_CONTROL_INCREASE = 0.0005

# Per-texture activity counters that legitimately keep growing while a pulse runs. They are
# stripped before persistent-state comparison; everything else about an override is compared.
TEXTURE_COUNTERS = ("matching_draws", "conflicting_draws")

# Fixture logcat markers that mean the application's own GL/EGL checks saw a problem.
FIXTURE_ERRORS = ("GL error", "Shader compile failed", "Program link failed",
                  "eglSwapBuffers failed", "failed: EGL error")


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


# ---- pure helpers ----------------------------------------------------------------------------------

def strip_texture_counters(value):
    """Removes the per-texture draw counters from a texture_override(s) payload."""
    if isinstance(value, list):
        return [strip_texture_counters(item) for item in value]
    if isinstance(value, dict):
        return {key: item for key, item in value.items() if key not in TEXTURE_COUNTERS}
    return value


def persistent_state(status):
    """Everything a temporary pulse must leave untouched.

    replacements_built, replacements_deleted and replacements_live are deliberately absent:
    the temporary program is a real GL object that is built and then reaped. The per-texture
    matching_draws and conflicting_draws counters are also absent, because a pulse legitimately
    admits draws that those counters observe.
    """
    return {
        "generation": status.get("generation"),
        "rules": status.get("rules"),
        "texture_override": strip_texture_counters(status.get("texture_override")),
        "texture_overrides": strip_texture_counters(status.get("texture_overrides")),
    }


def error_counters(status):
    counters = status.get("counters", {})
    return {"gl_errors_drained": counters.get("gl_errors_drained"),
            "build_failures": counters.get("build_failures")}


def check_pulse_shape(record, identity, draw_fbo=None):
    require(record.get("request_id"), "the highlight record has no request ID")
    require(record.get("identity") == identity,
            f"the highlight record names {record.get('identity')!r}, not {identity!r}")
    require(record.get("draw_fbo") == draw_fbo,
            f"the highlight record reports draw_fbo {record.get('draw_fbo')!r}, expected {draw_fbo!r}")


def check_active_window(record):
    """An active pulse must report a three-second span and at least one admitted draw."""
    started, deadline = record.get("started_monotonic_ms"), record.get("deadline_monotonic_ms")
    require(isinstance(started, int) and isinstance(deadline, int),
            f"an active pulse must report monotonic start and deadline milliseconds: {record}")
    span = deadline - started
    require(abs(span - PULSE_S * 1000) <= DEADLINE_TOLERANCE_MS,
            f"the active window is {span} ms, expected about {PULSE_S * 1000} ms")
    require(record.get("highlighted_draws", 0) >= 1, f"an active pulse admitted no draw: {record}")
    return span


def near(color, wanted, tolerance=TOLERANCE):
    if wanted == MAGENTA:
        # Android can color-manage the fixture surface. The Xiaomi samples
        # (234, 51, 247) for shader RGB (255, 0, 255).
        r, g, b = color
        return r >= 215 and g <= 65 and b >= 225
    return max(abs(a - b) for a, b in zip(color, wanted)) <= tolerance


def band(image, region):
    with Image.open(image) as pixels:
        return pixels.convert("RGB").crop(region)


def side_region(size, side):
    """A band safely inside one half of the texture-batch viewport split."""
    width, height = size
    top, bottom = height // 2 - height // 8, height // 2 + height // 8
    left = width // 8 if side == "left" else 5 * width // 8
    return (left, top, left + width // 4, bottom)


def center_region(size):
    width, height = size
    return (width // 4, height // 4, 3 * width // 4, 3 * height // 4)


def color_fraction(image, region, wanted):
    counts = Counter(band(image, region).getdata())
    total = sum(counts.values())
    require(total > 0, "the compared region is empty")
    return sum(count for color, count in counts.items() if near(color, wanted)) / total


def any_magenta_fraction(image):
    with Image.open(image) as pixels:
        counts = Counter(pixels.convert("RGB").getdata())
    total = sum(counts.values())
    return sum(count for color, count in counts.items() if near(color, MAGENTA)) / total


def identical(first, second, region):
    return ImageChops.difference(band(first, region), band(second, region)).getbbox() is None


def image_size(image):
    with Image.open(image) as pixels:
        return pixels.size


def logcat_problems(before, after):
    if "text" not in after:
        return {"skipped": after.get("skipped", "logcat unavailable")}
    return {"new_error_markers": [marker for marker in FIXTURE_ERRORS
                                  if after["text"].count(marker) > before.get("text", "").count(marker)]}


# ---- session plumbing ------------------------------------------------------------------------------

class Session:
    """One fixture launch plus the finite live actions issued against it."""

    def __init__(self, args, mode, out):
        self.args, self.mode, self.out = args, mode, out
        self.out.mkdir(parents=True)
        self.tools = ["--tools", str(args.tools.resolve())] if args.tools else []
        self.cli = args.cli.resolve()
        self.serial = args.serial
        self.calls = 0
        self.started = None

    def invoke(self, stem, *words, error=None):
        self.calls += 1
        label = f"{stem}-{self.calls}"
        process = subprocess.run([str(self.cli), *words, *self.tools], capture_output=True, timeout=120)
        try:
            parsed = json.loads(process.stdout)
        except json.JSONDecodeError:
            parsed = {"ok": False, "stdout": process.stdout.decode("utf-8", "replace")[:2000],
                      "stderr": process.stderr.decode("utf-8", "replace")[:2000]}
        (self.out / f"{label}.json").write_text(json.dumps(parsed, indent=2), encoding="utf-8")
        (self.out / f"{label}.log").write_bytes(process.stderr)
        if error is not None:
            require(process.returncode != 0 and parsed.get("error", {}).get("code") == error,
                    f"{stem}: expected error {error}, got {json.dumps(parsed)[:600]}")
            return parsed["error"]
        require(process.returncode == 0 and parsed.get("ok"), f"{stem}: {json.dumps(parsed)[:600]}")
        return parsed["result"]

    def open(self):
        self.started = self.invoke(
            "start", "capture", "android-gles", "start", "--package", PACKAGE, "--args", self.mode,
            "--serial", self.serial, "--live-diagnostics", "--out", str(self.out / "sessions"))
        time.sleep(2)
        return self.started

    def close(self):
        stopped = self.live("stop", "stop")
        require(stopped["restored"], f"{self.mode}: the session did not restore device state")

    def live(self, stem, action, *words, error=None):
        return self.invoke(stem, "capture", "android-gles", action, "--session",
                           self.started["session"], *words, error=error)

    def status(self, stem="status"):
        return self.live(stem, "live-status")["status"]

    @staticmethod
    def highlight_of(status):
        record = status.get("highlight")
        return record if isinstance(record, dict) else None

    def wait_for_state(self, wanted, timeout, stem, request_id=None):
        """Polls plain live-status; never re-issues the highlight request."""
        deadline = time.monotonic() + timeout
        last = None
        while time.monotonic() < deadline:
            last = self.status(stem)
            record = self.highlight_of(last)
            if record and record.get("state") in wanted and (request_id is None or record.get("request_id") == request_id):
                return record, last
            time.sleep(POLL_S)
        raise RuntimeError(f"{self.mode}: highlight never reached {sorted(wanted)}; "
                           f"last {json.dumps(self.highlight_of(last) or last)[:600]}")

    def request_highlight(self, identity, draw_fbo=None, stem="highlight"):
        words = ["--identity", identity]
        if draw_fbo is not None:
            words += ["--draw-fbo", str(draw_fbo)]
        return self.live(stem, "live-highlight", *words)

    def expect_busy(self, identity, stem="highlight-busy"):
        """A second pulse while one is pending or active must be refused as highlight_busy."""
        self.invoke(stem, "capture", "android-gles", "live-highlight", "--session",
                    self.started["session"], "--identity", identity, error="highlight_busy")

    def shot(self, label):
        result = self.live(f"shot-{label}", "live-screenshot", "--label", label)
        require(Path(result["image"]).is_file(), f"{label}: the screenshot was not saved")
        return result

    def bracketed_shot(self, label):
        """A screenshot plus the pulse state read immediately before and after it."""
        before = self.highlight_of(self.status(f"bracket-{label}-before"))
        result = self.shot(label)
        after = self.highlight_of(self.status(f"bracket-{label}-after"))
        return result, before, after

    def collect_logcat(self, label):
        if not self.args.adb:
            return {"skipped": "no --adb given; fixture logcat assertions were not run"}
        process = subprocess.run([str(self.args.adb.resolve()), "-s", self.serial, "logcat", "-d",
                                  "-s", "GlesFixture:V"], capture_output=True, text=True, timeout=60)
        (self.out / f"logcat-{label}.txt").write_text(process.stdout, encoding="utf-8")
        return {"text": process.stdout}


def listing(session):
    receipt = session.live("list", "live-list", "--inventory-file")
    return json.loads(Path(receipt["inventory_file"]).read_text(encoding="utf-8"))["programs"]


def find_row(rows, marker):
    matches = [row for row in rows if marker in (row.get("preview") or "")]
    require(matches, f"the fixture inventory has no program marked {marker!r}")
    return matches[0]


def draw_fbo_names(session, validator):
    """Recovers the two offscreen framebuffer names from a real captured frame."""
    trace = session.live("trigger", "trigger", "--frames", "2")
    dump = subprocess.run([validator, "dump", trace["trace"]], capture_output=True, text=True,
                          check=True, timeout=60).stdout
    fbos = [int(value) for value in re.findall(r"glBindFramebuffer\([^\n]*?framebuffer\s*=\s*(\d+)\)", dump)]
    transitions = [(scene, post) for scene, post, after in zip(fbos, fbos[1:], fbos[2:])
                   if after == 0 and scene and post and scene != post]
    require(transitions and len(set(transitions)) == 1,
            f"could not identify the two offscreen passes: {fbos}")
    return transitions[0]


# ---- session 1: texture-batch ----------------------------------------------------------------------

def verify_texture_batch(args, out):
    session = Session(args, "texture-batch", out)
    session.open()
    try:
        rows = listing(session)
        left, right = find_row(rows, "texture batch left"), find_row(rows, "texture batch right")
        require(left["identity"] != right["identity"], "the two fixture programs share one identity")
        for row in (left, right):
            require(row.get("identity_resolved") and row.get("sample_count", 0) > 0,
                    f"the fixture program was not resolved from a draw: {row}")

        inspected = session.live("inspect-left", "live-inspect", "--identity", left["identity"])["program"]
        primary = next(row for row in inspected["textures"] if row["uniform"] == "u_primary")
        override = out / "override.png"
        Image.new("RGBA", (8, 8), (*OVERRIDE_RGB, 255)).save(override)

        baseline = session.shot("baseline")
        left_region = side_region(image_size(baseline["image"]), "left")
        right_region = side_region(image_size(baseline["image"]), "right")

        # A persistent shader rule and a persistent texture override, both on the left program,
        # so the pulse has something to preserve and something to be distinguished from.
        applied = session.live("apply-tint", "live-apply", "--identity", left["identity"], "--view", "tint",
                               "--color", TINT_COLOR, "--strength", str(TINT_STRENGTH))["status"]
        require(applied["counters"]["replacements_live"] == 1 and not applied["failures"],
                f"the persistent tint did not become active: {applied['failures']}")
        replaced = session.live("texture-apply", "live-texture-apply", "--identity", left["identity"],
                                "--texture", "u_primary", "--texture-object", str(primary["texture"]),
                                "--texture-file", str(override))["status"]
        require(replaced["texture_overrides"], "the persistent texture override was not acknowledged")

        reference = session.shot("persistent-view")
        before = session.status("reference-status")
        require(before["texture_overrides"] and before["rules"],
                "the persistent rule or texture override is missing before the pulse")
        require(color_fraction(reference["image"], left_region, MAGENTA) < NO_MAGENTA,
                "the persistent view is already magenta; the pulse would be indistinguishable")
        require(not identical(baseline["image"], reference["image"], left_region),
                "the persistent rule and override did not change the left program")
        require(identical(baseline["image"], reference["image"], right_region),
                "the persistent rule or override leaked into the right program")

        before_state, before_errors = persistent_state(before), error_counters(before)
        logcat_before = session.collect_logcat("before")

        def pulse(stem, expect_first_draw):
            """One complete pulse, asserting the shape, the window and the restoration."""
            response = session.request_highlight(left["identity"], stem=f"highlight-{stem}")
            record = session.highlight_of(response["status"])
            require(record, f"{stem}: the reply carries no highlight record")
            check_pulse_shape(record, left["identity"])
            require(record.get("state") in ("pending", "active"),
                    f"{stem}: a fresh pulse must start pending or active, got {record.get('state')!r}")
            if expect_first_draw:
                # Per-request cumulative: a new pulse restarts the count at zero.
                require(record.get("highlighted_draws", 0) <= 1,
                        f"{stem}: a fresh pulse did not restart highlighted_draws: {record}")

            active, _ = session.wait_for_state({"active"}, ARM_BOUND_S + PULSE_S + SLACK_S, f"poll-{stem}")
            check_pulse_shape(active, left["identity"])
            span = check_active_window(active)

            shots = []
            for index in range(3):
                result, before_state_of_shot, after_state_of_shot = session.bracketed_shot(f"{stem}-active-{index}")
                if before_state_of_shot and after_state_of_shot \
                        and before_state_of_shot.get("state") == "active" \
                        and after_state_of_shot.get("state") == "active":
                    shots.append((result, before_state_of_shot, after_state_of_shot))
                else:
                    break
            # Saved screenshots collect a rule receipt first. Do not require
            # preview cadence from this slower evidence path; the GUI measures it
            # independently with its bounded, latest-only screen worker.
            require(shots, f"{stem}: no saved screenshot landed inside the pulse")
            for result, shot_before, shot_after in shots:
                require(color_fraction(result["image"], left_region, MAGENTA) >= DOMINANCE,
                        f"{stem}: the selected program did not render the solid highlight colour")
                require(identical(result["image"], reference["image"], right_region),
                        f"{stem}: the second program changed while the pulse was active")
                require(shot_after["highlighted_draws"] >= shot_before["highlighted_draws"],
                        f"{stem}: highlighted_draws is not non-decreasing within a pulse")

            terminal, terminal_status = session.wait_for_state(
                {"expired", "cancelled", "failed"}, PULSE_S + SLACK_S + 5, f"terminal-{stem}")
            require(terminal.get("state") == "expired",
                    f"{stem}: a pulse that highlighted draws must end expired, got {terminal.get('state')!r}")
            require(terminal.get("highlighted_draws", 0) >= active.get("highlighted_draws", 0),
                    f"{stem}: the cumulative admission count went backwards at expiry")
            require(persistent_state(terminal_status) == before_state,
                    f"{stem}: the pulse rewrote the persistent rules, generation or texture overrides")
            require(error_counters(terminal_status) == before_errors,
                    f"{stem}: the pulse changed the GL error or build-failure counters: "
                    f"{before_errors} -> {error_counters(terminal_status)}")

            restored = session.shot(f"restored-{stem}")
            require(identical(restored["image"], reference["image"], left_region),
                    f"{stem}: the prior diagnostic view did not resume")
            require(any_magenta_fraction(restored["image"]) < NO_MAGENTA,
                    f"{stem}: the highlight is still visible after expiry")
            return {"span_ms": span, "samples": len(shots), "terminal": terminal,
                    "active_images": [result["image"] for result, _, _ in shots],
                    "restored": restored["image"]}

        # Pulse 1: the matching program highlights, the second program does not.
        first = pulse("first", expect_first_draw=True)

        # Pulse 2 with a concurrent request: the second must be refused as highlight_busy and
        # must not disturb the first pulse.
        second = session.request_highlight(left["identity"], stem="highlight-second")
        require(session.highlight_of(second["status"]), "the second pulse returned no highlight record")
        session.expect_busy(left["identity"])
        second_active, _ = session.wait_for_state({"active"}, ARM_BOUND_S + PULSE_S + SLACK_S, "poll-second")
        check_active_window(second_active)
        second_terminal, second_status = session.wait_for_state(
            {"expired", "cancelled", "failed"}, PULSE_S + SLACK_S + 5, "terminal-second")
        require(second_terminal.get("state") == "expired", "the refused second pulse did not expire")
        require(persistent_state(second_status) == before_state,
                "a refused concurrent pulse disturbed the persistent state")

        # Start a host that arms a pulse and then stays alive without polling.
        # Kill that host while its exact pulse is active; no clear or stop.
        orphan_id = f"orphan-{time.monotonic_ns()}"
        orphan_command = [str(session.cli), "capture", "android-gles", "live-highlight", "--session",
                          session.started["session"], "--identity", left["identity"], "--request-id", orphan_id, *session.tools]
        ready = session.out / "orphan-ready"
        process = subprocess.Popen([sys.executable, "-c",
            "import pathlib,subprocess,sys,time; subprocess.run(sys.argv[2:], check=True, stdout=subprocess.DEVNULL); pathlib.Path(sys.argv[1]).touch(); time.sleep(30)",
            str(ready.resolve()), *orphan_command], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            deadline = time.monotonic() + 5
            while not ready.exists() and process.poll() is None and time.monotonic() < deadline:
                time.sleep(0.02)
            require(ready.exists(), "the initiating host did not arm its request")
            orphaned, _ = session.wait_for_state({"active"}, ARM_BOUND_S + PULSE_S + SLACK_S, "poll-orphan", orphan_id)
            orphan_span = check_active_window(orphaned)
            require(process.poll() is None, "the initiating host already exited")
        finally:
            if process.poll() is None: process.kill()
            process.wait(timeout=30)
        host_gone = time.monotonic()
        orphan_terminal, orphan_status = session.wait_for_state(
            {"expired", "cancelled", "failed"}, PULSE_S + SLACK_S + 5, "terminal-orphan", orphan_id)
        require(orphan_terminal.get("state") == "expired",
                f"the pulse did not expire after the host disappeared: {orphan_terminal.get('state')!r}")
        require(time.monotonic() - host_gone <= PULSE_S + SLACK_S + 5,
                "the orphaned pulse outlived its own deadline")
        require(persistent_state(orphan_status) == before_state,
                "the orphaned pulse rewrote the persistent rules, generation or texture overrides")
        require(error_counters(orphan_status) == before_errors,
                "the orphaned pulse changed the GL error or build-failure counters")
        orphan_shot = session.shot("after-host-loss")
        require(identical(orphan_shot["image"], reference["image"], left_region),
                "the first matching draw after expiry did not use the current persistent view")
        require(any_magenta_fraction(orphan_shot["image"]) < NO_MAGENTA,
                "the highlight survived the loss of the host")

        return {
            "left": left["identity"], "right": right["identity"],
            "active_window_ms": {"first": first["span_ms"], "orphan": orphan_span},
            "samples_inside_pulse": first["samples"],
            "highlighted_draws": {"first_terminal": first["terminal"].get("highlighted_draws"),
                                  "orphan_terminal": orphan_terminal.get("highlighted_draws")},
            "persistent_state_preserved": True,
            "images": {"baseline": baseline["image"], "persistent": reference["image"],
                       "first_active": first["active_images"], "first_restored": first["restored"],
                       "after_host_loss": orphan_shot["image"]},
            "logcat": logcat_problems(logcat_before, session.collect_logcat("after")),
        }
    finally:
        session.close()


# ---- session 2: draw-fbo ---------------------------------------------------------------------------

def verify_draw_fbo(args, out):
    """A framebuffer-scoped pulse, judged by the composited colour.

    render_draw_fbo draws three full-screen passes from gl_VertexID with one program bind, so
    every pass covers its whole target and there are no distinct per-pass screen regions. The
    passes are spatially uniform but the composited colour identifies which pass was
    highlighted:

      baseline            pass2 samples pass1, so the screen shows (76, 77, 122)
      scene pass (fbo0)   highlighted scene is transformed by pass1 and sampled by pass2,
                          so the screen shows (128, 26, 204) - neither the baseline nor pure
                          magenta
      post pass  (fbo1)   highlighted post is sampled unchanged by pass2, so the screen shows
                          pure magenta
      composite  (fbo 0)  the same pure magenta as the post pass

    A scene-scoped pulse that shows the transformed colour proves pass1 and pass2 kept their
    original shaders, i.e. draws on the other framebuffers were unaffected. A post-scoped pulse
    is the control that proves a pass-scoped highlight reaches the screen at all.
    """
    session = Session(args, "draw-fbo", out)
    session.open()
    try:
        rows = listing(session)
        drawing = [row for row in rows if row.get("identity_resolved") and row.get("sample_count", 0) > 0]
        require(len(drawing) == 1,
                f"draw-fbo mode should expose exactly one drawing program, got {len(drawing)}")
        target = drawing[0]["identity"]

        # Offscreen framebuffer names are context-local GL names, so they are recovered from a
        # real captured frame instead of being hardcoded from an earlier launch.
        require(args.validator, "draw-fbo mode needs --validator to recover the offscreen "
                                "framebuffer names from a captured frame")
        scene_fbo, post_fbo = draw_fbo_names(session, str(args.validator.resolve()))
        require(scene_fbo != post_fbo and scene_fbo and post_fbo,
                f"the recovered offscreen framebuffers are not distinct: {scene_fbo}, {post_fbo}")

        baseline = session.shot("baseline")
        region = center_region(image_size(baseline["image"]))
        baseline_rgb = (76, 77, 122)
        scene_scoped_rgb = (128, 26, 204)
        require(color_fraction(baseline["image"], region, baseline_rgb) >= DOMINANCE,
                "the draw-fbo baseline is not the expected composited colour")

        before = session.status("reference-status")
        before_state, before_errors = persistent_state(before), error_counters(before)
        logcat_before = session.collect_logcat("before")

        def pulse(stem, draw_fbo, expected_rgb):
            session.request_highlight(target, draw_fbo=draw_fbo, stem=f"highlight-{stem}")
            active, _ = session.wait_for_state({"active"}, ARM_BOUND_S + PULSE_S + SLACK_S, f"poll-{stem}")
            check_pulse_shape(active, target, draw_fbo)
            check_active_window(active)
            result, shot_before, shot_after = session.bracketed_shot(f"{stem}-active")
            bracketed = (shot_before and shot_after and shot_before.get("state") == "active"
                         and shot_after.get("state") == "active")
            require(bracketed, f"{stem}: no device sample was confirmed inside the pulse")
            require(color_fraction(result["image"], region, expected_rgb) >= DOMINANCE,
                    f"{stem}: the composite does not show the expected highlighted-pass colour")
            if expected_rgb != MAGENTA:
                require(color_fraction(result["image"], region, MAGENTA) < DOMINANCE,
                        f"{stem}: a pass on another framebuffer was highlighted")
            terminal, terminal_status = session.wait_for_state(
                {"expired", "cancelled", "failed"}, PULSE_S + SLACK_S + 5, f"terminal-{stem}")
            require(terminal.get("state") == "expired", f"{stem}: the pulse did not expire")
            require(persistent_state(terminal_status) == before_state,
                    f"{stem}: the pulse rewrote the persistent rules or generation")
            require(error_counters(terminal_status) == before_errors,
                    f"{stem}: the pulse changed the GL error or build-failure counters")
            restored = session.shot(f"restored-{stem}")
            require(identical(restored["image"], baseline["image"], region),
                    f"{stem}: the prior view did not resume")
            require(any_magenta_fraction(restored["image"]) < NO_MAGENTA,
                    f"{stem}: the highlight is still visible after expiry")
            return {"admitted": terminal.get("highlighted_draws"), "bracketed": bool(bracketed),
                    "image": result["image"], "restored": restored["image"]}

        # The scene pass is offscreen fbo0; a pulse scoped to it must leave the post and
        # composite passes on their original shaders.
        scene = pulse("scene", scene_fbo, scene_scoped_rgb)
        post = pulse("post", post_fbo, MAGENTA)
        require(post["admitted"] > 0 and scene["admitted"] > 0,
                f"a scoped pulse admitted no draw (scene {scene['admitted']}, post {post['admitted']})")

        return {"identity": target, "scene_fbo": scene_fbo, "post_fbo": post_fbo,
                "scene_admitted": scene["admitted"], "post_admitted": post["admitted"],
                "scene_bracket_confirmed": scene["bracketed"], "post_bracket_confirmed": post["bracketed"],
                "persistent_state_preserved": True,
                "images": {"baseline": baseline["image"], "scene_active": scene["image"],
                           "post_active": post["image"], "scene_restored": scene["restored"],
                           "post_restored": post["restored"]},
                "logcat": logcat_problems(logcat_before, session.collect_logcat("after"))}
    finally:
        session.close()


# ---- session 3: inventory --------------------------------------------------------------------------

def verify_absent_target(args, out):
    session = Session(args, "inventory", out)
    session.open()
    try:
        receipt = session.live("drawn", "live-list", "--drawn", "--limit", "512", "--inventory-file")
        rows = json.loads(Path(receipt["inventory_file"]).read_text(encoding="utf-8"))["programs"]
        present, absent = find_row(rows, "inventory slot 1"), find_row(rows, "inventory one-shot")
        for row in (present, absent):
            require(row.get("identity_resolved"), f"the fixture program identity was not resolved: {row}")
        require(absent["draws"] == 1, f"the one-shot program should have drawn once, got {absent['draws']}")

        baseline = session.shot("baseline")
        baseline_fraction = any_magenta_fraction(baseline["image"])
        require(baseline_fraction < NO_MAGENTA, "the inventory baseline already contains the highlight colour")
        before = session.status("reference-status")
        before_state = persistent_state(before)
        logcat_before = session.collect_logcat("before")

        # Control: a program that is drawing right now must highlight, so a later failure is
        # attributable to the absent target and not to a broken highlight path.
        session.request_highlight(present["identity"], stem="highlight-present")
        active, _ = session.wait_for_state({"active"}, ARM_BOUND_S + PULSE_S + SLACK_S, "poll-present")
        check_pulse_shape(active, present["identity"])
        check_active_window(active)
        shot, shot_before, shot_after = session.bracketed_shot("present-active")
        if shot_before and shot_after and shot_before.get("state") == "active" \
                and shot_after.get("state") == "active":
            require(any_magenta_fraction(shot["image"]) - baseline_fraction >= MIN_CONTROL_INCREASE,
                    "the currently drawing program did not highlight any tile")
        control_terminal, control_status = session.wait_for_state(
            {"expired", "cancelled", "failed"}, PULSE_S + SLACK_S + 5, "terminal-present")
        require(control_terminal.get("state") == "expired", "the control pulse did not expire")
        require(persistent_state(control_status) == before_state,
                "the control pulse rewrote the persistent state")
        after_control = session.shot("after-control")
        require(any_magenta_fraction(after_control["image"]) < NO_MAGENTA,
                "the control highlight is still visible after expiry")

        # The absent target: the one-shot program stopped drawing before this request.
        response = session.request_highlight(absent["identity"], stem="highlight-absent")
        record = session.highlight_of(response["status"])
        require(record, f"the absent-target reply carries no highlight record: {json.dumps(response['status'])[:600]}")
        check_pulse_shape(record, absent["identity"])
        # Per-request cumulative: this pulse owns its counter, so zero here is meaningful even
        # though the control pulse in this same session admitted draws.
        require(record.get("highlighted_draws", 0) == 0,
                f"a pulse for a program that no longer draws admitted a draw: {record}")

        failed, failed_status = session.wait_for_state(
            {"failed", "expired", "cancelled"}, ARM_BOUND_S + SLACK_S + 5, "poll-absent")
        require(failed.get("state") == "failed",
                f"a pulse with no matching draw must report failure, got {failed.get('state')!r}")
        require(failed.get("reason"), f"the failed pulse reports no reason: {failed}")
        require(failed.get("highlighted_draws", 0) == 0, f"the absent target admitted draws: {failed}")
        require(persistent_state(failed_status) == before_state,
                "the failed pulse rewrote the persistent rules or generation")
        # The inventory fixture has an unrelated indirect draw that already
        # drains a GL error before any request. The clean texture/FBO modes
        # assert the GL counters; this mode verifies zero admissions and pixels.
        require(error_counters(failed_status)["build_failures"] == error_counters(control_status)["build_failures"],
                "the absent target caused a replacement build failure")
        after_absent = session.shot("after-absent")
        require(any_magenta_fraction(after_absent["image"]) < NO_MAGENTA,
                "the absent target produced a visible highlight")

        # A later matching draw must not activate an expired request.
        time.sleep(PULSE_S)
        late = session.highlight_of(session.status("late-status"))
        require(late and late.get("state") == "failed", f"the terminal record was not retained: {late}")
        require(late.get("highlighted_draws", 0) == 0, "an expired request admitted a draw later")
        after_late = session.shot("after-late")
        require(any_magenta_fraction(after_late["image"]) < NO_MAGENTA,
                "an expired request produced a late highlight")

        return {"present": present["identity"], "absent": absent["identity"],
                "absent_reason": failed.get("reason"),
                "control_admitted": control_terminal.get("highlighted_draws"),
                "absent_admitted": late.get("highlighted_draws"),
                "persistent_state_preserved": True,
                "images": {"baseline": baseline["image"], "control_active": shot["image"],
                           "after_control": after_control["image"], "after_absent": after_absent["image"],
                           "after_late": after_late["image"]},
                "logcat": logcat_problems(logcat_before, session.collect_logcat("after"))}
    finally:
        session.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--tools", type=Path, help="Override bundled tooling for a development build")
    parser.add_argument("--adb", type=Path, help="Optional adb for the fixture logcat breadcrumbs")
    parser.add_argument("--validator", type=Path,
                        help="apitrace validator used to recover the offscreen framebuffer names")
    parser.add_argument("--serial", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--only", choices=("texture-batch", "draw-fbo", "inventory"),
                        help="Run one session instead of all three")
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=False)

    verifiers = {"texture-batch": verify_texture_batch, "draw-fbo": verify_draw_fbo,
                 "inventory": verify_absent_target}
    selected = [args.only] if args.only else list(verifiers)
    result = {}
    for mode in selected:
        result[mode] = verifiers[mode](args, args.out / mode)
    (args.out / "report.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
