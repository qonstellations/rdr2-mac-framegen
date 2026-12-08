#!/bin/sh
# Builds version.dll (64-bit Windows) with MinGW-w64: brew install mingw-w64
# Needs NVIDIA's Streamline headers in ../streamline/src/include and Dear ImGui
# in ../imgui (see README, "Building").
set -e
cd "$(dirname "$0")"
I=../imgui
SL=../streamline/src/include

CC="x86_64-w64-mingw32-gcc -O2 -std=c11 -Wall -Wextra -Werror"
CXX="x86_64-w64-mingw32-g++ -O2 -std=c++17 -fno-threadsafe-statics -Wall -Wextra -Werror"

C_SRCS="pure_ring.c pure_logcache.c pure_rtv.c pure_fifo.c pure_dynamic_fg.c pure_camera.c config.c log.c hooks.c version_proxy.c input_guard.c upscaler_ngx.c upscaler_fsr2.c dxgi_hooks.c hudless.c fallback_fg.c main.c"
OBJS=""

for f in $C_SRCS; do
    o="obj_${f%.c}.o"
    $CC -c -o "$o" "$f"
    OBJS="$OBJS $o"
done

$CXX -isystem "$SL" -c -o obj_slfg.o slfg.cpp
$CXX -isystem "$I" -isystem "$I/backends" -c -o obj_menu.o menu.cpp
OBJS="$OBJS obj_slfg.o obj_menu.o"

for f in "$I/imgui.cpp" "$I/imgui_draw.cpp" "$I/imgui_tables.cpp" "$I/imgui_widgets.cpp" \
         "$I/backends/imgui_impl_win32.cpp" "$I/backends/imgui_impl_dx12.cpp"; do
    o="im_$(basename "$f" .cpp).o"
    x86_64-w64-mingw32-g++ -O2 -std=c++17 -fno-threadsafe-statics -isystem "$I" -DIMGUI_IMPL_WIN32_DISABLE_GAMEPAD -c -o "$o" "$f"
    OBJS="$OBJS $o"
done

x86_64-w64-mingw32-g++ -O2 -shared -s -o version.dll $OBJS version.def \
    -static -lpsapi -ldxguid -ld3dcompiler -ldwmapi -lgdi32 -limm32
rm -f obj_*.o im_*.o
echo "built $(pwd)/version.dll"
