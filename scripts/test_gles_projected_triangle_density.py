#!/usr/bin/env python3
"""Device-free tests: python -B scripts/test_gles_projected_triangle_density.py."""

import hashlib
import json
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from PIL import Image

import gles_projected_triangle_density as density


def clip_position(x, y, w=1, z=0):
    """Convert test points in an 8x8 top-left viewport to clip coordinates."""
    return ((x / 4 - 1) * w, (1 - y / 4) * w, z, w)


class ProjectedDensityTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.pipeline = self.root / "pipeline.json"

    def save_bundle(self, positions, *, indices=None, restart=False, instance=0):
        count = len(indices) if indices is not None else len(positions)
        function = ("glDrawElements" if indices is not None else "glDrawArrays") + ("Instanced" if instance else "")
        params = {"mode": 4, "count": count}
        if instance:
            params["instancecount"] = instance + 1
        post_name = "buffer-postvs.bin"
        post_bytes = b"".join(struct.pack("<4f", *p) for p in positions)
        buffers = [{"file": post_name, "bytes": len(post_bytes), "category": "mesh", "role": "postVS"}]
        (self.root / post_name).write_bytes(post_bytes)
        mesh = {"schema": "gfx-gles-input-mesh/1", "call": 42, "mode": 4, "count": count,
                "function": function, "source_function": function, "draw_id": 0, "unavailable": "",
                "indexed": indices is not None, "primitive_restart": restart, "instance_count": instance + 1,
                "base_vertex": 0, "base_instance": 0, "first": 0,
                "post_vs": {"available": True, "requested": True, "clip_depth": "negative_one_to_one",
                            "origin": "GLES device transform feedback", "linked_feedback_varyings": 1,
                            "query_error": 0, "feedback_varying": {"name": "gl_Position", "type": 0x8B52, "size": 1},
                            "instance": instance, "vertices": len(positions), "file": post_name,
                            "requested_vertices": count, "written_vertices": len(positions) * (instance + 1),
                            "bytes": len(post_bytes)}}
        if indices is None:
            params["first"] = 0
        else:
            index_name = "buffer-0.bin"
            index_bytes = struct.pack(f"<{count}H", *indices)
            (self.root / index_name).write_bytes(index_bytes)
            mesh.update(index_file=index_name, index_type=0x1403, index_offset=0)
            params.update(type=0x1403, indices="0x0")
            buffers.append({"file": index_name, "bytes": len(index_bytes), "category": "mesh", "role": "indexBuffer"})
        bundle = {"schema": "gfx-gles-state/1", "api": "gles", "call": 42, "mesh": mesh, "buffers": buffers,
                  "draw": {"native_call": 42, "function": function, "parameters": params},
                  "subdraws": {"kind": "single", "selected": -1, "count": 1},
                  "viewport": [7, -5, 8, 8], "scissor": {"enabled": True, "box": [0, 0, 0, 0]},
                  "depth": {"enabled": True, "function": "GL_NEVER"}}
        self.save_pipeline(bundle)
        return bundle

    def save_pipeline(self, bundle):
        self.pipeline.write_text(json.dumps(bundle), encoding="utf-8")

    def analyze(self, tile_size=4):
        return density.analyze(self.pipeline, tile_size)

    def test_coarse_and_fine_same_silhouette(self):
        # The same synthetic square with the same linear UV mapping; UVs and
        # material are intentionally absent from this position-only metric.
        self.save_bundle([clip_position(*p) for p in [(1, 1), (7, 1), (7, 7), (1, 1), (7, 7), (1, 7)]])
        coarse = self.analyze()
        fine_pos = []
        for row in range(12):
            for col in range(12):
                x, y = 1 + col / 2, 1 + row / 2
                a, b, c, d = [(x, y), (x + .5, y), (x + .5, y + .5), (x, y + .5)]
                fine_pos.extend(clip_position(*p) for p in [a, b, c, a, c, d])
        self.save_bundle(fine_pos)
        fine = self.analyze()
        self.assertEqual(coarse["stats"]["positive_projected_triangles"], 2)
        self.assertEqual(coarse["counts"], [[0, 0], [0, 0]])
        self.assertEqual(fine["stats"]["small_projected_triangles"], 288)
        self.assertEqual(fine["counts"], [[72, 72], [72, 72]])
        self.assertEqual(fine["gl_viewport_xywh"], [7, -5, 8, 8])

    def test_zero_raster_coverage_crosses_tile_boundary(self):
        # y in [1.125, 1.375]: no single-sample pixel center is inside or on its edges.
        self.save_bundle([clip_position(*p) for p in [(3.875, 1.125), (4.125, 1.125), (4, 1.375)]])
        report = self.analyze()
        self.assertEqual(report["counts"], [[1, 1], [0, 0]])
        self.assertEqual(report["stats"]["tile_hits"], 2)
        prefix = self.root / "density"
        density.write_outputs(report, prefix)
        self.assertEqual(json.loads(prefix.with_suffix(".json").read_bytes()), report)
        with Image.open(prefix.with_suffix(".png")) as png:
            self.assertEqual(json.loads(png.info["Legend"]), report["legend"])
            self.assertIn("no claim about visibility", png.info["Description"])
            rgb = png.convert("RGB")
            self.assertEqual(rgb.size, (8, 8))
            self.assertEqual(rgb.getpixel((0, 0)), (252, 187, 161))
            self.assertEqual(rgb.getpixel((0, 4)), (244, 244, 244))

    def test_corner_and_edge_contact_do_not_count(self):
        self.save_bundle([clip_position(*p) for p in [(3.75, 3.75), (4.25, 3.75), (3.75, 4.25),
                                                     (3.75, 1), (4, 1), (4, 1.25)]])
        self.assertEqual(self.analyze()["counts"], [[2, 1], [1, 0]])

    def test_exact_area_cutoff_and_homogeneous_near_clip(self):
        # First triangle is exactly one px². Next has 4.5 px² unclipped but
        # clips to [(4,1),(5,1),(3.5,2.5)] (0.75 px²) with perspective division.
        positions = [clip_position(*p) for p in [(1, 1), (3, 1), (1, 2),
                                                (2, 1, 1, -3), (5, 1, 2), (2, 4, 2, -4)]]
        self.save_bundle(positions)
        report = self.analyze()
        self.assertEqual(report["stats"]["positive_projected_triangles"], 2)
        self.assertEqual(report["stats"]["small_projected_triangles"], 1)
        self.assertEqual(report["counts"], [[1, 1], [0, 0]])

    def test_behind_eye_fully_clipped_and_degenerate_triangles(self):
        self.save_bundle([clip_position(*p) for p in [(1, 1, -1), (3, 1, -1), (1, 2, -1),
                                                     (1, 1, 1, 2), (3, 1, 1, 2), (1, 2, 1, 2),
                                                     (1, 1), (2, 2), (3, 3)]])
        report = self.analyze()
        self.assertEqual(report["stats"]["assembled_triangles"], 3)
        self.assertEqual(report["stats"]["positive_projected_triangles"], 0)
        self.assertEqual(report["counts"], [[0, 0], [0, 0]])

    def test_indexed_emitted_order_restart_partial_segment_and_instance(self):
        small = [(4.5, 4.5), (4.75, 4.5), (4.5, 4.75)]
        positions = [clip_position(*p) for p in [(1, 1), (3, 3)] + small]
        self.save_bundle(positions, indices=[999, 5, 65535, 85, 74, 66], restart=True, instance=1)
        report = self.analyze(3)  # right/bottom tiles are partial, and remain in the count matrix.
        self.assertEqual(report["captured_instance"], 1)
        self.assertEqual(report["draw_instance_count"], 2)
        self.assertEqual(report["stats"]["assembled_triangles"], 1)
        self.assertEqual(report["counts"], [[0, 0, 0], [0, 1, 0], [0, 0, 0]])

    def test_rejects_unsupported_bad_payload_and_work_budget(self):
        positions = [clip_position(*p) for p in [(3.875, 1.125), (4.125, 1.125), (4, 1.375)]]
        bundle = self.save_bundle(positions)
        bundle["selected_draw"] = {"function": "glDrawArrays", "draw_id": 0}
        self.save_pipeline(bundle)
        with self.assertRaisesRegex(ValueError, "direct draw"):
            self.analyze()
        del bundle["selected_draw"]
        bundle["draw"]["parameters"]["mode"] = 5
        self.save_pipeline(bundle)
        with self.assertRaisesRegex(ValueError, "GL_TRIANGLES"):
            self.analyze()
        self.save_bundle(positions)
        with patch.object(density, "MAX_CANDIDATE_TILES", 1), self.assertRaisesRegex(ValueError, "Overlap-work"):
            self.analyze()
        with patch.object(density, "MAX_TILES", 3), self.assertRaisesRegex(ValueError, "Tile-grid"):
            self.analyze()

        data = b"".join(struct.pack("<4f", *p) for p in positions)
        post_file = self.root / "buffer-postvs.bin"
        marker = self.root / "replay.json"
        marker.write_text(json.dumps({"files": {post_file.name: hashlib.sha256(data).hexdigest()}}), encoding="utf-8")
        self.assertEqual(self.analyze()["stats"]["tile_hits"], 2)
        post_file.write_bytes(data[:-1])
        with self.assertRaisesRegex(ValueError, "truncated"):
            self.analyze()
        post_file.write_bytes(data[:-1] + b"\xff")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            self.analyze()
        marker.unlink()
        self.save_bundle(positions[:-1] + [(float("nan"), 0, 0, 1)])
        with self.assertRaisesRegex(ValueError, "Non-finite"):
            self.analyze()


if __name__ == "__main__":
    unittest.main()
