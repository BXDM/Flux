// 视频解码器：优先 D3D11VA 硬解（与渲染同一设备，帧留在 GPU），不支持时退回 FFmpeg 多线程软解。
#pragma once

#include "media/ffmpeg.h"
#include "media/frame.h"
#include "media/gpu.h"

namespace fx {

class VideoDecoder {
public:
    ~VideoDecoder() { close(); }
    // extraFrames：解码器纹理池在 FFmpeg 自身需求之外多留的帧数（被播放队列 / 屏幕 / 拖动持有的帧）
    bool open(const AVCodecParameters* par, AVRational tb, Gpu* gpu, bool allowHw, int extraFrames);
    void close();

    int send(const AVPacket* pkt) { return avcodec_send_packet(ctx_, pkt); }
    // 返回 0 = 拿到一帧；AVERROR(EAGAIN) = 需要更多数据；AVERROR_EOF = 已排空
    int receive(VFramePtr* out);
    void flush() {
        if (ctx_) avcodec_flush_buffers(ctx_);
    }

    // 跳过非参考帧（精确 seek 时目标之前的 B 帧不用解）
    void setSkipNonRef(bool on) {
        if (ctx_) ctx_->skip_frame = on ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    }
    bool hw() const { return hwActive_; }  // 第一帧解出之后才确定（FFmpeg 在 get_format 里协商）
    const char* codecName() const { return ctx_ && ctx_->codec ? ctx_->codec->name : "?"; }
    AVRational timeBase() const { return tb_; }

private:
    static AVPixelFormat getFormat(AVCodecContext* c, const AVPixelFormat* fmts);

    AVCodecContext* ctx_ = nullptr;
    AVBufferRef* hwDevice_ = nullptr;
    AVFrame* frame_ = nullptr;
    SwsContext* sws_ = nullptr;
    Gpu* gpu_ = nullptr;
    AVRational tb_{1, 1};
    bool hwActive_ = false;
    bool hwWanted_ = false;
};

}  // namespace fx
