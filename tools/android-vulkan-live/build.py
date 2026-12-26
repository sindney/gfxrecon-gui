"""Build a locally signed arm64 Vulkan layer APK with SDK and NDK command-line tools."""
import argparse
import hashlib
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parent
LAYER = "libVkLayer_GFXRECON_live.so"


def run(*args):
    subprocess.run([str(arg) for arg in args], check=True)


def build(args):
    host = {"win32": "windows", "linux": "linux", "darwin": "darwin"}[sys.platform]
    ndk = args.ndk / "toolchains/llvm/prebuilt" / (host + "-x86_64") / "bin"
    ext = ".exe" if sys.platform == "win32" else ""
    tools = args.build_tools
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="vk-live-") as tmp:
        tmp = Path(tmp)
        library = tmp / LAYER
        run(ndk / ("clang++" + ext), "--target=aarch64-linux-android29",
            "-std=c++17", "-fPIC", "-Wall", "-Wextra", "-Werror",
            "-Wno-missing-field-initializers", "-fvisibility=hidden", "-O2",
            "-static-libstdc++", "-shared", "-Wl,-z,defs", "-Wl,-z,max-page-size=16384",
            "-Wl,--build-id=sha1", ROOT / "layer.cpp", "-llog", "-Wl,-soname," + LAYER,
            "-o", library)
        run(ndk / ("llvm-strip" + ext), "--strip-unneeded", library)
        base = tmp / "base.apk"
        aligned = tmp / "aligned.apk"
        signed = tmp / "live.apk"
        run(tools / ("aapt2" + ext), "link", "-I", args.android_jar, "--manifest",
            ROOT / "AndroidManifest.xml", "-o", base)
        with zipfile.ZipFile(base, "a") as archive:
            archive.write(library, "lib/arm64-v8a/" + LAYER)
        align = tools / ("zipalign" + ext)
        run(align, "-P", "16", "-f", "4", base, aligned)

        # The controller installs into a vacant package name and removes it on stop.
        # No keystore or password needs to leave this temporary build directory.
        key = tmp / "debug.p12"
        password = tmp / "password"
        password.write_text(secrets.token_hex(24), encoding="ascii")
        run("keytool", "-genkeypair", "-alias", "live", "-keystore", key,
            "-storetype", "PKCS12", "-storepass:file", password, "-keyalg", "RSA",
            "-keysize", "2048", "-dname", "CN=Local Vulkan Diagnostics", "-validity", "120")
        signer = ["java", "-jar", tools / "lib/apksigner.jar"]
        run(*signer, "sign", "--ks", key, "--ks-pass", "file:" + str(password),
            "--out", signed, aligned)
        run(*signer, "verify", signed)
        run(align, "-c", "-P", "16", "4", signed)
        shutil.copyfile(signed, args.output)
    print(hashlib.sha256(args.output.read_bytes()).hexdigest(), args.output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ndk", type=Path, required=True)
    parser.add_argument("--build-tools", type=Path, required=True)
    parser.add_argument("--android-jar", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    build(parser.parse_args())
