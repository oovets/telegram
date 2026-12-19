#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
case "$1" in
  rnnoise)
    cd rnnoise
    build_wait
    ./autogen.sh
    build_wait
    ./configure --prefix="$LibrariesPath/local/rnnoise" --disable-examples --disable-doc
    build_wait
    make -j5
    build_wait
    make install
    ;;
  tg_owt|tde2e)
    lib=$1
    shift
    cd "$lib"
    build_wait
    cmake -Bbuild . -DCMAKE_INSTALL_PREFIX="$LibrariesPath/local/$lib" -DCMAKE_BUILD_TYPE=Debug -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_C_FLAGS_DEBUG=-g0 -DCMAKE_CXX_FLAGS_DEBUG=-g0 -DCMAKE_OBJC_FLAGS_DEBUG=-g0 -DCMAKE_OBJCXX_FLAGS_DEBUG=-g0 "$@"
    build_wait
    cmake --build build --parallel 8
    cmake --install build
    ;;
esac
