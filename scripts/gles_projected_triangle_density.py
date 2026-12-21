#!/usr/bin/env python3
"""Device-free reference for small projected triangle counts from a GLES draw bundle.

Usage: python scripts/gles_projected_triangle_density.py path/to/pipeline.json \
           --out-prefix path/to/density --tile-size 16

Writes density.json and density.png (Pillow required). No replay is performed.
"""

import argparse
import hashlib
import json
import math
import re
import struct
from fractions import Fraction
from pathlib import Path

MAX_JSON_BYTES = 16 * 1024 * 1024
MAX_ELEMENTS = 100_000
MAX_VIEWPORT_DIMENSION = 16_384
MAX_TILES = 256 * 1024
MAX_CANDIDATE_TILES = 250_000
PNG_TILE_PX = 4
UINT32_MAX = (1 << 32) - 1
GL_TRIANGLES = 4
INDEX_FORMATS = {0x1401: "<B", 0x1403: "<H", 0x1405: "<I"}
# Direct signatures only. Instanced draws contribute just the one saved instance.
DIRECT_ARRAYS = {"glDrawArrays", "glDrawArraysInstanced"}
DIRECT_ELEMENTS = {
    "glDrawElements", "glDrawRangeElements", "glDrawElementsInstanced",
    "glDrawElementsBaseVertex", "glDrawRangeElementsBaseVertex",
    "glDrawElementsInstancedBaseVertex",
}
LEGEND = [
    (0, 0, "#f4f4f4"),
    (1, 1, "#fcbba1"),
    (2, 4, "#fc9272"),
    (5, 16, "#fb6a4a"),
    (17, 64, "#cb181d"),
    (65, 256, "#a50f15"),
    (257, None, "#67000d"),
]
LIMITATIONS = (
    "CPU geometry reference for one saved draw instance, not live shader replacement. "
    "Uses the six canonical GLES clip planes and the recorded viewport, not framebuffer bounds. "
    "Includes both windings, before culling, scissor, rasterization, depth and stencil. "
    "Does not model custom clip planes, rasterizer discard or sample coverage, "
    "and makes no claim about visibility, fragment overdraw or hardware cost."
)


def check(condition, message):
    if not condition:
        raise ValueError(message)


def integer(value, field, low=0, high=UINT32_MAX):
    check(type(value) is int and low <= value <= high,
          f"{field} must be an integer in [{low}, {high}]")
    return value


def obj(value, field):
    check(isinstance(value, dict), f"{field} must be an object")
    return value


def read_bytes(path, limit):
    check(path.is_file(), f"Not a regular file: {path}")
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    check(len(data) <= limit, f"{path.name} exceeds the {limit}-byte limit")
    return data


def read_buffer(directory, records, hashes, name, size, role):
    check(isinstance(name, str) and re.fullmatch(r"buffer-[a-zA-Z0-9_.-]+\.bin", name),
          "Invalid mesh buffer filename")
    record = records.get(name, {})
    check(record.get("category") == "mesh" and record.get("role") == role and
          integer(record.get("bytes"), f"buffers[{name}].bytes") == size,
          f"{name} is not a matching {role} readback in the bundle")
    path = directory / name
    check(path.resolve().parent == directory, f"{name} escapes the bundle directory")
    data = read_bytes(path, size)
    check(len(data) == size, f"{name} is truncated")
    if name in hashes:
        check(hashes[name] == hashlib.sha256(data).hexdigest(),
              f"{name} fails its replay.json SHA-256 check")
    return data


def read_draw(pipeline_path):
    path = Path(pipeline_path).resolve()
    state = obj(json.loads(read_bytes(path, MAX_JSON_BYTES)), "pipeline")
    check(state.get("schema") == "gfx-gles-state/1" and state.get("api") == "gles",
          "Expected a GLES gfx-gles-state/1 pipeline bundle")
    call = integer(state.get("call"), "call", high=(1 << 64) - 1)
    draw = obj(state.get("draw"), "draw")
    mesh = obj(state.get("mesh"), "mesh")
    check(mesh.get("schema") == "gfx-gles-input-mesh/1" and
          mesh.get("call") == call == draw.get("native_call"),
          "Input mesh and draw must belong to the same selected native call")
    check(not mesh.get("unavailable"), f"Input mesh unavailable: {mesh.get('unavailable')}")
    function = draw.get("function")
    subdraws = obj(state.get("subdraws", {}), "subdraws")
    check(isinstance(function, str) and function == mesh.get("function") == mesh.get("source_function", function)
          and mesh.get("draw_id", 0) == 0 and "selected_draw" not in state
          and ("subdraws" not in state or
               (subdraws.get("kind") == "single" and subdraws.get("selected") == -1 and subdraws.get("count") == 1))
          and not mesh.get("indirect_parameters_captured_before_draw"),
          "Only one direct draw is supported (no indirect draws or multi-draw subdraws)")
    # Some GLES aliases add an extension suffix to an otherwise identical signature.
    signature = re.sub(r"(?:ANGLE|EXT|NV|OES)$", "", function)
    check(signature in DIRECT_ARRAYS or signature in DIRECT_ELEMENTS,
          f"Unsupported direct draw function: {function}")
    indexed = signature in DIRECT_ELEMENTS
    check(mesh.get("indexed") is indexed, "Inconsistent indexed draw metadata")
    params = obj(draw.get("parameters"), "draw.parameters")
    check(mesh.get("mode") == params.get("mode") == GL_TRIANGLES, "Only GL_TRIANGLES is supported")
    count = integer(mesh.get("count"), "mesh.count (input-element budget)", 1, MAX_ELEMENTS)
    check(params.get("count") == count, "Draw and mesh element counts differ")
    instances = integer(mesh.get("instance_count"), "mesh.instance_count", 1)
    check(params.get("instancecount", params.get("primcount", 1)) == instances,
          "Draw and mesh instance counts differ")
    check(mesh.get("base_instance") == params.get("baseinstance", 0) == 0,
          "Base-instance draws are unsupported")

    post = obj(mesh.get("post_vs"), "mesh.post_vs")
    check(post.get("available") is True, f"Post-VS unavailable: {post.get('unavailable', 'not saved')}")
    check(post.get("clip_depth") == "negative_one_to_one", "Unsupported post-VS clip depth convention")
    check(post.get("origin") == "GLES device transform feedback", "Expected GLES transform-feedback positions")
    instance = integer(post.get("instance"), "mesh.post_vs.instance", 0, instances - 1)
    vertices = integer(post.get("vertices"), "mesh.post_vs.vertices", 1, count)
    check(post.get("bytes") == vertices * 16, "Inconsistent post-VS float32x4 byte layout")
    # Early bundles omit the query diagnostics. The producer still wrote the
    # same layout; validate the extra metadata when a newer bundle declares it.
    query_fields = {"feedback_varying", "linked_feedback_varyings", "query_error",
                    "requested_vertices", "written_vertices"}
    if query_fields.intersection(post):
        check(post.get("feedback_varying") == {"name": "gl_Position", "size": 1, "type": 0x8B52} and
              post.get("linked_feedback_varyings") == 1 and post.get("query_error") == 0 and
              post.get("requested_vertices") == count and post.get("written_vertices") == vertices * (instance + 1),
              "Inconsistent post-VS transform feedback varying or query counts")

    viewport = state.get("viewport")
    check(isinstance(viewport, list) and len(viewport) == 4, "Expected a four-element viewport")
    for i, v in enumerate(viewport):
        if i < 2:
            integer(v, f"viewport[{i}]", -(1 << 31), (1 << 31) - 1)
        else:
            integer(v, f"viewport[{i}]", 1, MAX_VIEWPORT_DIMENSION)

    records = {}
    check(isinstance(state.get("buffers"), list), "Expected a bundle buffer manifest")
    for record in state["buffers"]:
        name = obj(record, "buffers[]").get("file")
        check(isinstance(name, str) and name not in records, "Invalid or duplicate buffer manifest entry")
        records[name] = record
    marker = path.with_name("replay.json")
    hashes = {}
    if marker.exists():
        check(marker.resolve().parent == path.parent, "replay.json escapes the bundle directory")
        hashes = obj(obj(json.loads(read_bytes(marker, MAX_JSON_BYTES)), "replay.json").get("files", {}),
                     "replay.json files")

    # gfx_gles_postvs.cpp captures GL_POINTS and writes just the selected instance's
    # emitted positions. ReadGlesMeshData (mesh.cpp) consumes them in stream order;
    # the index buffer splits restart segments but never re-indexes the feedback.
    segments = [count]
    if indexed:
        index_type = integer(mesh.get("index_type"), "mesh.index_type")
        check(index_type in INDEX_FORMATS and params.get("type") == index_type,
              "Unsupported or inconsistent GLES index type")
        fmt = INDEX_FORMATS[index_type]
        size = struct.calcsize(fmt)
        indices = read_buffer(path.parent, records, hashes, mesh.get("index_file"), count * size,
                              "indexBuffer")
        restart = mesh.get("primitive_restart")
        check(type(restart) is bool, "Expected GLES primitive restart state")
        check("primitive_restart_index" not in mesh, "Only GLES fixed-index primitive restart is supported")
        sentinel = (1 << (size * 8)) - 1
        base = integer(mesh.get("base_vertex"), "mesh.base_vertex", -(1 << 31), (1 << 31) - 1)
        check(params.get("basevertex", 0) == base, "Draw and mesh base vertices differ")
        segments = [0]
        for (vertex,) in struct.iter_unpack(fmt, indices):
            if restart and vertex == sentinel:
                segments.append(0)
            else:
                check(0 <= vertex + base <= UINT32_MAX, "GLES base vertex is out of range")
                segments[-1] += 1
    else:
        first = integer(mesh.get("first"), "mesh.first")
        check(params.get("first") == first and first + count - 1 <= UINT32_MAX,
              "Invalid GLES array draw vertex range")
    check(sum(segments) == vertices, "Post-VS count does not match the emitted input sequence")
    data = read_buffer(path.parent, records, hashes, post.get("file"), vertices * 16, "postVS")
    positions = list(struct.iter_unpack("<4f", data))  # little-endian Android readback
    check(all(math.isfinite(x) for vertex in positions for x in vertex), "Non-finite post-VS clip position")
    return call, function, instance, instances, viewport, positions, segments


def clip_polygon(polygon, distance):
    """Sutherland–Hodgman clip against the closed half-space distance >= 0."""
    if not polygon:
        return []
    result = []
    a = polygon[-1]
    da = distance(a)
    for b in polygon:
        db = distance(b)
        # On-plane endpoints are already retained; insert crossings only in open edges.
        if (da < 0 < db) or (db < 0 < da):
            t = da / (da - db)
            result.append(tuple(x + t * (y - x) for x, y in zip(a, b)))
        if db >= 0:
            result.append(b)
        a, da = b, db
    return result


def project_triangle(triangle, width, height):
    # Binary32 coordinates are dyadic rationals. Exact arithmetic avoids epsilon
    # decisions at the strict 1 px² cutoff, clip planes and tile edges.
    poly = [tuple(map(Fraction, p)) for p in triangle]
    for axis in range(3):
        for sign in (-1, 1):
            poly = clip_polygon(poly, lambda p: p[3] + sign * p[axis])
            if len(poly) < 3:
                return []
    # In the canonical cone w == 0 can only be the homogeneous origin. It
    # contributes no additional projected points to the positive-w convex hull.
    return [((w + x) * width / (2 * w), (w - y) * height / (2 * w))
            for x, y, _, w in poly if w > 0]


def twice_area(poly):
    if len(poly) < 3:
        return 0
    return abs(sum(a[0] * b[1] - a[1] * b[0] for a, b in zip(poly, poly[1:] + poly[:1])))


def overlaps(poly, left, top, right, bottom):
    for axis, limit, sign in ((0, left, 1), (1, top, 1), (0, right, -1), (1, bottom, -1)):
        poly = clip_polygon(poly, lambda p: sign * (p[axis] - limit))
        if len(poly) < 3:
            return False
    return twice_area(poly) > 0


def measure_positions(viewport, positions, segments, tile_size):
    tile_size = integer(tile_size, "tile size", 1, MAX_VIEWPORT_DIMENSION)
    width, height = viewport[2:]
    columns = (width + tile_size - 1) // tile_size
    rows = (height + tile_size - 1) // tile_size
    check(rows * columns <= MAX_TILES, f"Tile-grid budget exceeded ({MAX_TILES} tiles); use larger tiles")
    counts = [[0] * columns for _ in range(rows)]
    emitted = projected = small = candidates = hits = start = 0
    for length in segments:
        # GL_TRIANGLES ignores the last one/two vertices of each restart segment.
        for i in range(start, start + length - 2, 3):
            emitted += 1
            poly = project_triangle(positions[i:i + 3], width, height)
            area2 = twice_area(poly)
            if area2 == 0:
                continue
            projected += 1
            if area2 >= 2:
                continue
            small += 1
            xs, ys = zip(*poly)
            x0, x1 = math.floor(min(xs) / tile_size), math.ceil(max(xs) / tile_size)
            y0, y1 = math.floor(min(ys) / tile_size), math.ceil(max(ys) / tile_size)
            nc = (x1 - x0) * (y1 - y0)
            candidates += nc
            check(candidates <= MAX_CANDIDATE_TILES,
                  f"Overlap-work budget exceeded ({MAX_CANDIDATE_TILES} candidate tiles); use larger tiles")
            for y in range(y0, y1):
                for x in range(x0, x1):
                    if nc == 1 or overlaps(poly, x * tile_size, y * tile_size,
                                           min((x + 1) * tile_size, width), min((y + 1) * tile_size, height)):
                        counts[y][x] += 1
                        hits += 1
        start += length
    return columns, rows, counts, {"assembled_triangles": emitted, "positive_projected_triangles": projected,
                                 "small_projected_triangles": small, "tile_hits": hits, "candidate_tiles_tested": candidates,
                                 "max_tile_count": max(map(max, counts))}


def analyze(pipeline_path, tile_size):
    call, function, instance, instances, viewport, positions, segments = read_draw(pipeline_path)
    columns, rows, counts, stats = measure_positions(viewport, positions, segments, tile_size)
    return {
        "schema": "gfx-gles-projected-triangle-density/1",
        "call": call,
        "function": function,
        "captured_instance": instance,
        "draw_instance_count": instances,
        "scope": "pre-cull, pre-scissor, pre-rasterization, pre-depth",
        "limitations": LIMITATIONS,
        "metric": "Count each original triangle once per tile with strictly positive geometric overlap, "
                  "if its whole polygon after homogeneous clipping has projected area > 0 and < 1 px^2.",
        "gl_viewport_xywh": viewport,
        "grid": {"origin": "viewport top-left; columns right, rows down", "tile_size_px": tile_size,
                 "columns": columns, "rows": rows, "right_bottom_tiles_may_be_partial": True},
        "legend": {
            "title": "Small projected triangles per tile",
            "scale": "fixed sequential red; darker is higher, neutral is zero",
            "bins": [{"min_inclusive": lo, "max_inclusive": hi, "color": color} for lo, hi, color in LEGEND],
            "png_pixels_per_tile_edge": PNG_TILE_PX,
            "note": "PNG displays all tiles at equal size. The last color is open-ended; JSON counts are exact.",
        },
        "stats": stats,
        "counts": counts,
    }


def write_outputs(report, prefix):
    from PIL import Image, PngImagePlugin

    json_path, png_path = Path(str(prefix) + ".json"), Path(str(prefix) + ".png")
    check(not json_path.exists() and not png_path.exists(), "Output exists; use a new --out-prefix")
    grid, counts = report["grid"], report["counts"]
    image = Image.new("P", (grid["columns"], grid["rows"]))
    palette = list(bytes.fromhex("".join(color[1:] for _, _, color in LEGEND)))
    image.putpalette(palette)
    image.putdata([next(i for i, (_, hi, _) in enumerate(LEGEND) if hi is None or count <= hi)
                   for row in counts for count in row])
    image = image.resize((image.width * PNG_TILE_PX, image.height * PNG_TILE_PX), Image.Resampling.NEAREST)
    info = PngImagePlugin.PngInfo()
    info.add_text("Title", report["legend"]["title"])
    info.add_text("Description", report["metric"] + " " + report["limitations"])
    info.add_text("Legend", json.dumps(report["legend"]))
    created = []
    try:
        with json_path.open("x", encoding="utf-8") as stream:
            created.append(json_path)
            json.dump(report, stream, indent=2)
            stream.write("\n")
        with png_path.open("xb") as stream:
            created.append(png_path)
            image.save(stream, format="PNG", pnginfo=info)
    except OSError:
        for path in created:
            path.unlink(missing_ok=True)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("pipeline", type=Path, help="Saved GLES pipeline.json with mesh.post_vs readback")
    parser.add_argument("--out-prefix", type=Path, required=True, help="Write PREFIX.json and PREFIX.png (new files)")
    parser.add_argument("--tile-size", type=int, default=16, help="Viewport tile edge in pixels (default: 16)")
    args = parser.parse_args()
    try:
        report = analyze(args.pipeline, args.tile_size)
        write_outputs(report, args.out_prefix)
    except ImportError:
        parser.exit(1, "error: Pillow is required to write the PNG (python -m pip install Pillow)\n")
    except (ValueError, OSError, RuntimeError) as error:
        parser.exit(1, f"error: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
