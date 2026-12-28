#!/bin/bash

# 在宿主机上编译并运行 GB core 的回归测试。
#
# 上游 mgba 的测试套件走 CMake + cmocka，而那套基建（src/platform/test、
# cmocka）在本 fork 精简时被移除了，且与我们实际发版用的 ndk-build /
# build_ios.sh 是两条独立路径。这里直接用真实源码编一个宿主可执行文件：
# 不需要 cmake，不需要 cmocka，一条命令就能跑。
#
# 用法: ./run_tests.sh [测试名...]
#       不带参数则运行全部。

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$SCRIPT_DIR/test-build"

CC="${CC:-cc}"

# 与 Makefile.common 的 RETRODEFS 保持一致，否则头文件里的条件编译会走到
# 和实际 core 不同的分支上，测出来的就不是发版的那份代码。
DEFINES=(
	-D__LIBRETRO__
	-DMINIMAL_CORE=2
	-DM_CORE_GB
	-DM_CORE_GBA
	-DENABLE_VFS
	-DENABLE_VFS_FILE
	-DENABLE_DIRECTORIES
	-DDISABLE_THREADING
	-DHAVE_STRLCPY
	-DHAVE_STDINT_H
	-DHAVE_INTTYPES_H
	-DHAVE_LOCALTIME_R
	-DINLINE=inline
	-DCOLOR_16_BIT
	-DRESAMPLE_LIBRARY=2
	-DM_PI=3.14159265358979323846
	-DMGBA_STANDALONE
	-DPATH_MAX=1024
	-fwrapv
)

# macOS has the real locale_t and the _l string functions, but declares
# strtof_l in xlocale.h. Without both, formatting.h falls back to its own
# locale_t typedef and clashes with the SDK's. The SDK also deprecates
# sprintf, which upstream still uses.
HOST_FLAGS=()
LIBS=()
if [ "$(uname -s)" = "Darwin" ]; then
	DEFINES+=(-DHAVE_LOCALE -DHAVE_XLOCALE -DHAVE_STRTOF_L)
	HOST_FLAGS+=(-Wno-deprecated-declarations)
elif [ "$(uname -s)" = "Linux" ]; then
	# glibc has locale_t; Makefile.libretro's unix build uses the same two
	DEFINES+=(-D_GNU_SOURCE -DHAVE_LOCALE)
	LIBS+=(-lm)   # macOS links libm with libSystem
fi

INCLUDES=(-I"$ROOT_DIR/include" -I"$ROOT_DIR/src" -I"$ROOT_DIR")

# 每项测试: 名字:测试源文件:一起编译的真实源文件(空格分隔)
TESTS=(
	"mbc-sram:src/gb/test/mbc-sram.c:src/gb/test/stubs.c src/gb/mbc.c src/gb/mbc/huc-3.c src/gb/mbc/licensed.c src/gb/mbc/mbc.c src/gb/mbc/pocket-cam.c src/gb/mbc/tama5.c src/gb/mbc/unlicensed.c src/util/vfs/vfs-mem.c src/util/crc32.c"
	"audio-rate:src/gb/test/audio-rate.c:src/gb/test/stubs.c"
	"cheat-split:src/platform/libretro/test/cheat-split.c:src/gb/test/stubs.c src/platform/libretro/cheat-split.c src/platform/libretro/test/stubs.c src/core/cheats.c src/gba/cheats.c src/gba/cheats/gameshark.c src/gba/cheats/parv3.c src/gba/cheats/codebreaker.c src/util/string.c src/util/table.c src/util/vector.c"
	"cheat-raw:src/gba/test/cheat-raw.c:src/gb/test/stubs.c src/platform/libretro/cheat-split.c src/platform/libretro/test/stubs.c src/core/cheats.c src/gba/cheats.c src/gba/cheats/gameshark.c src/gba/cheats/parv3.c src/gba/cheats/codebreaker.c src/util/string.c src/util/table.c src/util/vector.c"
	"cheat-write:src/gba/test/cheat-write.c:src/gb/test/stubs.c src/platform/libretro/cheat-split.c src/platform/libretro/test/stubs.c src/core/cheats.c src/gba/cheats.c src/gba/cheats/gameshark.c src/gba/cheats/parv3.c src/gba/cheats/codebreaker.c src/util/string.c src/util/table.c src/util/vector.c"
	"cheat-append:src/gba/test/cheat-append.c:src/gb/test/stubs.c src/platform/libretro/test/stubs.c src/core/cheats.c src/gba/cheats.c src/gba/cheats/gameshark.c src/gba/cheats/parv3.c src/gba/cheats/codebreaker.c src/util/string.c src/util/table.c src/util/vector.c"
	"cheat-unpatch:src/platform/libretro/test/cheat-unpatch.c:src/gb/test/stubs.c src/platform/libretro/test/stubs.c src/core/cheats.c src/gba/cheats.c src/gba/cheats/gameshark.c src/gba/cheats/parv3.c src/gba/cheats/codebreaker.c src/util/string.c src/util/table.c src/util/vector.c"
	"core-deinit:src/gb/test/core-deinit.c:src/gb/test/core-deinit-stubs.c src/core/*.c src/gb/*.c src/gba/gxa.c src/gba/gxa-pack.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gb-palette:src/gb/test/palette.c:src/gb/test/core-deinit-stubs.c src/core/*.c src/gb/*.c src/gba/gxa.c src/gba/gxa-pack.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gb-boot-header:src/gb/test/boot-header.c:src/gb/test/core-deinit-stubs.c src/core/*.c src/gb/*.c src/gba/gxa.c src/gba/gxa-pack.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gb-timer-state:src/gb/test/timer-state.c:src/gb/test/core-deinit-stubs.c src/core/*.c src/gb/*.c src/gba/gxa.c src/gba/gxa-pack.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gb-cheat-bank:src/gb/test/cheat-bank.c:src/gb/test/core-deinit-stubs.c src/core/*.c src/gb/*.c src/gba/gxa.c src/gba/gxa-pack.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gba-core-deinit:src/gba/test/core-deinit.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"lockstep-wrap:src/gba/test/lockstep-wrap.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"sio-multi-abort:src/gba/test/sio-multi-abort.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"bios-affine:src/gba/test/bios-affine.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"bios-header:src/gba/test/bios-header.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"bios-swi-d4:src/gba/test/bios-swi-d4.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"arm-test-pc:src/gba/test/arm-test-pc.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"bios-lz77-overrun:src/gba/test/bios-lz77-overrun.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"cheat-save:src/gba/test/cheat-save.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gba-state-load:src/gba/test/state-load.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-pack:src/gba/test/gxa-pack.c:src/gba/test/core-deinit-stubs.c src/gba/gxa-pack.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-regs:src/gba/test/gxa-regs.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-render:src/gba/test/gxa-render.c:src/gba/test/core-deinit-stubs.c src/gba/gxa.c src/gba/gxa-pack.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-libretro:src/platform/libretro/test/gxa-libretro.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-state:src/gba/test/gxa-state.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-conformance:src/platform/libretro/test/gxa-conformance.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"gxa-probe:src/platform/libretro/test/gxa-probe.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"sinc-clamp:src/util/test/sinc-clamp.c:src/util/interpolator.c"
	"rom-extended:src/gba/test/rom-extended.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"rom-padded:src/gba/test/rom-padded.c:src/gba/test/core-deinit-stubs.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"link-gba:src/platform/libretro/test/link-gba.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"link-compat:src/platform/libretro/test/link-compat.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"link-gba-4p:src/platform/libretro/test/link-gba-4p.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"link-view:src/platform/libretro/test/link-view.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"link-gb:src/platform/libretro/test/link-gb.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"link-libretro:src/platform/libretro/test/link-libretro.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"rewind:src/platform/libretro/test/rewind.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"rewind-libretro:src/platform/libretro/test/rewind-libretro.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"realtime-bgm-locate:src/platform/libretro/test/realtime-bgm-locate.c:src/platform/libretro/realtime-bgm-locate.c"
	"realtime-bgm-loop:src/platform/libretro/test/realtime-bgm-loop.c:src/platform/libretro/realtime-bgm-locate.c"
	"realtime-bgm-gb-locate:src/platform/libretro/test/realtime-bgm-gb-locate.c:src/platform/libretro/realtime-bgm-gb-locate.c"
	"realtime-bgm-shadow:src/platform/libretro/test/realtime-bgm-shadow.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/aux-core.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"realtime-bgm-gba:src/platform/libretro/test/realtime-bgm-gba.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/aux-core.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"realtime-bgm-gb:src/platform/libretro/test/realtime-bgm-gb.c:src/gba/test/core-deinit-stubs.c src/platform/libretro/aux-core.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"realtime-bgm-libretro:src/platform/libretro/test/realtime-bgm-libretro.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"realtime-bgm-libretro-gb:src/platform/libretro/test/realtime-bgm-libretro-gb.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"video-skip:src/platform/libretro/test/video-skip.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
	"audio-drain:src/platform/libretro/test/audio-drain.c:src/platform/libretro/test/link-libretro-stubs.c src/third-party/inih/ini.c src/platform/libretro/libretro.c src/platform/libretro/realtime-bgm.c src/platform/libretro/realtime-bgm-m4a.c src/platform/libretro/realtime-bgm-stream.c src/platform/libretro/realtime-bgm-gba.c src/platform/libretro/realtime-bgm-srw.c src/platform/libretro/realtime-bgm-hikago.c src/platform/libretro/realtime-bgm-locate.c src/platform/libretro/realtime-bgm-gb.c src/platform/libretro/realtime-bgm-gb-locate.c src/platform/libretro/cheat-split.c src/platform/libretro/link.c src/platform/libretro/aux-core.c src/platform/libretro/rewind.c src/core/*.c src/gba/*.c src/gba/renderers/*.c src/gba/cheats/*.c src/gba/cart/*.c src/gba/sio/*.c src/arm/*.c src/gb/*.c src/gb/mbc/*.c src/gb/sio/*.c src/gb/renderers/*.c src/sm83/*.c src/util/*.c src/util/vfs/vfs-file.c src/util/vfs/vfs-mem.c"
)

mkdir -p "$BUILD_DIR"

selected=("$@")
ran=0
failed=0

for entry in "${TESTS[@]}"; do
	name="${entry%%:*}"
	rest="${entry#*:}"
	test_src="${rest%%:*}"
	core_src="${rest#*:}"

	if [ ${#selected[@]} -gt 0 ]; then
		match=0
		for want in "${selected[@]}"; do
			[ "$want" = "$name" ] && match=1
		done
		[ $match -eq 0 ] && continue
	fi

	echo "========================================"
	echo "$name"
	echo "========================================"

	# ASan: a use-after-free on a teardown path exits 0 without it.
	# shellcheck disable=SC2086
	"$CC" -g -O1 -Wall -fsanitize=address -fno-omit-frame-pointer \
		"${HOST_FLAGS[@]}" "${DEFINES[@]}" "${INCLUDES[@]}" \
		-o "$BUILD_DIR/$name" \
		"$ROOT_DIR/$test_src" \
		$( [ -n "$core_src" ] && cd "$ROOT_DIR" && ls $core_src | sed "s|^|$ROOT_DIR/|") \
		${LIBS[@]+"${LIBS[@]}"}

	ran=$((ran + 1))
	if "$BUILD_DIR/$name"; then
		echo ""
	else
		failed=$((failed + 1))
		echo ""
	fi
done

echo "========================================"
if [ $ran -eq 0 ]; then
	echo "没有匹配的测试"
	exit 1
elif [ $failed -eq 0 ]; then
	echo "全部通过 ($ran 项)"
else
	echo "$failed / $ran 项失败"
	exit 1
fi
