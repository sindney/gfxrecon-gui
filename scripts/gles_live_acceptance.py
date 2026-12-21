"""Exercise live diagnostics and live triangle density with the repository's GLES fixture."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import time

from PIL import Image, ImageChops

from gles_projected_triangle_density import measure_positions, project_triangle


PACKAGE = "com.gfxrecon.glesfixture"
VIEWS = {"solid", "tint", "uv", "uv_density", "program_id"}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def fixture_run(args, mode, out):
    out.mkdir()
    tools = ["--tools", str(args.tools.resolve())] if args.tools else []

    def invoke(label, *words, error=None):
        process = subprocess.run([str(args.cli.resolve()), *words, *tools], capture_output=True, timeout=120)
        (out / f"{label}.json").write_bytes(process.stdout)
        (out / f"{label}.log").write_bytes(process.stderr)
        result = json.loads(process.stdout)
        if error is not None:
            require(process.returncode != 0 and result.get("error", {}).get("code") == error, str(result))
            return result["error"]
        require(process.returncode == 0 and result.get("ok"), str(result))
        return result["result"]

    doctor = invoke("doctor", "doctor", "gles", "--operation", "live_triangle_density")
    require(set(doctor["live_shader_diagnostics"]["views"]) == VIEWS, "Unexpected live view set")
    start = invoke("start", "capture", "android-gles", "start", "--package", PACKAGE,
                   "--args", mode, "--serial", args.serial, "--live-diagnostics", "--out", str(out / "sessions"))

    def live(label, action, *words, error=None):
        return invoke(label, "capture", "android-gles", action, "--session", start["session"], *words, error=error)

    try:
        time.sleep(2)
        inventory = live("list", "live-list", "--inventory-file")
        rows = json.loads(Path(inventory["inventory_file"]).read_text(encoding="utf-8"))["programs"]
        require("programs" not in inventory["status"] and inventory["program_count"] == len(rows), "Inventory receipt mismatch")
        require(inventory["status"]["counters"]["replacements_built"] == 0, "Discovery built a replacement")
        target = next(row["identity"] for row in rows if row["preview"] and row["sample_count"] > 0)
        before = live("before", "live-screenshot", "--label", "before")
        density = live("density", "live-density", "--identity", target)["density"]
        expected_function = "glDrawElements" if mode.endswith("indexed") else "glDrawArrays"
        require(density["function"] == expected_function, "Sample did not capture the intended live draw")
        report = json.loads(Path(density["record"]).read_text(encoding="utf-8"))
        data = Path(density["positions"]).read_bytes()
        positions = list(struct.iter_unpack("<4f", data))
        viewport = report["gl_viewport_xywh"]
        _, _, expected_grid, expected = measure_positions(viewport, positions, [len(positions)], 16)
        require(report["tile_counts"] == expected_grid, "Live tile counts disagree with the exact saved-draw reference")
        require(all(report["counts"][key] == expected[key] for key in report["counts"]), "Live totals disagree with the reference")
        require(expected["assembled_triangles"] == 2 and expected["small_projected_triangles"] == 1 and expected["tile_hits"] == 2,
                "Fixture must contain one large triangle and one subpixel triangle spanning two tiles")
        tiny = project_triangle(positions[3:6], *viewport[2:])
        require(all(48 < y < 48.5 for _, y in tiny), "Fixture triangle overlaps a pixel-center row")
        require(Path(density["image"]).is_file(), "Live heatmap is missing")

        if mode == "density":
            for view in ("solid", "tint", "uv", "uv_density", "program_id"):
                color = ["--color-slot", "1"] if view == "program_id" else []
                active = live(f"apply-{view}", "live-apply", "--view", view, "--identity", target, *color)["status"]
                require(active["counters"]["replacements_live"] == 1 and not active["failures"], f"{view} did not replace the fixture shader")
                shot = live(f"shot-{view}", "live-screenshot", "--label", view)
                require(shot["status"]["rules"][0]["view"] == view, "Screenshot shows the wrong rule set")
            live("density-while-active", "live-density", "--identity", target, error="density_unavailable")
            live("clear", "live-clear")

        after = live("after", "live-screenshot", "--label", "after")
        require(not after["status"]["rules"] and after["status"]["counters"]["replacements_live"] == 0,
                "The original fixture program was not restored")
        with Image.open(before["image"]) as first, Image.open(after["image"]) as last:
            require(first.size == last.size, "Fixture display size changed")
            # The fixture renders at the lower left of the surface. Exclude system status indicators.
            region = (0, first.height // 2, first.width // 2, first.height)
            require(ImageChops.difference(first.convert("RGB").crop(region), last.convert("RGB").crop(region)).getbbox() is None,
                    "Fixture image changed after diagnostics")
        return {"function": expected_function, "counts": report["counts"], "image": density["image"], "record": density["record"]}
    finally:
        stopped = live("stop", "stop")
        require(stopped["restored"], "Fixture session did not restore device state")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--tools", type=Path, help="Override bundled tooling for a development build")
    parser.add_argument("--serial", required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=False)
    result = {}
    for mode in ("density", "density-indexed"):
        result[mode] = fixture_run(args, mode, args.out / mode)
    (args.out / "report.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
