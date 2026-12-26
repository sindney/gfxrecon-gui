#!/usr/bin/env bash
set -euo pipefail
: "${BIN:?private build directory}" "${OUT:?test output directory}"
cd "$(dirname "$0")"
mkdir -p "$OUT" "$BIN"
clang++ -std=c++17 -Wall -Wextra -Werror test-shader.cpp -o "$BIN/test-shader"
spirv-as --target-env vulkan1.1 test-fragment.spvasm -o "$OUT/fixture.spv"
for file in "$OUT/fixture.spv" "$@"; do
  target="$OUT/$(basename "$file").variants"
  mkdir -p "$target"
  spirv-val --target-env vulkan1.1 "$file"
  "$BIN/test-shader" "$file" "$target"
  for mode in solid tint program_id uv uv_density; do
    spirv-val --target-env vulkan1.1 "$target/$mode.spv"
  done
  spirv-dis "$target/uv_density.spv" -o "$target/density.spvasm"
  grep -q 'OpFwidth ' "$target/density.spvasm"
  grep -q ' FClamp ' "$target/density.spvasm"
  echo "Validated five Vulkan 1.1 variants of $(basename "$file")"
done
