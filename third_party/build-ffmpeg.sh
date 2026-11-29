#!/bin/sh
# build-ffmpeg.sh - our own minimal FFmpeg (LGPL 2.1+): libavcodec + libavutil as DLLs with only the XMA decoders
# (xma1, xma2 and the WMA Pro decoder they are built on), for the audio processor's XMA contexts (guardians-host
# apu.cpp). No other codecs, formats, devices, filters, programs or external libraries; nothing GPL or non-free.
# Run in MSYS2 (ucrt64 toolchain), with the unmodified FFmpeg 9.0.2 source (ffmpeg.org) in ffmpeg-9.0.2 next to this
# script. Output in ffmpeg-build/bin: avcodec-*.dll, avutil-*.dll, MinGW's libwinpthread-1.dll and their licenses.
# It builds inside the source folder and without --prefix, so the DLLs hold only relative source paths, never the
# folder of the machine that built them.
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/ffmpeg-9.0.2
out=$here/ffmpeg-build/bin
export PATH=/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH
cd "$src"
if [ -f ffbuild/config.mak ]; then make distclean; fi
./configure --target-os=mingw32 --arch=x86_64 --cc=gcc \
    --enable-shared --disable-static --disable-programs --disable-doc --disable-debug \
    --disable-everything --disable-autodetect --disable-network \
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale --disable-swresample \
    --enable-decoder=xma1,xma2,wmapro \
    --extra-ldflags="-static-libgcc"
make -j16
mkdir -p "$out"
cp -p libavcodec/avcodec-*.dll libavutil/avutil-*.dll "$out/"
cp -p COPYING.LGPLv2.1 "$out/FFmpeg-COPYING.LGPLv2.1.txt"
# avutil uses MinGW's thread runtime (libwinpthread-1.dll): it goes next to the DLLs, with its license
cp -p /c/msys64/ucrt64/bin/libwinpthread-1.dll "$out/"
cp -p /c/msys64/ucrt64/share/licenses/winpthreads/COPYING "$out/winpthreads-COPYING.txt"
ls -la "$out"
