#!/bin/sh
# Build guardians-engine.dll (the Guardians engine) with MSYS2 ucrt64 g++: static runtime and zlib, only system DLLs.
set -e
cd "$(dirname "$0")"
export PATH=/c/msys64/ucrt64/bin:$PATH
gcc -O2 -Wall -c shader_rewrite.c -o shader_rewrite.o
g++ -O2 -std=c++20 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-invalid-offsetof -shared -static -static-libgcc \
    -static-libstdc++ -o guardians-engine.dll engine.cpp gx.cpp shader_rewrite.o -Wl,--enable-stdcall-fixup -l:libz.a
echo built "$(pwd)/guardians-engine.dll"
# the test copy (runtime\Guardians-rt) gets it too, unless the game is running there
if [ -d ../../Guardians-rt ]; then
    cp -p guardians-engine.dll ../../Guardians-rt/ 2>/dev/null && echo "copied to Guardians-rt" || echo "NOT copied to Guardians-rt (in use?)"
fi
