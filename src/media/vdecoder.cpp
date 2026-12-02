#include "media/vdecoder.h"

#include <algorithm>
#include <thread>

#include "trace.h"

namespace fx {

AVPixelFormat VideoDecoder::getFormat(AVCodecContext* c, const AVPixelFormat* fmts) {
    auto* self = static_cast<VideoDecoder*>(c->opaque);
    if (self->hwWanted_) {
        for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
            if (*p == AV_PIX_FMT_D3D11) {
                self->hwActive_ = true;
                return *p;
            }
    }
    // 硬解不支持这个码流（或硬件初始化失败后 FFmpeg 再次询问）：选第一个软件格式
    self->hwActive_ = false;
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(*p);
        if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL)) return *p;
    }
    return AV_PIX_FMT_NONE;
}

bool VideoDecoder::open(const AVCodecParameters* par, AVRational tb, Gpu* gpu, bool allowHw, int extraFrames) {
    close();
    gpu_ = gpu;
    tb_ = tb;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    // AV1 默认会选 libdav1d（纯软解）；要硬解得用 FFmpeg 自带的 av1 解码器（D3D11VA 走它）
    if (par->codec_id == AV_CODEC_ID_AV1 && allowHw && gpu && gpu->videoSupport)
        if (const AVCodec* native = avcodec_find_decoder_by_name("av1")) codec = native;
    if (!codec) return false;
    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_ || avcodec_parameters_to_context(ctx_, par) < 0) return false;
    ctx_->pkt_timebase = tb;
    ctx_->opaque = this;
    ctx_->get_format = getFormat;

    hwWanted_ = false;
    if (allowHw && gpu && gpu->videoSupport) {
        bool hasD3d11 = false;
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
            if (!cfg) break;
            if (cfg->device_type == AV_HWDEVICE_TYPE_D3D11VA && (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                hasD3d11 = true;
        }
        if (hasD3d11) {
            hwDevice_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
            auto* dc = reinterpret_cast<AVHWDeviceContext*>(hwDevice_->data);
            auto* d3d = static_cast<AVD3D11VADeviceContext*>(dc->hwctx);
            d3d->device = gpu->device.Get();
            d3d->device->AddRef();  // FFmpeg 释放时会 Release
            d3d->lock = Gpu::lockFn;
            d3d->unlock = Gpu::unlockFn;
            d3d->lock_ctx = gpu;
            if (av_hwdevice_ctx_init(hwDevice_) >= 0) {
                ctx_->hw_device_ctx = av_buffer_ref(hwDevice_);
                ctx_->extra_hw_frames = extraFrames;
                hwWanted_ = true;
            } else {
                av_buffer_unref(&hwDevice_);
            }
        }
    }
    if (!hwWanted_) {
        ctx_->thread_count = int(std::min(16u, std::max(1u, std::thread::hardware_concurrency())));
        ctx_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    }
    int r = avcodec_open2(ctx_, codec, nullptr);
    if (r < 0) {
        trace(L"avcodec_open2 failed: %hs", averr(r).c_str());
        return false;
    }
    frame_ = av_frame_alloc();
    return true;
}

void VideoDecoder::close() {
    avcodec_free_context(&ctx_);
    av_buffer_unref(&hwDevice_);
    av_frame_free(&frame_);
    sws_freeContext(sws_);
    sws_ = nullptr;
    hwActive_ = false;
}

int VideoDecoder::receive(VFramePtr* out) {
    int r = avcodec_receive_frame(ctx_, frame_);
    if (r < 0) return r;
    *out = wrapFrame(frame_, tb_, *gpu_, &sws_);
    av_frame_unref(frame_);
    return *out ? 0 : AVERROR(EAGAIN);  // 包装失败（极少见）就当这帧没出
}

// ---------------------------------------------------------------------------

static void fillCommon(VideoFrame& v, const AVFrame* f, AVRational tb) {
    v.w = f->width;
    v.h = f->height;
    v.sar = f->sample_aspect_ratio.num > 0 ? f->sample_aspect_ratio : AVRational{1, 1};
    v.space = f->colorspace;
    v.range = f->color_range;
    v.primaries = f->color_primaries;
    v.trc = f->color_trc;
    v.ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
    v.pts = tsToSec(v.ts, tb);
    v.dur = f->duration > 0 ? tsToSec(f->duration, tb) : 0;
    v.key = (f->flags & AV_FRAME_FLAG_KEY) != 0;
}

VFramePtr wrapFrame(AVFrame* src, AVRational tb, Gpu& gpu, SwsContext** sws) {
    auto v = std::make_shared<VideoFrame>();
    fillCommon(*v, src, tb);
    if (src->format == AV_PIX_FMT_D3D11) {
        v->tex = reinterpret_cast<ID3D11Texture2D*>(src->data[0]);
        v->slice = UINT(reinterpret_cast<intptr_t>(src->data[1]));
        D3D11_TEXTURE2D_DESC d;
        v->tex->GetDesc(&d);
        v->fmt = d.Format;
        v->av = av_frame_alloc();
        av_frame_move_ref(v->av, src);
        return v;
    }

    // 软解：转 NV12（宽高取偶数），整块内存一次建成纹理（NV12 初始数据要求 Y、UV 两个平面连续存放）
    const int w = src->width & ~1, h = src->height & ~1;
    if (w <= 0 || h <= 0) return nullptr;
    *sws = sws_getCachedContext(*sws, src->width, src->height, AVPixelFormat(src->format), w, h, AV_PIX_FMT_NV12,
                                SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!*sws) return nullptr;
    const int pitch = (w + 63) & ~63;
    std::unique_ptr<uint8_t[]> buf(new uint8_t[size_t(pitch) * h * 3 / 2]);
    uint8_t* dst[4] = {buf.get(), buf.get() + size_t(pitch) * h, nullptr, nullptr};
    int dstStride[4] = {pitch, pitch, 0, 0};
    sws_scale(*sws, src->data, src->linesize, 0, src->height, dst, dstStride);

    D3D11_TEXTURE2D_DESC d{};
    d.Width = UINT(w);
    d.Height = UINT(h);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_NV12;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{buf.get(), UINT(pitch), 0};
    if (FAILED(gpu.device->CreateTexture2D(&d, &init, &v->tex))) return nullptr;
    v->w = w;
    v->h = h;
    v->fmt = DXGI_FORMAT_NV12;
    return v;
}

VFramePtr copyFrame(const VideoFrame& f, Gpu& gpu) {
    if (!f.tex) return nullptr;
    D3D11_TEXTURE2D_DESC d;
    f.tex->GetDesc(&d);
    if (d.ArraySize == 1 && !f.av) {  // 已经是自有纹理（软解），不可变，直接共用
        auto v = std::make_shared<VideoFrame>();
        v->tex = f.tex;
        v->slice = 0;
        v->w = f.w, v->h = f.h, v->sar = f.sar, v->fmt = f.fmt;
        v->space = f.space, v->range = f.range, v->primaries = f.primaries, v->trc = f.trc;
        v->ts = f.ts, v->pts = f.pts, v->dur = f.dur, v->key = f.key;
        return v;
    }
    D3D11_TEXTURE2D_DESC nd{};
    nd.Width = d.Width;
    nd.Height = d.Height;
    nd.MipLevels = 1;
    nd.ArraySize = 1;
    nd.Format = d.Format;
    nd.SampleDesc.Count = 1;
    nd.Usage = D3D11_USAGE_DEFAULT;
    auto v = std::make_shared<VideoFrame>();
    // 视频处理器输入视图对绑定标志的要求因驱动而异：依次尝试
    for (UINT bind : {UINT(D3D11_BIND_SHADER_RESOURCE), UINT(D3D11_BIND_DECODER), 0u}) {
        nd.BindFlags = bind;
        if (SUCCEEDED(gpu.device->CreateTexture2D(&nd, nullptr, &v->tex))) break;
    }
    if (!v->tex) return nullptr;
    {
        std::lock_guard lk(gpu.mu);
        gpu.context->CopySubresourceRegion(v->tex.Get(), 0, 0, 0, 0, f.tex.Get(), f.slice, nullptr);
    }
    v->w = f.w, v->h = f.h, v->sar = f.sar, v->fmt = f.fmt;
    v->space = f.space, v->range = f.range, v->primaries = f.primaries, v->trc = f.trc;
    v->ts = f.ts, v->pts = f.pts, v->dur = f.dur, v->key = f.key;
    return v;
}

}  // namespace fx
