#!/bin/sh
# Build guardians-host.exe (our own host for Halo 5) with MSYS2 ucrt64 g++: static runtime, only system DLLs. Its image
# base is high (0x7ff600000000) so the game's preferred base 0x140000000 stays free; 8 MiB main-thread stack.
set -e
cd "$(dirname "$0")"
export PATH=/c/msys64/ucrt64/bin:$PATH
windres guardians.rc -O coff -o guardians-res.o           # the icon (guardians.ico)
g++ -O2 -std=c++20 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -municode -mwindows -static -static-libgcc \
    -static-libstdc++ -o guardians-host.exe host.cpp loader.cpp binder.cpp modules.cpp tls.cpp winrt.cpp winrt_obj.cpp winrt_coll.cpp appmodel.cpp xbox_user.cpp title_memory.cpp package.cpp pageheap.cpp trace.cpp xbox_offline.cpp xbox_live.cpp apu.cpp files.cpp audio_out.cpp xbox_input.cpp storage.cpp xma.cpp xaudio.cpp launcher.cpp clockfind.cpp kbm.cpp game_log.cpp detail.cpp \
    guardians-res.o -Wl,--image-base,0x7ff600000000 -Wl,--stack,0x800000 -lpsapi -lole32 -lbcrypt -lwinmm -ld2d1 -ldwrite -lwindowscodecs -luuid
echo built "$(pwd)/guardians-host.exe"
# the test copy gets it too, unless it is running there
if [ -d ../../Guardians-rt ]; then
    cp -p guardians-host.exe ../../Guardians-rt/ 2>/dev/null && echo "copied to Guardians-rt" || echo "NOT copied to Guardians-rt (in use?)"
fi
