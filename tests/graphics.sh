#!/bin/bash
# Exercise the V3D command encoder and compositor without a Pi.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
source "$root/malum-metal/revision.sh"
require_current_graphics_libs "$root"
out="$root/build/graphics/out"
tests="$root/build/tests/graphics"
mkdir -p "$tests/out/test"
cd "$tests"
failures=()
fail() { failures+=("$1"); }
run() {
    local label="$1"
    shift
    if ! "$@"; then fail "$label"; fi
}
build_and_run() {
    local label="$1" exe="$2"
    shift 2
    if "$@"; then
        run "$label" "./$exe"
    else
        fail "$label (build)"
    fi
}
run test_shaders python3 -B "$root/tests/graphics/test_shaders.py"
for name in probe packets geometry texture_access transfer mirror_range integral vblur_window display damage draw pixels blend fragment_inputs image_inputs blit scale present pointer layers resources raster arguments desktop diagnostics gpu_device; do
    build_and_run "$name" "$name" xcrun clang -std=c11 -O2 -Wall -Werror -fsanitize=undefined,address \
        -I"$out/generated" -I"$root/malum-metal" -I"$root/malum-metal/freestanding" \
        -I"$out/../mesa/src" -I"$out/mesa-build/src/broadcom/cle" "$root/tests/graphics/test_$name.c" -o "$name"
done
run "diagnostics disabled" ./diagnostics disabled
# The CPU rasteriser in bands and whole rows (boards without a GPU) against its pixel loop, bit by bit.
build_and_run bands bands xcrun clang -std=gnu11 -O2 -mcpu=cortex-a76 -Wall -Werror -Wno-unused-function -fsanitize=address \
    -I"$root/malum-metal" -I"$root/malum-metal/compositor" "$root/tests/graphics/test_bands.c" -o bands
build_and_run handlers handlers xcrun clang -fno-objc-arc -O1 -Wall -Werror -fsanitize=undefined,address -I"$root/malum-metal" \
    "$root/tests/graphics/test_handlers.m" -framework Foundation -o handlers
build_and_run scanout scanout xcrun clang -std=c11 -O2 -Wall -Werror -fno-builtin -fsanitize=undefined,address \
    "$root/tests/graphics/test_scanout.c" -o scanout
run wide_ppm python3 -B - <<'PYTEST'
from pathlib import Path
expected = b"P6\n1920 2\n255\n" + bytes(1920 * 2 * 3 - 3) + bytes([1, 2, 3])
if Path("out/test/wide.ppm").read_bytes() != expected:
    raise SystemExit("Incorrect RGB conversion, stride or width")
PYTEST
ROOT="$root/malum-metal"
OUT="$out"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
source "$ROOT/flags.sh"
read -ra libs < "$out/mesa.libs"
# Compile the command dumper only for the offline tests. Mesa's decoder
# references both packet revisions even on a V3D 7.1 device.
mesa="$out/../mesa/src/broadcom"
decoder=(-include "$root/tests/graphics/clif_output.h" -DWITH_LIBEXPAT)
rm -f decoder.o clif.o dump42.o dump71.o validation.o libdiagnostics.a
run decoder.o xcrun clang $CFLAGS "${decoder[@]}" -c "$mesa/cle/v3d_decoder.c" -o decoder.o
run clif.o xcrun clang $CFLAGS "${decoder[@]}" -c "$mesa/clif/clif_dump.c" -o clif.o
for version in 42 71; do
    run "dump$version.o" xcrun clang $CFLAGS -UV3D_VERSION -DV3D_VERSION="$version" "${decoder[@]}" \
        -c "$mesa/clif/v3dx_dump.c" -o "dump$version.o"
done
run validation.o xcrun clang $CFLAGS -I"$root/tests/graphics" -c "$root/tests/graphics/command_decoder.c" -o validation.o
run libdiagnostics.a xcrun ar rcs libdiagnostics.a validation.o decoder.o clif.o dump42.o dump71.o

# Exercise internal pass and cache operations with an offline GPU.
for name in mip_cache depth_stencil async_pass; do
    build_and_run "$name" "$name" xcrun clang $CFLAGS -Wl,-dead_strip -fsanitize=address,undefined -fno-sanitize-recover=all \
        "$root/tests/graphics/test_$name.c" -o "$name" "$out/lib/libair2nir.a" \
        "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit
done

# A full kernel queue, with a user client that answers from this process.
build_and_run queue queue xcrun clang $CFLAGS -Wl,-dead_strip -fsanitize=address,undefined -fno-sanitize-recover=all \
    "$root/tests/graphics/test_queue.c" -o queue "$out/lib/libmfv3d.a" libdiagnostics.a \
    "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit

# The passes held for the compositor's job, from several threads.
if xcrun clang $CFLAGS -Wl,-dead_strip -fsanitize=thread "$root/tests/graphics/test_async_pass.c" -o async_pass_threads \
    "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" "${libs[@]}" \
    -framework IOKit; then
    run async_pass_threads ./async_pass_threads threads
else
    fail "async_pass_threads (build)"
fi

# Test the translator's private comparison builder against the V3D optimizer.
llvm_config="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
llvm_inc="$("$llvm_config" --includedir)"
llvm_bin="$("$llvm_config" --bindir)"
llvm_libdir="$("$llvm_config" --libdir)"
macos_min="$(sw_vers -productVersion)"
build_and_run unordered unordered xcrun clang $CFLAGS -I"$llvm_inc" -Wl,-dead_strip \
    "$root/tests/graphics/test_unordered.c" -o unordered "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit

# Assemble a synthetic AIR module with the same LLVM used by the driver.
read -ra llvm_libs < "$out/llvm-static.libs"
# This host-only executable links the local LLVM archives.
air_test() {
    local name="$1"
    shift
    local unit
    for unit in "$@"; do
        rm -f "$unit.bc"
        if ! "$llvm_bin/llvm-as" "$root/tests/graphics/air-unit/$unit.ll" -o "$unit.bc"; then
            fail "$name ($unit.ll)"
            return
        fi
    done
    if ! xcrun clang $CFLAGS -mmacosx-version-min="$macos_min" -Wl,-dead_strip \
        "$root/tests/graphics/test_$name.c" -o "$name" "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
        libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$llvm_libdir" \
        "${llvm_libs[@]}" "${libs[@]}" -framework IOKit; then
        fail "$name (build)"
        return
    fi
    run "$name" "./$name"
}
air_test clip clip
air_test varyings varyings
air_test config config
air_test indirect indirect
air_test occlusion
air_test targets targets
air_test mirror_bounds mirror_bounds
air_test kernel_values grid_size texture_fence mix
air_test fb_fetch fb_fetch
air_test self_read self_read
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip "$root/tests/graphics/test_clip.c" -o clip \
    "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" \
    "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./clip
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/config.ll" -o config.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_config.c" -o config "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./config
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/indirect.ll" -o indirect.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_indirect.c" -o indirect "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./indirect
# the same shaders, for draws to count
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_occlusion.c" -o occlusion "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./occlusion
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/targets.ll" -o targets.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_targets.c" -o targets "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./targets
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/mirror_bounds.ll" -o mirror_bounds.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_mirror_bounds.c" -o mirror_bounds "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./mirror_bounds
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/grid_size.ll" -o grid_size.bc
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/texture_fence.ll" -o texture_fence.bc
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/mix.ll" -o mix.bc
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/neighbours.ll" -o neighbours.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_kernel_values.c" -o kernel_values "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./kernel_values
for sanitizer in address,undefined thread; do
    xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
        -fsanitize="$sanitizer" -fno-sanitize-recover=all "$root/tests/graphics/test_slow_store.c" -o slow_store \
        "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" \
        "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
    ./slow_store
done
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/partial_groups.ll" -o partial_groups.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_partial_groups.c" -o partial_groups "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./partial_groups
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/fb_fetch.ll" -o fb_fetch.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_fb_fetch.c" -o fb_fetch "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./fb_fetch
"$("$llvm_config" --bindir)/llvm-as" "$root/tests/graphics/air-unit/self_read.ll" -o self_read.bc
xcrun clang $CFLAGS -mmacosx-version-min="$(sw_vers -productVersion)" -Wl,-dead_strip \
    "$root/tests/graphics/test_self_read.c" -o self_read "$out/lib/libair2nir.a" "$out/lib/libmfv3d.a" \
    libdiagnostics.a "$out/lib/libmalum_mesa.a" "$out/obj/mfcs_zstd_stubs.o" -L"$("$llvm_config" --libdir)" \
    "${llvm_libs[@]}" "${libs[@]}" -framework IOKit
./self_read

for name in register_intervals byte_dot v3d71_cl merge icon_mips mfws; do
    if ! xcrun clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=all "$root/tests/graphics/test_$name.c" -o "$name" \
        "$out/lib/libmfv3d.a" libdiagnostics.a "$out/lib/libmalum_mesa.a" "${libs[@]}" -framework IOKit; then
        fail "$name (build)"
        continue
    fi
    if [[ "$name" == mfws ]]; then
        run mfws python3 -B - <<'REPLAY'
import subprocess
import tempfile
with tempfile.TemporaryDirectory(dir=".") as cache:
    for mode in ("--cold", "--warm"):
        subprocess.run(["./mfws", mode, cache], check=True)
REPLAY
    else
        run "$name" "./$name"
    fi
done

if ((${#failures[@]})); then
    echo "FAILED ${#failures[@]} test(s):" >&2
    for name in "${failures[@]}"; do
        echo "  $name" >&2
    done
    exit 1
fi
