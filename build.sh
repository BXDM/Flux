#!/usr/bin/env bash
# ./build.sh          Release → build/release/Flux.exe（+ FFmpeg DLL）
# ./build.sh debug    Debug（带符号）
# ./build.sh test     编译并运行核心逻辑单测
# ./build.sh icon     重新生成 app.ico、各格式文件类型图标 src/res/filetypes/，并出预览图到 build/release/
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
      cmake --build "$dir" --target make_icon icon_sheet filetype_icons
      "$dir/make_icon.exe" src/res/app.ico "$dir/icon-preview.png" src/res/app-icon-small.svg src/res/app-icon.svg 48
      mkdir -p src/res/filetypes
      "$dir/filetype_icons.exe" ico B src/res/filetypes
      "$dir/filetype_icons.exe" preview "$dir/filetype-review.png"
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
