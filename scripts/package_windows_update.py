"""Build a Windows release ZIP using the unchanged tools from the verified v0.1.2 ZIP."""
import argparse
from datetime import datetime, timezone
from contextlib import ExitStack
import json
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import zipfile

import package_release as distribution
from test_workflow import registered_layer
from verify_desktop_capture import verify

BASE_URL = "https://github.com/sindney/gfxrecon-gui/releases/download/v0.1.2/gfxrecon-gui-windows-x64.zip"
BASE_SHA256 = "118c0be23852ea80315fedfe9783837be3791a03f96301dc7f336b508cea48f6"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--apitrace-build", type=Path, required=True)
    parser.add_argument("--layer", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--verify-vulkan", action="store_true")
    args = parser.parse_args()

    if distribution.sha256(args.base) != BASE_SHA256:
        raise ValueError("Windows release input SHA-256 mismatch")

    output = args.out.resolve()
    output.mkdir(parents=True, exist_ok=True)
    build = args.build.resolve()
    root = distribution.ROOT
    with tempfile.TemporaryDirectory(prefix="stage-", dir=output) as work:
        work = Path(work).resolve()
        with zipfile.ZipFile(args.base) as archive:
            archive.extractall(work)
        stage = work / distribution.NAME
        distribution.verify_manifest(stage)

        binaries = {
            "gfxrecon-gui.exe": build / "Release/gfxrecon-gui.exe",
            "gfxrecon-cli.exe": build / "Release/gfxrecon-cli.exe",
            "tools/glretrace.exe": args.apitrace_build / "glretrace.exe",
            distribution.WGL_WRAPPER: args.apitrace_build / "wrappers/opengl32.dll",
            "tools/layer/VkLayer_gfxreconstruct.dll": args.layer / "VkLayer_gfxreconstruct.dll",
        }
        for name, source in binaries.items():
            distribution.require_x64(source)
            shutil.copy2(source, stage / name)
        shutil.copy2(args.apitrace_build / "wrappers/opengl32.dll.capabilities.json", stage / distribution.WGL_CAPABILITY)
        for name in ("VkLayer_gfxreconstruct.json", "capture-control.json"):
            shutil.copy2(args.layer / name, stage / "tools/layer" / name)
        for name in ("README.md", "dependencies.json"):
            shutil.copy2(root / name, stage / name)
        shutil.copytree(root / "docs", stage / "docs", dirs_exist_ok=True)

        versions_file = stage / "tool-versions.json"
        versions = json.loads(versions_file.read_text(encoding="utf-8"))
        versions["glretrace"] = "Inspector WGL retracer for apitrace 14.0; SHA-256: " + distribution.sha256(stage / "tools/glretrace.exe")
        versions["desktop_gl_wrapper"] = "Inspector WGL capture protocol 1; SHA-256: " + distribution.sha256(stage / distribution.WGL_WRAPPER)
        versions_file.write_text(json.dumps(versions, indent=2) + "\n", encoding="utf-8")
        manifest_path = stage / "build-info.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest.update(version=(build / "distribution-version.txt").read_text().strip(),
                        source_commit=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip(),
                        source_dirty=bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=root, text=True)),
                        built_at_utc=datetime.now(timezone.utc).isoformat(),
                        base_archive={"url": BASE_URL, "sha256": BASE_SHA256},
                        files={file.relative_to(stage).as_posix(): distribution.sha256(file)
                               for file in distribution.release_files(stage) if file != manifest_path})
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

        with tempfile.TemporaryDirectory(prefix="gfx-desktop-") as scratch, ExitStack() as registrations:
            scratch = Path(scratch)
            environment = {key: value for key, value in os.environ.items() if not key.startswith("GFXRECON_GUI_")}
            system_path = str(Path(environment["SystemRoot"]) / "System32")
            environment["PATH"] = (os.environ.get("GFXRECON_TEST_VULKAN_DIR", "") + os.pathsep if args.verify_vulkan else "") + system_path
            (scratch / "cli").mkdir()
            distribution.verify_cli(stage, scratch / "cli")
            if args.verify_vulkan:
                registrations.enter_context(registered_layer(True, stage / "tools/layer/VkLayer_gfxreconstruct.json"))
                registrations.enter_context(registered_layer(True, Path(environment["VK_DRIVER_FILES"]), "Drivers"))
            desktop = scratch / "desktop"
            desktop.mkdir()
            verify(stage / distribution.CLI, stage / "gfxrecon-gui.exe", stage / "samples/windows-triangle.gfxr",
                   build / "Release/gfxrecon_desktop_gl_fixture.exe", desktop, environment,
                   vulkan_exe=stage / "tools/gfxrecon-gui-live.exe" if args.verify_vulkan else None,
                   vulkan_cwd=stage / "samples/test-res" if args.verify_vulkan else None)

        files = distribution.verify_manifest(stage)
        zip_path = output / distribution.ARCHIVE
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
            for file in files:
                archive.write(file, Path(distribution.NAME) / file.relative_to(stage))
        with zipfile.ZipFile(zip_path) as archive:
            if archive.testzip():
                raise ValueError("Windows release ZIP integrity check failed")
        (output / (zip_path.name + ".sha256")).write_text(distribution.sha256(zip_path) + "  " + zip_path.name + "\n",
                                                         encoding="ascii")


if __name__ == "__main__":
    main()
