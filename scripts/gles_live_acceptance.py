"""Exercise live diagnostics and live triangle density with the repository's GLES fixture."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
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


def verify_palette(live, out, programs):
    rows = []
    for program in programs:
        found = re.search(r"// fixture slot (\d+)", program.get("preview") or "")
        if found and program["sample_count"] > 0:
            rows.append((int(found.group(1)), program["identity"]))
    rows.sort()
    require([slot for slot, _ in rows] == list(range(1, 33)), "The fixture did not draw all 32 programs")
    baseline = live("palette-baseline", "live-screenshot", "--label", "original")
    samples = {"original": baseline["image"]}

    rules_file = out / "palette-rules.json"
    rules = [{"view": "program_id", "identity": identity, "color_slot": slot} for slot, identity in rows]
    rules_file.write_text(json.dumps(rules), encoding="utf-8")
    applied = live("palette-apply", "live-apply", "--rules", str(rules_file))
    shot = live("palette-shot", "live-screenshot", "--label", "palette-32")
    record = json.loads(Path(shot["record"]).read_text(encoding="utf-8"))
    legend = record["rule_set"]
    require([(item["color_slot"], item["identity"]) for item in legend] == rows, "Screenshot legend lost a palette rule")
    colors = [item["diagnostic_rgb"] for item in legend]
    require(len(set(colors)) == 32 and colors[:3] == ["#338ced", "#e76624", "#00a888"], "Palette colors are missing or changed")
    require(applied["status"]["counters"]["replacements_live"] == 32 and not applied["status"]["failures"], "Some palette programs were not replaced")
    require(Path(shot["image"]).is_file(), "The palette screenshot was not saved")
    samples["program_id"] = shot["image"]
    live("palette-clear", "live-clear")

    first = rows[0][1]
    for view, color, strength in (("solid", "#ffb000", None), ("tint", "#ff8000", 0.25)):
        blend = [] if strength is None else ["--strength", str(strength)]
        live(f"color-{view}", "live-apply", "--view", view, "--identity", first, "--color", color, *blend)
        image = live(f"color-{view}-shot", "live-screenshot", "--label", view)
        rule = image["status"]["rules"][0]
        require(rule["diagnostic_rgb"] == color, f"{view} color was not applied")
        require(strength is None or rule["strength"] == strength, "The tint strength did not round-trip")
        samples[view] = image["image"]
    live("color-clear", "live-clear")

    for label, view, options in (("uv", "uv", {}), ("uv_density_fixed", "uv_density", {"scale": 8}), ("uv_density", "uv_density", {})):
        uv_rules = [{"view": view, "identity": identity, **options} for _, identity in rows[:5]]
        rules_file = out / f"{label}-rules.json"
        rules_file.write_text(json.dumps(uv_rules), encoding="utf-8")
        applied = live(f"apply-{label}", "live-apply", "--rules", str(rules_file))["status"]
        require(applied["counters"]["replacements_live"] == 5 and not applied["failures"],
                f"{label} did not replace the five selected UV shaders: {applied['failures']}")
        uv_shot = live(f"{label}-shot", "live-screenshot", "--label", label)
        if label == "uv_density":
            require(all(rule.get("auto_scale") and rule["target_cell_pixels"] == 16
                        for rule in uv_shot["status"]["rules"]), "The checker screenshot is missing adaptive rule metadata")
        samples[label] = uv_shot["image"]
        live(f"{label}-clear", "live-clear")

    fragment = out / "red.frag"
    fragment.write_bytes(b"#version 300 es\nprecision mediump float;\nout vec4 color;\nvoid main(){color=vec4(1.0,0.0,0.0,1.0);}\n")
    custom = live("custom-fragment", "live-apply", "--identity", first, "--fragment-shader", str(fragment))["status"]
    rule = custom["rules"][0]
    require(rule["fragment_source_sha256"] == hashlib.sha256(fragment.read_bytes()).hexdigest() and "fragment_source" not in rule,
            "Custom acknowledgement did not return only the source digest")
    require(custom["counters"]["replacements_live"] == 1 and not custom["failures"], f"Compatible red fragment was refused: {custom['failures']}")
    red = live("red-shot", "live-screenshot", "--label", "custom-red")
    live("red-clear", "live-clear")

    vertex = out / "offset.vert"
    vertex.write_text("#version 300 es\nin vec4 a_position;\nout vec2 v_uv1;\nout vec2 v_uv0;\n"
                      "void main(){gl_Position=a_position+vec4(0.25,0.0,0.0,0.0);"
                      "v_uv0=a_position.xy*0.5+0.5; v_uv1=a_position.yx*0.5+0.5;}\n",
                      encoding="utf-8")
    moved = live("custom-vertex", "live-apply", "--identity", first, "--vertex-shader", str(vertex))["status"]
    require(moved["counters"]["replacements_live"] == 1 and not moved["failures"], f"Compatible vertex stage was refused: {moved['failures']}")
    live("vertex-clear", "live-clear")

    incompatible = out / "incompatible.frag"
    incompatible.write_text("#version 300 es\nprecision mediump float;\nuniform sampler2D added_image;\nout vec4 color;\n"
                            "void main(){color=texture(added_image,vec2(0.5));}\n", encoding="utf-8")
    refused = live("custom-incompatible", "live-apply", "--identity", first, "--fragment-shader", str(incompatible))["status"]
    require(refused["counters"]["replacements_live"] == 0 and any("added_image" in failure["message"] for failure in refused["failures"]),
            "An override adding a sampler did not keep the original program")
    live("custom-clear", "live-clear")
    samples["custom_fragment"] = red["image"]
    return {"programs": len(rows), "palette": shot["image"], "legend": shot["record"], "custom_fragment": red["image"], "samples": samples}


def verify_program_inspection(live, out, target, inventory_row):
    before = live("before-inspect", "live-status")["status"]
    original = live("original", "live-screenshot", "--label", "original")
    program = live("inspect", "live-inspect", "--identity", target)["program"]
    after = live("after-inspect", "live-status")["status"]
    require(after["generation"] == before["generation"] and after["rules"] == before["rules"] and
            after["counters"]["replacements_built"] == before["counters"]["replacements_built"],
            "Read-only program inspection changed the live rules or built a program")
    require({(item["name"], item["type"], item["location"]) for item in program["fragment_outputs"]} == {("outColor", "vec4", 0)},
            "The driver's actual fragment output was not reported")
    require({(item["name"], item["type"], item["texture_unit"]) for item in program["samplers"]} == {
        ("u_mip", "sampler2D", 0), ("u_atlas", "sampler2DArray", 1), ("u_cube", "samplerCube", 2), ("u_volume", "sampler3D", 3)},
        "The report did not distinguish the four active sampler types and units")
    require({(item["name"], item["type"]) for item in program["fragment_inputs"]} == {
        ("v_uv", "vec2"), ("v_color", "vec4"), ("v_instance", "int")}, "The fragment declarations were not read accurately")
    require({(item["name"], item["type"], item["array_size"], item["location"]) for item in program["vertex_outputs"]} == {
        ("v_uv", "vec2", 1, None), ("v_color", "vec4", 1, None), ("v_instance", "int", 1, None)},
        "The vertex output interface did not include the expected types, sizes and implicit locations")

    report = json.loads(Path(program["report"]).read_text(encoding="utf-8"))
    vertex = Path(program["sources"]["vertex"]).read_bytes()
    fragment = Path(program["sources"]["fragment"]).read_bytes()
    require(len(fragment) == inventory_row["fragment_bytes"] and len(fragment) > len(inventory_row["preview"]),
            "Inspection did not export the complete fragment source beyond the inventory preview")
    require(all(hashlib.sha256(source).hexdigest() == report["source_sha256"][stage]
                for stage, source in (("vertex", vertex), ("fragment", fragment))), "The exported stage digests did not match")

    wrapper = out / "wrapped-fragment.glsl"
    prefix, count = re.subn(rb"\bvoid\s+main\s*\(", b"void fixture_original_main(", fragment, count=1)
    require(count == 1, "Could not locate the original fixture entry point")
    wrapper.write_bytes(prefix + b"\nvoid main(){fixture_original_main(); outColor.rgb=mix(outColor.rgb,vec3(1,0.45,0),0.25);}\n")
    applied = live("wrapped-apply", "live-apply", "--identity", target, "--fragment-shader", str(wrapper))["status"]
    require(applied["counters"]["replacements_live"] == 1 and not applied["failures"],
            f"The wrapper around the original fragment stage failed: {applied['failures']}")
    shot = live("wrapped-shot", "live-screenshot", "--label", "wrapped-orange")
    live("wrapped-clear", "live-clear")

    inherited = out / "inherited.frag"
    inherited.write_text("#version 300 es\nlayout(location=0) out vec4 outColor;\n"
                         "void main(){outColor=vec4(v_uv,0.0,1.0);}\n", encoding="utf-8")
    status = live("inherited-apply", "live-apply", "--identity", target, "--fragment-shader", str(inherited), "--inherit-inputs")["status"]
    require(status["rules"][0]["inherit_inputs"] and status["counters"]["replacements_live"] == 1 and not status["failures"],
            f"The minimal fragment stage did not inherit all inputs: {status['failures']}")
    inherited_shot = live("inherited-shot", "live-screenshot", "--label", "inherited-inputs")
    live("inherited-clear", "live-clear")

    mismatch = out / "varying-mismatch.frag"
    mismatch.write_text("#version 300 es\nprecision highp float;\nin vec3 v_uv; in vec2 v_color;\n"
                        "layout(location=0) out vec4 outColor;\n"
                        "void main(){outColor=vec4(v_uv.xy+v_color,v_uv.z,1.0);}\n", encoding="utf-8")
    status = live("mismatches", "live-apply", "--identity", target, "--fragment-shader", str(mismatch))["status"]
    require(status["counters"]["replacements_live"] == 0 and len(status["failures"]) == 1, "The incompatible shader drew")
    differences = {item["name"]: (item["expected_type"], item["expected_location"], item["differences"])
                   for item in status["failures"][0]["varying_mismatches"]}
    require(differences == {"v_uv": ("vec2", None, ["type"]), "v_color": ("vec4", None, ["type"]),
                            "v_instance": ("int", None, ["missing"])}, f"Incomplete varying differences: {differences}")
    live("mismatches-clear", "live-clear")
    return {"program": program, "original": original["image"], "wrapped": shot["image"], "inherited": inherited_shot["image"],
            "wrapper_source": str(wrapper), "varying_mismatches": differences}


def verify_texture_inspection(live, out, target, full_history):
    if full_history:
        edit = out / "uv-only.frag"
        edit.write_text("#version 300 es\nlayout(location=0) out vec4 outColor;\n"
                        "void main(){outColor=vec4(v_uv,0.0,1.0);}\n", encoding="utf-8")
        rule = ["--fragment-shader", str(edit), "--inherit-inputs"]
    else:
        rule = ["--view", "tint", "--color", "#ff8000"]
    applied = live("edit", "live-apply", "--identity", target, *rule)["status"]
    require(applied["counters"]["replacements_live"] == 1 and not applied["failures"], "Fixture shader edit failed")
    before = live("active-before", "live-screenshot", "--label", "active-before")
    program = live("inventory", "live-inspect", "--identity", target)["program"]
    textures = {row["uniform"]: row for row in program["textures"]}
    require({name: row["unit"] for name, row in textures.items()} == {"u_mip": 0, "u_atlas": 1, "u_cube": 2, "u_volume": 3},
            "The draw did not report the original material's four texture bindings")
    effective_textures = set() if full_history else {row["texture"] for row in textures.values()}
    require(program["draw"]["effective_program"] != program["draw"]["original_program"] and
            program["draw"]["rule_generation"] == applied["generation"] and
            effective_textures == {row["texture"] for row in program["effective_textures"]},
            "The edited draw's effective program or texture bindings were lost")
    astc = textures["u_mip"]
    require(astc["compressed"] and astc["internal_format"] == 0x93B0 and astc["base_level"] == 1 and
            (astc["width"], astc["height"]) == (256, 128), f"Incorrect ASTC texture metadata: {astc}")
    require(astc["sampling"]["min_filter"] == 0x2700 and astc["sampling"]["wrap_s"] == 0x812F,
            "The effective texture filter or wrap mode was not reported")
    previews = {}
    for name, options, mip, extent, expected in (
            ("u_mip", [], 1, (256, 128), {(33, 177, 68, 255), (46, 84, 201, 255)}),
            ("u_atlas", ["--texture-mip", "1", "--texture-layer", "1"], 1, (8, 4), {(110, 100, 60, 255), (110, 100, 80, 255)}),
            ("u_cube", ["--texture-mip", "1", "--texture-face", "2"], 1, (4, 4), {(0, 0, 195, 255)}),
            ("u_volume", ["--texture-mip", "1", "--texture-layer", "1"], 1, (4, 2), {(70, 100, 70, 255), (70, 100, 80, 255)})):
        shot = live(f"preview-{name}", "live-inspect", "--identity", target, "--texture", name, *options)["program"]["texture_preview"]
        require(shot.get("mip") == mip and "image" in shot, f"Texture preview failed: {shot}")
        with Image.open(shot["image"]) as png:
            require(png.size == extent and set(png.getdata()) == expected, f"Wrong subresource contents in {name}")
        previews[name] = shot
    bad = live("invalid-layer", "live-inspect", "--identity", target, "--texture", "u_atlas",
               "--texture-layer", "99")["program"]["texture_preview"]
    require("unavailable" in bad and "image" not in bad, "An invalid layer produced a preview")
    trace = live("trigger-edited", "trigger", "--frames", "1")
    manifest = json.loads(Path(trace["manifest"]).read_text(encoding="utf-8"))
    expected = "complete_history_baseline" if full_history else "window_only"
    require(manifest["replay"]["initial_state"] == expected, f"Trigger had the wrong initial state: {manifest['replay']}")
    after = live("active-after", "live-screenshot", "--label", "active-after")
    require(after["status"]["generation"] == applied["generation"] and after["status"]["counters"]["replacements_live"] == 1,
            "Texture inspection or frame capture withdrew the edit")
    with Image.open(before["image"]) as a, Image.open(after["image"]) as b:
        box = (a.width // 4, a.height // 4, a.width * 3 // 4, a.height * 3 // 4)
        require(ImageChops.difference(a.crop(box).convert("RGB"), b.crop(box).convert("RGB")).getbbox() is None,
                "A texture probe changed the rendered scene")
    live("clear", "live-clear")
    return {"program": program, "previews": previews, "trace": trace, "before": before["image"], "after": after["image"]}


def verify_texture_replacement(live, out, target):
    tinted = live("tint", "live-apply", "--identity", target, "--view", "tint", "--color", "#ff8000")["status"]
    require(tinted["counters"]["replacements_live"] == 1, "The shader edit did not become active")
    original = live("original-shader-tint", "live-screenshot", "--label", "original-tinted")
    selection = ["--identity", target, "--texture", "u_mip"]
    inspected = live("full-res", "live-inspect", *selection, "--texture-full-size")["program"]
    full = inspected["texture_preview"]
    require(full.get("full_size") and (full["width"], full["height"], full["mip"]) == (1024, 512, 1),
            f"The replacement source was resized or read from the wrong mip: {full}")
    texture = next(row for row in inspected["textures"] if row["uniform"] == "u_mip")
    arguments = [*selection, "--texture-object", str(texture["texture"])]

    png = out / "replacement.png"
    Image.new("RGBA", (1024, 512), (242, 125, 37, 255)).save(png)
    png_status = live("apply-png", "live-texture-apply", *arguments, "--texture-file", str(png))["status"]
    require(png_status["texture_override"]["internal_format"] == 0x8058, "The PNG did not create an RGBA8 replacement")
    png_shot = live("png-shot", "live-screenshot", "--label", "png-replaced")
    require(png_shot["status"]["texture_override"]["matching_draws"] > 0 and
            png_shot["status"]["generation"] == tinted["generation"], "The PNG did not draw with the shader edit")

    invalid = out / "mismatched.png"
    Image.new("RGBA", (4, 4)).save(invalid)
    live("reject-size", "live-texture-apply", *arguments, "--texture-file", str(invalid), error="texture_unavailable")
    still_live = live("after-refusal", "live-status")["status"]["texture_override"]
    require(still_live["sha256"] == png_status["texture_override"]["sha256"], "A rejected upload displaced the previous texture")

    astc = out / "replacement.astc"
    # One ASTC 4x4 constant-color block, repeated over the 1024x512 image.
    header = bytes.fromhex("13aba15c040401000400000200010000")
    block = bytes.fromhex("fcfdffffffffffff2828dddd5e5effff")
    astc.write_bytes(header + block * (256 * 128))
    astc_status = live("apply-astc", "live-texture-apply", *arguments, "--texture-file", str(astc))["status"]
    require(astc_status["texture_override"]["internal_format"] == 0x93B0, "The ASTC upload lost its compressed storage")
    astc_shot = live("astc-shot", "live-screenshot", "--label", "astc-replaced")
    require(astc_shot["status"]["texture_override"]["matching_draws"] > 0, "The ASTC replacement never drew")
    captured = live("capture-edited", "trigger", "--frames", "1")
    clear = live("texture-clear", "live-texture-clear")["status"]
    require(clear["texture_override"] is None and clear["generation"] == tinted["generation"], "Texture clear withdrew the shader edit")
    restored = live("restored", "live-screenshot", "--label", "restored-tinted")
    with Image.open(original["image"]) as before:
        box = (before.width // 4, before.height // 4, 3 * before.width // 4, 3 * before.height // 4)
        baseline = before.crop(box).convert("RGB")
        for changed in (png_shot, astc_shot):
            with Image.open(changed["image"]) as after:
                require(ImageChops.difference(baseline, after.crop(box).convert("RGB")).getbbox(), "The replacement was not visible")
        with Image.open(restored["image"]) as after:
            require(ImageChops.difference(baseline, after.crop(box).convert("RGB")).getbbox() is None, "Texture clear changed the original scene")
    live("clear-shader", "live-clear")
    return {"original": original["image"], "export": full, "png": png_shot["image"],
            "astc": astc_shot["image"], "restored": restored["image"], "capture": captured}


def verify_texture_batch(live, out, rows):
    selector = {}
    for side in ("left", "right"):
        program = next(row for row in rows if f"texture batch {side}" in (row["preview"] or ""))
        inspected = live(f"inspect-{side}", "live-inspect", "--identity", program["identity"])["program"]
        original = next(row for row in inspected["textures"] if row["uniform"] == "u_primary")
        selector[side] = {"identity": program["identity"], "sampler": "u_primary", "texture_object": original["texture"]}

    colors = {"left": (210, 35, 45), "right": (25, 165, 55), "edited-left": (235, 165, 35), "edited-right": (35, 95, 225)}
    observed_colors = {}
    signatures = {
        "left": lambda r, g, b: r > max(g, b) + 70 and g < 110,
        "right": lambda r, g, b: g > max(r, b) + 35,
        "edited-left": lambda r, g, b: r > g + 25 and g > b + 45,
        "edited-right": lambda r, g, b: b > max(r, g) + 55,
    }
    for side in ("edited-left", "edited-right"):
        Image.new("RGBA", (8, 8), (*colors[side], 255)).save(out / f"{side}.png")
    Image.new("RGBA", (4, 4), (255, 255, 255, 255)).save(out / "invalid.png")
    batch = out / "texture-batch.json"
    edits = [{**selector[side], "file": f"edited-{side}.png"} for side in ("left", "right")]

    def apply(label, entries, error=None):
        batch.write_text(json.dumps(entries), encoding="utf-8")
        result = live(label, "live-texture-apply", "--texture-batch", str(batch), error=error)
        return result if error else result["status"]["texture_overrides"]

    def shot(label, left, right):
        result = live(label, "live-screenshot", "--label", label)
        with Image.open(result["image"]) as pixels:
            pixels = pixels.convert("RGB")
            for side, x in ((left, pixels.width // 4), (right, 3 * pixels.width // 4)):
                actual = pixels.getpixel((x, pixels.height // 2))
                if side in observed_colors:
                    matches = max(abs(a - b) for a, b in zip(actual, observed_colors[side])) <= 3
                else:
                    matches = signatures[side](*actual)
                require(matches, f"{label}: expected {side}, got {actual}")
                observed_colors.setdefault(side, actual)
        return result

    def digests(rows):
        return {row["id"]: row["sha256"] for row in rows}

    def listed(label):
        return live(label, "live-texture-list")["status"]["texture_overrides"]

    baseline = shot("original", "left", "right")
    before = apply("both", edits)
    both = shot("both-visible", "edited-left", "edited-right")
    require(len(before) == 2 and len(both["status"]["texture_overrides"]) == 2, "Both uploads must be active")
    apply("conflicting-batch", [{**edits[0], "sampler": "u_alias"}, {**edits[1], "file": "edited-left.png"}],
          error="texture_conflict")
    require(digests(listed("after-conflict")) == digests(before), "A conflicting batch changed existing edits")
    apply("invalid-batch", [{**edits[0], "file": "edited-right.png"}, {**edits[1], "file": "invalid.png"}],
          error="texture_unavailable")
    require(digests(listed("after-invalid")) == digests(before), "An incomplete batch changed existing edits")
    shot("both-after-refusals", "edited-left", "edited-right")

    left_id = next(row["id"] for row in before if row["identity"] == selector["left"]["identity"])
    remaining = live("clear-left", "live-texture-clear", "--override", left_id)["status"]["texture_overrides"]
    require(digests(remaining) == {key: value for key, value in digests(before).items() if key != left_id},
            "Selective clear removed an unrelated override")
    right = shot("only-right", "left", "edited-right")
    live("single-upsert", "live-texture-apply", "--identity", selector["left"]["identity"], "--texture", "u_primary",
         "--texture-object", str(selector["left"]["texture_object"]), "--texture-file", str(out / "edited-left.png"))
    require(digests(listed("both-after-single")) == digests(before), "Single apply withdrew the other replacement")
    shaders = live("shader-tint", "live-apply", "--view", "tint", "--all", "--strength", "0")["status"]["rules"]
    shot("shader-and-textures", "edited-left", "edited-right")
    cleared = live("clear-all", "live-texture-clear")["status"]
    require(cleared["texture_overrides"] == [] and cleared["rules"] == shaders, "Texture clear changed shader rules")
    restored = shot("restored", "left", "right")
    live("clear-shaders", "live-clear")
    return {"original": baseline["image"], "both": both["image"], "right": right["image"], "restored": restored["image"]}


def verify_draw_inventory(live, default):
    coverage = default["status"]["inventory_coverage"]
    require(default["program_count"] == 256 and default["next_cursor"], "The ordinary view did not expose its next page")
    require(coverage["drawn"] == 321 and coverage["sampled_outside_first_page"] == 64 and
            coverage["drawn_evicted"] > 0, f"Unexpected inventory coverage: {coverage}")
    next_page = live("default-next", "live-list", "--cursor", default["next_cursor"])
    require(len(next_page["status"]["programs"]) == 64 and not next_page["next_cursor"], "The ordinary query lost drawing programs")

    receipt = live("all-drawn-0", "live-list", "--drawn", "--limit", "73", "--inventory-file")
    snapshot = receipt["status"]["inventory_page"]["snapshot"]
    first_cursor = receipt["next_cursor"]
    rows = []
    for page in range(5):
        require(receipt["status"]["inventory_page"]["snapshot"] == snapshot, "Paging changed snapshot")
        rows.extend(json.loads(Path(receipt["inventory_file"]).read_text(encoding="utf-8"))["programs"])
        if not receipt["next_cursor"]:
            break
        receipt = live(f"all-drawn-{page + 1}", "live-list", "--cursor", receipt["next_cursor"], "--inventory-file")
    require(len(rows) == 321 and len({row["program"] for row in rows}) == 321 and not receipt["next_cursor"],
            "Drawn pages lost or duplicated observed program lifetimes")
    one_shot = next(row for row in rows if "inventory one-shot" in (row["preview"] or ""))
    indirect = next(row for row in rows if "inventory indirect" in (row["preview"] or ""))
    require(one_shot["draws"] == 1 and one_shot["sample_count"] == 0 and one_shot["identity_resolved"] and
            one_shot["evicted_from_entry_cache"] and not one_shot["in_entry_cache"], f"The archived one-shot draw lost its identity: {one_shot}")
    require(indirect["draws"] > 1 and indirect["sample_count"] > 0 and indirect["last_draw_frame"] > one_shot["last_draw_frame"],
            "The indirect-only program was not counted")
    require(not any("inventory bind-only" in (row["preview"] or "") for row in rows), "A bind-only program entered draw coverage")

    hidden = live("unlisted-last-frames", "live-list", "--unlisted", "--last-frames", "2", "--limit", "128")
    live("expired-cursor", "live-list", "--cursor", first_cursor, error="inventory_cursor_expired")
    hidden_rows = hidden["status"]["programs"]
    latest = hidden["status"]["inventory_coverage"]["completed_frames"]
    require(len(hidden_rows) == 64 and all(not row["ordinary_first_page"] and row["sample_count"] > 0 and
            row["last_draw_frame"] >= latest - 1 for row in hidden_rows), "Recent unlisted results did not match the ordinary first-page gap")
    selected = next(row for row in hidden_rows if row["identity_resolved"])
    applied = live("hidden-apply", "live-apply", "--identity", selected["identity"], "--view", "program_id", "--color-slot", "1")
    require(applied["status"]["counters"]["replacements_live"] == 1 and not applied["status"]["failures"],
            "The program recovered from outside the default page could not be selected by identity")
    shot = live("hidden-shot", "live-screenshot", "--label", "formerly-unlisted")
    live("hidden-clear", "live-clear")
    return {"coverage": coverage, "historical": one_shot, "indirect": indirect, "selected": selected["identity"], "image": shot["image"]}


def verify_draw_fbo(live, out, target, validator):
    trace = live("passes", "trigger", "--frames", "2")
    dump = subprocess.run([validator, "dump", trace["trace"]], capture_output=True, text=True, check=True, timeout=30).stdout
    fbos = [int(value) for value in re.findall(r"glBindFramebuffer\([^\n]*?framebuffer\s*=\s*(\d+)\)", dump)]
    transitions = [(scene_fbo, post_fbo) for scene_fbo, post_fbo, after in zip(fbos, fbos[1:], fbos[2:])
                   if after == 0 and scene_fbo and post_fbo and scene_fbo != post_fbo]
    require(transitions and len(set(transitions)) == 1, f"Could not identify the two offscreen passes: {fbos}")
    scene_fbo, post_fbo = transitions[0]

    def shot(label, expected, tolerance=3):
        capture = live(label, "live-screenshot", "--label", label)
        with Image.open(capture["image"]) as image:
            width, height = image.size
            center = image.crop((width // 4, height // 4, 3 * width // 4, 3 * height // 4)).convert("RGB")
            counts = Counter(center.getdata())
        matches = [sum(count for color, count in counts.items() if max(abs(a - b) for a, b in zip(color, wanted)) <= tolerance)
                   for wanted in expected]
        total = sum(counts.values())
        require(sum(matches) >= total * .98 and all(count > total * .20 for count in matches),
                f"{label} did not render through the expected passes: {counts.most_common(6)}")
        return capture

    baseline_colors = [(77, 77, 122)]
    composite_colors = [(97, 92, 106), (116, 130, 167)]
    checker_colors = [(133, 133, 133), (209, 209, 209)]
    baseline = shot("original", baseline_colors)
    noop = live("scene-noop-apply", "live-apply", "--view", "tint", "--strength", "0", "--all",
                "--draw-fbo", str(scene_fbo))["status"]
    require(noop["counters"]["replacements_live"] == 1 and not noop["failures"], "The scoped no-op control could not link")
    neutral = shot("scene-scoped-noop", baseline_colors)
    require(neutral["status"]["counters"]["draws_replacement"] > 0, "The scoped no-op did not draw")
    scope = ["--view", "uv_density", "--all", "--scale", "8"]
    applied = live("scene-scope", "live-apply", *scope, "--draw-fbo", str(scene_fbo))["status"]
    require(applied["rules"][0]["draw_fbo"] == scene_fbo and applied["counters"]["replacements_live"] == 1,
            "The framebuffer selector was not applied to the scene draw")
    scene = shot("scene-checker-through-post", composite_colors)
    require(not applied["failures"] and scene["status"]["counters"]["draws_replacement"] > 0,
            "The scoped replacement did not draw")

    rules = out / "draw-scopes.json"
    rules.write_text(json.dumps([{"view": "uv_density", "all": True, "scale": 8, "draw_fbo": fbo}
                                 for fbo in (scene_fbo, post_fbo)]), encoding="utf-8")
    both = live("two-offscreen-scopes", "live-apply", "--rules", str(rules))["status"]
    require([rule["draw_fbo"] for rule in both["rules"]] == [scene_fbo, post_fbo] and
            both["counters"]["replacements_live"] == 2 and not both["failures"],
            "Two scoped rules for the same linked program did not stay independent")
    post = shot("post-checker-through-composite", checker_colors)

    rules.write_text(json.dumps([{"view": "uv_density", "all": True, "scale": 8, "draw_fbo": scene_fbo},
                                 {"view": "tint", "all": True, "color": "#0000ff", "strength": 0.25}]), encoding="utf-8")
    mixed = live("scope-with-fallback", "live-apply", "--rules", str(rules))["status"]
    require(mixed["counters"]["replacements_live"] == 2 and not mixed["failures"],
            "The ordered unscoped fallback could not share the program with the scoped rule")
    completed = {(row["view"], row["draw_fbo"]): row["scoped_draws"]
                 for row in mixed["programs"] if "scoped_draws" in row}
    scene_draws = completed["uv_density", scene_fbo]
    require(scene_draws > 0 and abs(completed["tint", None] - 2 * scene_draws) <= 2,
            "The fallback did not draw twice for each scene draw")
    # Allow display color conversion after two tint passes. The per-pass counts above
    # verify the rule order and the samples still need both distinct checker colors.
    shot("ordered-scope-and-fallback", [(55, 52, 171), (65, 73, 206)], tolerance=12)

    live("unscoped-apply", "live-apply", *scope)
    unscoped = shot("unscoped-checker", checker_colors)
    cleared = live("clear", "live-clear")["status"]
    require(cleared["counters"]["replacements_live"] == 0, "Clear retained a scoped replacement")
    restored = shot("restored", baseline_colors)
    return {"identity": target, "scene_fbo": scene_fbo, "post_fbo": post_fbo, "original": baseline["image"], "noop": neutral["image"],
            "scene_only": scene["image"], "post_scoped": post["image"], "unscoped": unscoped["image"], "restored": restored["image"]}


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
    require(doctor["live_shader_diagnostics"]["uv_density_pattern"] == "checkerboard", "The agent does not have the UV checkerboard")
    history = ["--full-history"] if args.full_history else []
    start = invoke("start", "capture", "android-gles", "start", "--package", PACKAGE,
                   "--args", mode, "--serial", args.serial, "--live-diagnostics", *history, "--out", str(out / "sessions"))

    def live(label, action, *words, error=None):
        return invoke(label, "capture", "android-gles", action, "--session", start["session"], *words, error=error)

    try:
        time.sleep(2)
        inventory = live("list", "live-list", "--inventory-file")
        rows = json.loads(Path(inventory["inventory_file"]).read_text(encoding="utf-8"))["programs"]
        require("programs" not in inventory["status"] and inventory["program_count"] == len(rows), "Inventory receipt mismatch")
        require(inventory["status"]["counters"]["replacements_built"] == 0, "Discovery built a replacement")
        if mode == "inventory":
            return verify_draw_inventory(live, inventory)
        if mode == "texture-batch":
            return verify_texture_batch(live, out, rows)
        if mode == "palette":
            return verify_palette(live, out, rows)
        selected = next(row for row in rows if row["preview"] and row["sample_count"] > 0)
        target = selected["identity"]
        if mode == "inspection":
            return verify_program_inspection(live, out, target, selected)
        if mode == "inspection-astc":
            return verify_texture_inspection(live, out, target, args.full_history)
        if mode == "draw-fbo":
            return verify_draw_fbo(live, out, target, doctor["validator"]["path"])
        if mode == "inspection-texture-replace":
            return verify_texture_replacement(live, out, target)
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
    parser.add_argument("--palette", action="store_true", help="Run the 32-program palette and custom shader checks")
    parser.add_argument("--inspect", action="store_true", help="Verify original program reflection, GLSL exports and a wrapped stage")
    parser.add_argument("--textures", action="store_true", help="Verify live texture previews and frame capture during a shader edit")
    parser.add_argument("--replace-texture", action="store_true", help="Verify a full-size export and reversible PNG/ASTC overrides")
    parser.add_argument("--texture-batch", action="store_true", help="Verify atomic batches, conflicts and selective texture clearing")
    parser.add_argument("--inventory", action="store_true", help="Exercise draw-coverage overflow, paging and identity selection")
    parser.add_argument("--draw-fbo", action="store_true", help="Exercise scoped draws sharing a program across scene, post and composite passes")
    parser.add_argument("--full-history", action="store_true", help="Use with --textures to verify a replayable trigger with live edits")
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=False)
    result = {}
    modes = ("texture-batch",) if args.texture_batch else ("draw-fbo",) if args.draw_fbo else ("inventory",) if args.inventory else ("inspection-texture-replace",) if args.replace_texture else ("inspection-astc",) if args.textures else (
        "inspection",) if args.inspect else ("palette",) if args.palette else ("density", "density-indexed")
    for mode in modes:
        result[mode] = fixture_run(args, mode, args.out / mode)
    (args.out / "report.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
