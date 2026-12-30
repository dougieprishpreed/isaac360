#!/usr/bin/env bash
# The xsdk and vulkan4xenon checkouts the console build links (tools/xsdk/build_recomp.sh), with isaac360's patches
# (tools/xsdk/patches) on top and their libraries built. The shared toolchain in /opt/ctr360-xsdk stays read only.
#
#   [DEPS=/opt/isaac360-xsdk/deps TOOLCHAIN=/opt/ctr360-xsdk/toolchain/bin/powerpc-xsdk-elf- JOBS=2] tools/xsdk/deps.sh
#
# Patches: xsdk-display-output (XSDK_DISPLAY_OUTPUT: the output's own size shown 1:1, a 1080p output's 1920x1080)
# and vulkan4xenon-display-output (v4x_set_display_output: the display and swapchain at that size), and
# vulkan4xenon-push-constants (256 bytes of push constants, not 128: Repentance+'s champion shader takes 144), and
# vulkan4xenon-forget-destroyed-images (eDRAM's parts no longer name an image once it is destroyed: one made later at
# its address was taken for one eDRAM held, and a pass loading it drew over stale pixels), and xsdk-interlaced-output
# (clover360's patch merged onto xsdk-display-output: 1280x720 scaled onto 1080i and 480i outputs as the kernel scales
# its own surface there, where both modes kept the kernel's 640x480 and vulkan4xenon's swapchain failed; progressive
# outputs write the registers they did before), and xsdk-sd-interlaced-output (balatro360's patch merged onto both:
# 480i and 576i scaled by the kernel's own set-up, VdInitializeScaler, and letterboxed by the output's window on a 4:3
# screen, where the display stopped; the window reset on every scaled output; not seen on a 480i screen yet). Each
# checkout is matched against its HEAD with the first k patches
# applied, so the rest are applied in order; a checkout with other changes, or a patch that no longer applies (a new
# upstream head), stops here.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DEPS="${DEPS:-/opt/isaac360-xsdk/deps}"
TOOLCHAIN="${TOOLCHAIN:-/opt/ctr360-xsdk/toolchain/bin/powerpc-xsdk-elf-}"
JOBS="${JOBS:-2}"
for repo in xsdk vulkan4xenon; do
  [ -d "$DEPS/$repo/.git" ] || git clone -q "https://github.com/xenosworks/$repo.git" "$DEPS/$repo"
  patches=( "$ROOT"/tools/xsdk/patches/"$repo"-*.patch )
  # A patch on top of another can't be reverse-checked alone, so the working tree is compared with HEAD plus each run
  # of the first k patches, built in a scratch index.
  index="$(mktemp -u)"
  applied=-1
  for ((k = ${#patches[@]}; k >= 0 && applied < 0; k--)); do
    GIT_INDEX_FILE="$index" git -C "$DEPS/$repo" read-tree HEAD
    fits=1
    for ((i = 0; i < k; i++)); do
      GIT_INDEX_FILE="$index" git -C "$DEPS/$repo" apply --cached "${patches[i]}" 2>/dev/null || { fits=0; break; }
    done
    if [ "$fits" = 1 ] && GIT_INDEX_FILE="$index" git -C "$DEPS/$repo" diff --quiet; then
      applied=$k
    fi
  done
  rm -f "$index"
  [ "$applied" -ge 0 ] || { echo "$repo $(git -C "$DEPS/$repo" rev-parse --short HEAD) has changes other than isaac360's patches" >&2; exit 1; }
  for ((i = applied; i < ${#patches[@]}; i++)); do
    git -C "$DEPS/$repo" apply "${patches[i]}" || { echo "$(basename "${patches[i]}") no longer applies to $repo $(git -C "$DEPS/$repo" rev-parse --short HEAD)" >&2; exit 1; }
    echo "applied $(basename "${patches[i]}")"
  done
done
make -C "$DEPS/xsdk" -j"$JOBS" TOOLCHAIN="$TOOLCHAIN" build/libxsdk.a build/host/libxsc.so >/dev/null
make -C "$DEPS/vulkan4xenon" -j"$JOBS" TOOLCHAIN="$TOOLCHAIN" XSDK="$DEPS/xsdk" build/libvulkan4xenon.a >/dev/null
echo "xsdk $(git -C "$DEPS/xsdk" rev-parse --short HEAD), vulkan4xenon $(git -C "$DEPS/vulkan4xenon" rev-parse --short HEAD), patched and built"
