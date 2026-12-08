#!/bin/sh
set -e
cd "$(dirname "$0")/.."

# Prefer direct CLT toolchain if xcrun/xcode_select_link is blocked in sandboxed environments.
if [ -x /Library/Developer/CommandLineTools/usr/bin/clang ]; then
    CC=/Library/Developer/CommandLineTools/usr/bin/clang
    CXX=/Library/Developer/CommandLineTools/usr/bin/clang++
    SYSROOT="-isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"
else
    CC="${CC:-cc}"
    CXX="${CXX:-c++}"
    SYSROOT=""
fi

CFLAGS="-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer $SYSROOT -Isrc"
CXXFLAGS="-O1 -g -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer $SYSROOT -Isrc"

mkdir -p tests/.bin
$CC $CFLAGS -c src/pure_ring.c -o tests/.bin/pure_ring.o
$CC $CFLAGS -c src/pure_logcache.c -o tests/.bin/pure_logcache.o
$CC $CFLAGS -c src/pure_rtv.c -o tests/.bin/pure_rtv.o
$CC $CFLAGS -c src/pure_fifo.c -o tests/.bin/pure_fifo.o
$CC $CFLAGS -c src/config.c -o tests/.bin/config.o
$CXX $CXXFLAGS tests/test_stability.cpp tests/.bin/pure_ring.o tests/.bin/pure_logcache.o tests/.bin/pure_rtv.o tests/.bin/pure_fifo.o tests/.bin/config.o -pthread -o tests/.bin/test_stability
./tests/.bin/test_stability

$CC $CFLAGS -std=c11 -fshort-wchar tests/test_fsr2_abi.c -o tests/.bin/test_fsr2_abi
./tests/.bin/test_fsr2_abi

$CC $CFLAGS -c src/pure_dynamic_fg.c -o tests/.bin/pure_dynamic_fg.o
$CXX $CXXFLAGS tests/test_dynamic_fg.cpp tests/.bin/pure_dynamic_fg.o -lm -o tests/.bin/test_dynamic_fg
./tests/.bin/test_dynamic_fg

$CC $CFLAGS -c src/pure_camera.c -o tests/.bin/pure_camera.o
$CXX $CXXFLAGS tests/test_camera_math.cpp tests/.bin/pure_camera.o -lm -o tests/.bin/test_camera_math
./tests/.bin/test_camera_math
rm -rf tests/.bin
