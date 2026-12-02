#!/usr/bin/env bash
# ./build.sh          Release → build/release/Flux.exe（+ FFmpeg DLL）
# ./build.sh debug    Debug（带符号）
# ./build.sh test     编译并运行核心逻辑单测
# ./build.sh icon     由 src/res/*.svg 重新生成 app.ico、filetype.ico，并出预览图（含界面图标）到 build/release/
# Windows（Git Bash）上直接用 Windows 版 llvm-mingw 编译；Linux 上交叉编译（单测要在 Windows 上跑）。
set -euo pipefail
cd "$(dirname "$0")"
export PATH="$HOME/.local/bin:$PATH"

mode="${1:-release}"
case "$mode" in
  release|debug|test|icon)
    cfg=$([ "$mode" = debug ] && echo debug || echo release)
    type=$([ "$cfg" = debug ] && echo Debug || echo Release)
    dir="build/$cfg"
    if [ ! -f "$dir/CMakeCache.txt" ]; then
      cmake -S . -B "$dir" -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/llvm-mingw.cmake -DCMAKE_BUILD_TYPE="$type" >/dev/null
    fi
    if [ "$mode" = icon ]; then
      cmake --build "$dir" --target make_icon icon_sheet
      "$dir/make_icon.exe" src/res/app.ico "$dir/icon-preview.png" src/res/app-icon-small.svg src/res/app-icon.svg 48
      "$dir/make_icon.exe" src/res/filetype.ico "$dir/filetype-preview.png" src/res/filetype-small.svg src/res/filetype-large.svg 40
      "$dir/icon_sheet.exe" "$dir/ui-icons.png" src/res/ui/*.svg
    elif [ "$mode" = test ]; then
      cmake --build "$dir" --target test_core
      "$dir/test_core.exe"
    else
      cmake --build "$dir" --target Flux
      ls -l "$dir/Flux.exe"
    fi
    ;;
  *) echo "usage: $0 [release|debug|test|icon]"; exit 2 ;;
esac
