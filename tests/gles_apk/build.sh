#!/usr/bin/env bash
# Build the minimal ARM64 NativeActivity GLES fixture.
#
# No Gradle, no network, no Java/Kotlin compilation. This script uses:
#   * NDK r26c clang++ for aarch64 (libgles_fixture.so)
#   * aapt2 compile/link for the APK skeleton, aapt add for the native library
#   * keytool for a local debug keystore
#   * zipalign + apksigner for the signed, aligned output APK
#
# Run from anywhere with Git Bash (or another POSIX shell on Windows):
#   ANDROID_SDK_ROOT=/path/to/sdk bash tests/gles_apk/build.sh
#
# Optional SDK/NDK overrides:
#   ANDROID_SDK_ROOT=/path/to/sdk ANDROID_NDK_ROOT=/path/to/ndk/26.3.11579264 \
#   BUILD_TOOLS_VERSION=36.0.0 bash build.sh

set -euo pipefail

for utility in dirname realpath cygpath rm mkdir cp; do
    command -v "${utility}" >/dev/null 2>&1 || { echo "Missing ${utility}; run with Git Bash's login environment." >&2; exit 1; }
done

# All paths are converted to Windows-style for SDK/NDK .exe and .bat tools.
SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -W)"
REPO_DIR="$(cd "${SOURCE_DIR}/../.." && pwd -W)"
BUILD_DIR="${REPO_DIR}/build-tools/gles-apk"
SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}"
if [ -z "${SDK_ROOT}" ]; then
    echo "Set ANDROID_SDK_ROOT or ANDROID_HOME to your Android SDK directory." >&2
    exit 1
fi
NDK_ROOT="${ANDROID_NDK_ROOT:-${SDK_ROOT}/ndk/26.3.11579264}"
BUILD_TOOLS_VERSION="${BUILD_TOOLS_VERSION:-34.0.0}"
BUILD_TOOLS="${SDK_ROOT}/build-tools/${BUILD_TOOLS_VERSION}"
PLATFORM_JAR="${SDK_ROOT}/platforms/android-34/android.jar"
NDK_BIN="${NDK_ROOT}/toolchains/llvm/prebuilt/windows-x86_64/bin"
CLANG="${NDK_BIN}/aarch64-linux-android24-clang"
CLANGXX="${NDK_BIN}/aarch64-linux-android24-clang++"
NDK_GLUE="${NDK_ROOT}/sources/android/native_app_glue/android_native_app_glue.c"
AAPT2="${BUILD_TOOLS}/aapt2.exe"
AAPT="${BUILD_TOOLS}/aapt.exe"
ZIPALIGN="${BUILD_TOOLS}/zipalign.exe"
APKSIGNER="${BUILD_TOOLS}/apksigner.bat"
KEYTOOL="${JAVA_HOME:+$JAVA_HOME/bin/}keytool"
KEYSTORE="${SOURCE_DIR}/debug.keystore"
KEY_ALIAS="gles-fixture-debug"
KEY_PASSWORD="android"
PACKAGE_NAME="com.gfxrecon.glesfixture"
OUTPUT_APK="${SOURCE_DIR}/gles-fixture-arm64.apk"

WORK="${BUILD_DIR}/work"
WORK="$(cygpath -m "$(realpath -m "${WORK}")")"
if [ ! -f "${REPO_DIR}/CMakeLists.txt" ] || [ ! -f "${SOURCE_DIR}/AndroidManifest.xml" ] || [ "${WORK}" != "${REPO_DIR}/build-tools/gles-apk/work" ]; then
    echo "Refusing fixture cleanup outside its resolved repository scratch directory: ${WORK}" >&2
    exit 1
fi
OBJ="${WORK}/obj"
FLAT="${WORK}/flat"
COMPILED_RESOURCES="${FLAT}/compiled-resources.zip"
LIB_ABI_DIR="${WORK}/lib/arm64-v8a"
UNSIGNED_APK="${WORK}/gles-fixture-unsigned.apk"
ALIGNED_APK="${WORK}/gles-fixture-aligned.apk"

for required in "${CLANG}" "${CLANGXX}" "${NDK_GLUE}" "${AAPT2}" "${AAPT}" \
                "${ZIPALIGN}" "${APKSIGNER}" "${PLATFORM_JAR}"; do
    if [ ! -f "${required}" ]; then
        echo "Missing required tool/file: ${required}" >&2
        exit 1
    fi
done
if ! command -v "${KEYTOOL}" >/dev/null 2>&1; then
    echo "keytool not found; set JAVA_HOME to a JDK with bin/keytool" >&2
    exit 1
fi

echo "Source:     ${SOURCE_DIR}"
echo "Scratch:    ${BUILD_DIR}"
echo "SDK:        ${SDK_ROOT}"
echo "NDK:        ${NDK_ROOT}"
echo "Build-tools:${BUILD_TOOLS_VERSION}"
echo "Output APK: ${OUTPUT_APK}"

rm -rf "${WORK}"
mkdir -p "${OBJ}" "${FLAT}" "${LIB_ABI_DIR}"

# 1. Compile the single ARM64 native library. Keep symbols/debug info so that
#    the fixture is easy to attach to with a native debugger or capture tool.
echo "==> Compiling native_app_glue + main.cpp (aarch64, API 24)"
"${CLANG}" \
    --target=aarch64-linux-android24 \
    -std=c11 -O0 -g -fno-omit-frame-pointer -fPIC -Wall -Wextra \
    -DANDROID -D_DEBUG \
    -I"${NDK_ROOT}/sources/android/native_app_glue" \
    -c "${NDK_GLUE}" -o "${OBJ}/android_native_app_glue.o"
"${CLANGXX}" \
    --target=aarch64-linux-android24 \
    -std=c++17 -O0 -g -fno-omit-frame-pointer -fPIC -Wall -Wextra \
    -DANDROID -D_DEBUG \
    -I"${NDK_ROOT}/sources/android/native_app_glue" \
    -c "${SOURCE_DIR}/main.cpp" -o "${OBJ}/main.o"
"${CLANGXX}" \
    --target=aarch64-linux-android24 \
    -shared -Wl,-soname,libgles_fixture.so \
    "${OBJ}/android_native_app_glue.o" "${OBJ}/main.o" \
    -lEGL -lGLESv2 -landroid -llog \
    -static-libstdc++ \
    -o "${LIB_ABI_DIR}/libgles_fixture.so"

# Fail early if the shared library depends on a runtime not packaged in the APK.
echo "==> Checking native ELF"
"${NDK_BIN}/llvm-readelf.exe" -h "${LIB_ABI_DIR}/libgles_fixture.so" | \
    grep "Machine:.*AArch64" >/dev/null || {
        echo "Native library is not AArch64" >&2
        exit 1
    }
"${NDK_BIN}/llvm-readelf.exe" -d "${LIB_ABI_DIR}/libgles_fixture.so" | \
    grep -F "libEGL.so" >/dev/null || {
        echo "Native library does not link libEGL.so" >&2
        exit 1
    }
"${NDK_BIN}/llvm-readelf.exe" -d "${LIB_ABI_DIR}/libgles_fixture.so" | \
    grep -F "libGLESv2.so" >/dev/null || {
        echo "Native library does not link libGLESv2.so" >&2
        exit 1
    }
"${NDK_BIN}/llvm-nm.exe" -D "${LIB_ABI_DIR}/libgles_fixture.so" | \
    grep -F "ANativeActivity_onCreate" >/dev/null || {
        echo "NativeActivity entry point is missing" >&2
        exit 1
    }
"${NDK_BIN}/llvm-nm.exe" -D "${LIB_ABI_DIR}/libgles_fixture.so" | \
    grep -F "eglSwapBuffers" >/dev/null || {
        echo "Native library does not reference eglSwapBuffers" >&2
        exit 1
    }
"${NDK_BIN}/llvm-nm.exe" -D "${LIB_ABI_DIR}/libgles_fixture.so" | \
    grep -F "glDrawArrays" >/dev/null || {
        echo "Native library does not reference glDrawArrays" >&2
        exit 1
    }

# 2. Compile the app label resource and link the unsigned APK skeleton. The
#    source manifest references @string/app_name; aapt2 link consumes the
#    binary manifest directly through --manifest and the compiled resources.
echo "==> Compiling resources and linking APK skeleton"
(cd "${SOURCE_DIR}" && "${AAPT2}" compile --dir res -o "${COMPILED_RESOURCES}")
"${AAPT2}" link \
    -o "${UNSIGNED_APK}" \
    --manifest "${SOURCE_DIR}/AndroidManifest.xml" \
    -I "${PLATFORM_JAR}" \
    --min-sdk-version 24 \
    --target-sdk-version 34 \
    --debug-mode \
    -0 so \
    "${COMPILED_RESOURCES}"

# AAPT2 has no direct "add native lib" option here. aapt add stores .so files
# uncompressed and preserves paths relative to the current directory, producing
# the canonical APK entry lib/arm64-v8a/libgles_fixture.so.
echo "==> Placing lib/arm64-v8a/libgles_fixture.so into APK"
(cd "${WORK}" && "${AAPT}" add -v "${UNSIGNED_APK}" \
    lib/arm64-v8a/libgles_fixture.so)

# 3. Create a deterministic local debug keystore (only if absent) and align.
if [ ! -f "${KEYSTORE}" ]; then
    echo "==> Generating local debug keystore: ${KEYSTORE}"
    "${KEYTOOL}" -genkeypair -v \
        -keystore "${KEYSTORE}" \
        -storetype PKCS12 \
        -storepass "${KEY_PASSWORD}" \
        -keypass "${KEY_PASSWORD}" \
        -alias "${KEY_ALIAS}" \
        -keyalg RSA -keysize 2048 -validity 10950 \
        -dname "CN=GLES Fixture Debug, OU=Tests, O=GFXRecon, L=Unknown, ST=Unknown, C=US"
fi

echo "==> zipalign"
rm -f "${ALIGNED_APK}"
"${ZIPALIGN}" -p -f -v 4 "${UNSIGNED_APK}" "${ALIGNED_APK}"
"${ZIPALIGN}" -c -p -v 4 "${ALIGNED_APK}" >/dev/null

# 4. Sign with APK Signature Schemes v1/v2/v3 (max compatibility) and verify.
echo "==> apksigner sign"
rm -f "${OUTPUT_APK}" "${OUTPUT_APK}.idsig"
"${APKSIGNER}" sign \
    --ks "${KEYSTORE}" \
    --ks-key-alias "${KEY_ALIAS}" \
    --ks-pass "pass:${KEY_PASSWORD}" \
    --key-pass "pass:${KEY_PASSWORD}" \
    --v1-signing-enabled true \
    --v2-signing-enabled true \
    --v3-signing-enabled true \
    --v4-signing-enabled false \
    --min-sdk-version 24 \
    --out "${OUTPUT_APK}" \
    "${ALIGNED_APK}"

echo "==> apksigner verify"
"${APKSIGNER}" verify --verbose --print-certs \
    --min-sdk-version 24 "${OUTPUT_APK}"

echo "==> APK contents"
"${AAPT}" list -v "${OUTPUT_APK}"

echo "==> Badging"
"${AAPT}" dump badging "${OUTPUT_APK}"

echo "==> SHA-256"
if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "${OUTPUT_APK}"
else
    certutil -hashfile "$(cygpath -w "${OUTPUT_APK}")" SHA256
fi

echo "Build complete: ${OUTPUT_APK}"
