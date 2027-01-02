#!/bin/bash
# Turnip + metal2vulkan Metal plugin for the A642L, from the SM-T733 board's core (refs/t733-core). Usage: gpu-userland.sh [turnip|metal|metal-ca]...
B=$(cd "$(dirname "$0")/.." && pwd); C=$B/refs/t733-core; D=$B/refs/unixnu-sm-t733-sm7325
export UNIXNU_KERNEL_SDK="${UNIXNU_KERNEL_SDK:?set UNIXNU_KERNEL_SDK}" UNIXNU_RECORD_HASHES=0 LC_ALL=C
export RUSTUP_HOME=$C/.cache/metal-rustup CARGO_HOME=$C/.cache/metal-cargo
export PATH="$B/host-tools/gpu-bin:$B/host-tools/bin:$PATH"
# for this phone's cores (Cortex-A78 and A55, ARMv8.2): one instruction for each atomic, of which every draw has dozens, in place of a loop
export CARGO_TARGET_AARCH64_APPLE_IOS_RUSTFLAGS="-C target-cpu=cortex-a76" UNIXNU_GPU_CFLAGS=-mcpu=cortex-a76
# PGO=generate: both count what runs (work-pgo/README); after that every build is laid out by work-pgo/*.profdata
G=$B/work-pgo; if [ "$PGO" = generate ]; then
  CARGO_TARGET_AARCH64_APPLE_IOS_RUSTFLAGS+=" -C profile-generate=/tmp"; export UNIXNU_TU_CFLAGS=-fprofile-generate UNIXNU_GPU_LDFLAGS=$G/dump.o
else
  [ -s "$G/m2v.profdata" ] && CARGO_TARGET_AARCH64_APPLE_IOS_RUSTFLAGS+=" -C profile-use=$G/m2v.profdata -C llvm-args=-enable-ext-tsp-block-placement"
  [ -s "$G/tu.profdata" ] && export UNIXNU_TU_CFLAGS="-fprofile-use=$G/tu.profdata -mllvm -enable-ext-tsp-block-placement"
  [ -s "$G/m2v.order" ] && export UNIXNU_PLUGIN_LDFLAGS="-Wl,-order_file,$G/m2v.order"
  [ -s "$G/tu.order" ] && export UNIXNU_GPU_LDFLAGS="-Wl,-order_file,$G/tu.order"
fi
# the shader cache's identity (10000 shaders, a quarter of an hour on the phone): the Turnip source up to turnip-darwin-submit-resource-lookup.patch. The
# patches after it only change how commands are recorded; one that changes the shaders or what a pipeline stores has to end this line.
export UNIXNU_TU_BUILD_ID=bb86572e05dde96177aa7811e9ce062777d50170
ABI=${ABI:-$B/UniXNU-zijin/drivers/Adreno6xx}
for s in "${@:-turnip}"; do case $s in
  rust) rustup set auto-self-update disable; rustup toolchain install 1.98.0 --profile minimal --target aarch64-apple-ios -c llvm-tools --no-self-update || exit 1
        ln -sf "$(find "$RUSTUP_HOME/toolchains" -name llvm-as | head -1)" "$B/host-tools/gpu-bin/llvm-as"; llvm-as --version | sed -n 1,3p;;
  turnip) python3 "$D/tools/gpu/bootstrap-turnip.py" --core "$C" --build --abi-directory "$ABI" --jobs 6 || exit 1;;
  metal) python3 "$D/tools/gpu/bootstrap-metal.py" --core "$C" --abi-directory "$ABI" --system-root "$B/system/mnt-os" || exit 1;;
  # iOS 21H16 test build only. Reuse fixed18's shader list without remounting the OS.
  metal-ca) (
    cd "$C" || exit 1
    [ -s build/prime-list.txt ] || { echo "Missing Metal prime list. Run the normal metal build first." >&2; exit 1; }
    export PATH="$C/.cache/mesa-tools/bin:$PATH" UNIXNU_GPU_CFLAGS="$UNIXNU_GPU_CFLAGS -DZIJIN_CA_VIDEO_COMPAT=1"
    python3 scripts/build-adreno-metal-plugin.py --target ios --gpu-abi-dir "$ABI" --scanout-copy off --quartzcore-display-state off \
      --single-sample off --turnip-replay off --turnip-debug "" --turnip-smoke-debug "" \
      --shader-compiler "$C/.cache/mesa-tools/bin/glslangValidator" --skip-shader-validation
  ) || exit 1;;
esac; done
