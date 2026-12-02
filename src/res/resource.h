// 资源 ID（app.rc 与代码共用）
#pragma once

#define IDI_APP 1        // 软件图标（app-icon*.svg → app.ico，./build.sh icon）
#define IDI_FILETYPE 2   // 视频文件类型图标（filetype-*.svg → filetype.ico），文件关联用

// 界面图标（SVG，24×24 viewBox，src/res/ui/）
#define IDR_UI_PLAY 101
#define IDR_UI_PAUSE 102
#define IDR_UI_VOLUME_HIGH 103
#define IDR_UI_VOLUME_LOW 104
#define IDR_UI_VOLUME_MUTE 105
#define IDR_UI_FULLSCREEN 106
#define IDR_UI_FULLSCREEN_EXIT 107
#define IDR_UI_OPEN 108
#define IDR_UI_MINIMIZE 110
#define IDR_UI_CLOSE 111
