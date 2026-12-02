#!/usr/bin/env bash
# ./build.sh          Release → build/release/Flux.exe（+ FFmpeg DLL）
# ./build.sh debug    Debug（带符号）
# ./build.sh test     编译并运行核心逻辑单测
# Windows（Git Bash）上直接用 Windows 版 llvm-mingw 编译；Linux 上交叉编译（单测要在 Windows 上跑）。
set -euo pipefail
cd "$(dirname "$0")"
export PATH="$HOME/.local/bin:$PATH"

mode="${1:-release}"
case "$mode" in
  release|debug|test)
    cfg=$([ "$mode" = debug ] && echo debug || echo release)
    type=$([ "$cfg" = debug ] && echo Debug || echo Release)
    dir="build/$cfg"
    if [ ! -f "$dir/CMakeCache.txt" ]; then
      cmake -S . -B "$dir" -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/llvm-mingw.cmake -DCMAKE_BUILD_TYPE="$type" >/dev/null
    fi
    if [ "$mode" = test ]; then
      cmake --build "$dir" --target test_core
      "$dir/test_core.exe"
    else
      cmake --build "$dir" --target Flux
      ls -l "$dir/Flux.exe"
    fi
    ;;
  *) echo "usage: $0 [release|debug|test]"; exit 2 ;;
esac
