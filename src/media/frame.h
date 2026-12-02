// 一帧可显示的视频：GPU 纹理（NV12 / P010）+ 时间戳 + 色彩信息。
// 硬解帧直接引用解码器纹理池里的一个切片（持有 AVFrame 引用让它不被回收），全程不经过 CPU；
// 软解帧转成 NV12 后建一张自有纹理。
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <memory>

#include "common.h"
#include "media/ffmpeg.h"
#include "media/gpu.h"

namespace fx {

struct VideoFrame {
    AVFrame* av = nullptr;            // 硬解帧的引用（自有纹理时为空）
    ComPtr<ID3D11Texture2D> tex;
    UINT slice = 0;                   // 纹理数组切片
    int w = 0, h = 0;                 // 显示尺寸（解码纹理可能按 16/128 对齐得更大）
    AVRational sar{1, 1};
    DXGI_FORMAT fmt = DXGI_FORMAT_NV12;
    AVColorSpace space = AVCOL_SPC_UNSPECIFIED;
    AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
    AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;
    int64_t ts = AV_NOPTS_VALUE;      // 流时基时间戳
    double pts = 0;                   // 秒
    double dur = 0;                   // 秒（估计）
    int serial = 0;                   // 播放管线的 seek 序号
    uint64_t gen = 0;                 // 拖动请求序号（拖动帧才有）
    bool key = false;

    VideoFrame() = default;
    VideoFrame(const VideoFrame&) = delete;
    VideoFrame& operator=(const VideoFrame&) = delete;
    ~VideoFrame() { av_frame_free(&av); }

    size_t bytes() const {
        D3D11_TEXTURE2D_DESC d{};
        if (tex) tex->GetDesc(&d);
        size_t px = size_t(d.Width) * d.Height * d.ArraySize;
        return fmt == DXGI_FORMAT_P010 ? px * 3 : px * 3 / 2;  // 4:2:0，P010 每分量 2 字节
    }
};

using VFramePtr = std::shared_ptr<VideoFrame>;

// 把解码器输出（硬解 D3D11 或软解）包装成 VideoFrame。软解帧需要 sws 转 NV12（*sws 由调用方持有、复用）。
// 失败返回空。src 的引用被移走。
VFramePtr wrapFrame(AVFrame* src, AVRational tb, Gpu& gpu, SwsContext** sws);

// 拷贝一份独立的 GPU 纹理（GPU → GPU，不经 CPU），用于缓存：不占解码器纹理池。
VFramePtr copyFrame(const VideoFrame& f, Gpu& gpu);

}  // namespace fx
