#!/bin/bash
# Builds a small FFmpeg (stream copy only: demuxers, muxers, parsers, bitstream filters; no decoders/encoders)
# as static libraries for Android, one folder per phone type (ABI).
set -e
VER=7.1
NDK=${ANDROID_NDK_LATEST_HOME:-$ANDROID_NDK_HOME}
TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64
API=24
OUT=$PWD/out
curl -sL https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz | tar xJ
cd ffmpeg-$VER
for ABI in arm64-v8a armeabi-v7a x86_64; do
  case $ABI in
    arm64-v8a) ARCH=aarch64; CPU=armv8-a; TRIPLE=aarch64-linux-android;;
    armeabi-v7a) ARCH=arm; CPU=armv7-a; TRIPLE=armv7a-linux-androideabi;;
    x86_64) ARCH=x86_64; CPU=x86-64; TRIPLE=x86_64-linux-android;;
  esac
  make distclean >/dev/null 2>&1 || true
  ./configure --prefix=$OUT/$ABI --enable-cross-compile --target-os=android --arch=$ARCH --cpu=$CPU \
    --cc=$TC/bin/${TRIPLE}${API}-clang --cxx=$TC/bin/${TRIPLE}${API}-clang++ --ar=$TC/bin/llvm-ar --ranlib=$TC/bin/llvm-ranlib \
    --nm=$TC/bin/llvm-nm --strip=$TC/bin/llvm-strip --sysroot=$TC/sysroot \
    --enable-static --disable-shared --enable-pic --disable-asm --disable-debug --enable-small \
    --disable-programs --disable-doc --disable-avdevice --disable-swscale --disable-swresample --disable-avfilter \
    --disable-network --disable-everything --disable-iconv --disable-zlib --disable-bzlib --disable-lzma --disable-autodetect \
    --enable-protocol=file \
    --enable-demuxer=mov,matroska,mp3,aac,ogg,wav,flac,mpegts,avi,flv,asf,h264,hevc,m4v,amr,ac3,eac3 \
    --enable-muxer=mp4,mov,ipod,matroska,webm,mp3,adts,ogg,opus,wav,flac,mpegts,avi \
    --enable-parser=h264,hevc,aac,aac_latm,mpegaudio,opus,vorbis,vp8,vp9,av1,flac,mpeg4video,ac3,mpegvideo \
    --enable-bsf=aac_adtstoasc,h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe,extract_extradata,null \
    --enable-decoder=aac,aac_fixed,aac_latm,mp3,mp3float,mp2,mp2float,mp1,opus,vorbis,flac,alac,ac3,eac3,wmav1,wmav2,amrnb,amrwb,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,pcm_alaw,pcm_mulaw,adpcm_ima_wav,adpcm_ms \
    --extra-cflags="-O2 -fPIC" >/dev/null
  make -j$(nproc) >/dev/null
  make install >/dev/null
  echo "built $ABI"; ls -la $OUT/$ABI/lib
done
