#!/usr/bin/env bash
# Build a headless host Quake 2 using ref_gl -> GPUOS glrast (compute rasterizer).
set -e
cd "$(dirname "$0")"
GPUOS=/home/bane/Projects/GPUOS
NV=$GPUOS/llm/nv
OGK=../open-gpu-kernel-modules

SRCS="$(ls qcommon/*.c client/*.c game/*.c) \
  $(ls ref_gl/*.c | grep -v qgl_system.c) \
  $(ls server/*.c | grep -v sv_null.c) \
  other/q_hunk.c other/q_system.c other/vid_lib.c other/vid_menu.c other/glob.c \
  net/net_loopback.c sound/snddma_null.c null/cd_null.c \
  uefi/port_gl_host.c uefi/fps_bench.c \
  $GPUOS/gl/glrast.c \
  $NV/nvcompute.c $NV/nvelf.c $NV/nvchan.c $NV/nvmem.c $NV/nvrm.c $NV/nvhal_host.c"

CFLAGS="-Ofast -g -DNDEBUG -I. -Iref_gl -Iuefi -I$GPUOS/gl -I$NV -I$GPUOS/llm \
  -I$OGK/src/common/sdk/nvidia/inc -I$OGK/src/common/sdk/nvidia/inc/hw \
  -I$OGK/src/nvidia/arch/nvalloc/unix/include -I$OGK/kernel-open/nvidia-uvm \
  -I$OGK/kernel-open/common/inc \
  -Dstricmp=strcasecmp -Dstrnicmp=strncasecmp \
  -Wno-incompatible-pointer-types -Wno-int-conversion -Wno-implicit-function-declaration \
  -Wno-builtin-declaration-mismatch -Wno-deprecated-declarations"

mkdir -p build
echo "compiling $(echo $SRCS | wc -w) sources…"
gcc $CFLAGS $SRCS -o build/glquake -lm 2>&1 | grep -iE "error:|undefined reference|multiple def" | head -40 || true
ls -la build/glquake 2>/dev/null && echo "BUILT build/glquake"
