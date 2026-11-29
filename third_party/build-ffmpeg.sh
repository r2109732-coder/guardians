#!/bin/sh
# build-ffmpeg.sh - our own minimal FFmpeg (LGPL 2.1+): libavcodec + libavutil as DLLs with only the XMA decoders
# (xma1, xma2 and the WMA Pro decoder they are built on), for the audio processor's XMA contexts (guardians-host
# apu.cpp). No other codecs, formats, devices, filters, programs or external libraries; nothing GPL or non-free.
# Run in MSYS2 (ucrt64 toolchain). Output: ffmpeg-build/bin/avcodec-*.dll, avutil-*.dll (+ headers, import libs).
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/ffmpeg-9.0.2
out=$here/ffmpeg-build
export PATH=/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH
mkdir -p "$here/ffmpeg-obj"
cd "$here/ffmpeg-obj"
"$src/configure" --prefix="$out" --target-os=mingw32 --arch=x86_64 --cc=gcc \
    --enable-shared --disable-static --disable-programs --disable-doc --disable-debug \
    --disable-everything --disable-autodetect --disable-network \
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale --disable-swresample \
    --enable-decoder=xma1,xma2,wmapro \
    --extra-ldflags="-static-libgcc"
make -j16
make install
# avutil uses MinGW's thread runtime (libwinpthread-1.dll): it goes next to the DLLs
cp -p /c/msys64/ucrt64/bin/libwinpthread-1.dll "$out/bin/"
ls -la "$out/bin"
