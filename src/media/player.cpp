#include "media/player.h"

#include <algorithm>
#include <cmath>
#include <future>

#include "trace.h"

namespace fx {

double secondsNow() { return nowMs() / 1000.0; }

void Player::open(const std::wstring& path, bool startPaused) {
    network_ = isNetworkUrl(path);
    paused_ = startPaused;
    clock_.setPaused(startPaused, secondsNow());
    loadTh_ = std::thread([this, path] { load(path); });
}

void Player::stop() {
    abort_ = true;
    vq_.abort();
    aq_.abort();
    fq_.abort();
    ring_.abort();
    demuxCv_.notify_all();
    if (loadTh_.joinable()) loadTh_.join();
    if (demuxTh_.joinable()) demuxTh_.join();
    if (videoTh_.joinable()) videoTh_.join();
    if (audioTh_.joinable()) audioTh_.join();
    aout_.close();
    {
        std::lock_guard lk(curMu_);
        cur_.reset();
    }
    vdec_.close();
    avcodec_free_context(&adec_);
    swr_free(&swr_);
    avformat_close_input(&fmt_);
}

void Player::load(std::wstring path) {
    double t0 = nowMs();
    std::string err;
    fmt_ = openInput(path, &abort_, true, &err);
    if (!fmt_) {
        trace(L"open failed: %hs", err.c_str());
        if (!abort_ && cb_.onError) cb_.onError(err);
        return;
    }
    info_ = describe(fmt_);
    trace(L"open+probe %.1f ms: video #%d %hs %dx%d %.3f fps, audio #%d %hs, %.1f s, %zu keyframes", nowMs() - t0,
          info_.vidx, info_.vcodec.c_str(), info_.w, info_.h, info_.fps, info_.aidx, info_.acodec.c_str(),
          info_.duration, info_.keys.size());
    infoReady_ = true;
    if (cb_.onInfo) cb_.onInfo();
    if (info_.vidx < 0 && info_.aidx < 0) {
        if (cb_.onError) cb_.onError("no playable stream");
        return;
    }
    for (unsigned i = 0; i < fmt_->nb_streams; ++i)
        if (int(i) != info_.vidx && int(i) != info_.aidx) fmt_->streams[i]->discard = AVDISCARD_ALL;

    // 音频解码器和 WASAPI 初始化（冷启动要上百毫秒）在后台做，不挡视频开播：
    // 视频先出画面、时钟先由视频驱动；音频就绪后从当前时钟位置接上（见 audioLoop 里的对齐）
    auto audioInit = std::async(std::launch::async, [this] {
        if (info_.aidx < 0) return false;
        double ta = nowMs();
        const AVCodecParameters* par = fmt_->streams[info_.aidx]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        if (!codec) return false;
        adec_ = avcodec_alloc_context3(codec);
        if (avcodec_parameters_to_context(adec_, par) < 0) return false;
        adec_->pkt_timebase = info_.atb;
        if (avcodec_open2(adec_, codec, nullptr) < 0) return false;
        if (!aout_.open(&ring_, &clock_, secondsNow, [this] { return info_.vidx < 0 || hasCurrentFrame(); }))
            return false;
        ring_.configure(aout_.rate(), aout_.channels());
        aout_.setPaused(paused_);
        trace(L"audio ready %.1f ms", nowMs() - ta);
        return true;
    });

    if (info_.vidx >= 0) {
        WaitForSingleObject(gpuReady_, INFINITE);
        double tv = nowMs();
        // 纹理池余量：帧队列（3）+ 屏上一帧 + 渲染中一帧
        if (!vdec_.open(fmt_->streams[info_.vidx]->codecpar, info_.vtb, gpu_, true, 3 + 2)) {
            trace(L"video decoder open failed");
            info_.vidx = -1;
        } else {
            trace(L"video decoder %hs ready %.1f ms (hw requested: %d)", vdec_.codecName(), nowMs() - tv,
                  gpu_->videoSupport ? 1 : 0);
        }
    }
    if (abort_) return;
    haveAudio_ = info_.aidx >= 0;  // 先假定有音频，解封装照常把音频包排进队列
    demuxTh_ = std::thread([this] { demuxLoop(); });
    if (info_.vidx >= 0) videoTh_ = std::thread([this] { videoLoop(); });
    ready_ = true;
    trace(L"player ready %.1f ms after open start", nowMs() - t0);
    if (cb_.onReady) cb_.onReady();

    if (audioInit.get()) {
        if (!abort_) audioTh_ = std::thread([this] { audioLoop(); });
    } else if (info_.aidx >= 0) {
        haveAudio_ = false;
        fmt_->streams[info_.aidx]->discard = AVDISCARD_ALL;
        aq_.flush(serial_, -1e18);
        trace(L"audio unavailable, playing video only");
    }
}

void Player::demuxLoop() {
    AVPacket* pkt = av_packet_alloc();
    while (!abort_) {
        {
            std::unique_lock lk(seekMu_);
            if (seekPending_) {
                double target = seekTarget_;
                bool exact = seekExact_;
                int pauseAfter = seekPauseAfter_;
                seekPending_ = false;
                lk.unlock();
                double t0 = nowMs();
                int64_t ts = int64_t(target * AV_TIME_BASE);
                int r = avformat_seek_file(fmt_, -1, INT64_MIN, ts, ts, 0);
                if (r < 0) r = avformat_seek_file(fmt_, -1, INT64_MIN, ts, INT64_MAX, 0);
                int s = ++serial_;
                double trim = exact ? target : -1e18;
                vq_.flush(s, trim);
                aq_.flush(s, trim);
                fq_.setSerial(s);
                ring_.setSerial(s);
                clock_.invalidate();
                if (haveAudio_) aout_.flush();
                eof_ = false;
                ended_ = false;
                trace(L"seek %.3f s (%ls) serial %d: avformat_seek_file %.1f ms%hs", target, exact ? L"exact" : L"key",
                      s, nowMs() - t0, r < 0 ? " FAILED" : "");
                if (pauseAfter >= 0) setPaused(pauseAfter != 0);
                wake();
                continue;
            }
            // 背压：队列够多就等（seek / 退出时被唤醒）
            // 本地文件读得快，队列里放 1 秒就够；网络流提前缓存最多 60 秒（256 MB 封顶），扛网络抖动
            const double ahead = network_ ? 60.0 : 1.0;
            const size_t maxBytes = network_ ? (256u << 20) : (64u << 20);
            const bool vFull = info_.vidx < 0 || (vq_.count() > 30 && tsToSec(vq_.duration(), info_.vtb) > ahead);
            const bool aFull = !haveAudio_ || (aq_.count() > 30 && tsToSec(aq_.duration(), info_.atb) > ahead);
            if (eof_ || vq_.bytes() + aq_.bytes() > maxBytes || (vFull && aFull)) {
                demuxCv_.wait_for(lk, std::chrono::milliseconds(eof_ ? 50 : 5));
                continue;
            }
        }
        int r = av_read_frame(fmt_, pkt);
        if (r < 0) {
            if (abort_) break;
            if (r == AVERROR_EOF || avio_feof(fmt_->pb)) {
                if (info_.vidx >= 0) vq_.put(nullptr);
                if (haveAudio_) aq_.put(nullptr);
                eof_ = true;
                trace(L"demux: end of stream");
            } else {
                Sleep(10);
            }
            continue;
        }
        if (pkt->stream_index == info_.vidx || (haveAudio_ && pkt->stream_index == info_.aidx)) {
            AVPacket* p = av_packet_alloc();
            av_packet_move_ref(p, pkt);
            (p->stream_index == info_.vidx ? vq_ : aq_).put(p);
        } else {
            av_packet_unref(pkt);
        }
    }
    av_packet_free(&pkt);
}

void Player::videoLoop() {
    int decSerial = -1;
    double trim = -1e18;
    const double halfFrame = info_.fps > 0 ? 0.5 / info_.fps : 0.005;
    PacketQueue::Item it;
    while (vq_.get(&it)) {
        if (it.serial != decSerial) {
            vdec_.flush();
            decSerial = it.serial;
            trim = it.trim;
        }
        if (it.serial != serial_) {  // flush 之前取出的旧包
            av_packet_free(&it.pkt);
            continue;
        }
        auto drain = [&] {
            for (;;) {
                VFramePtr f;
                int r = vdec_.receive(&f);
                if (r == AVERROR_EOF) {
                    videoDrainedSerial_ = decSerial;
                    wake();
                    return;
                }
                if (r < 0) return;
                if (f->pts < trim - halfFrame) continue;  // 精确 seek：目标之前的帧不显示
                f->serial = decSerial;
                if (fq_.push(std::move(f))) wake();
                if (abort_ || decSerial != serial_) return;
            }
        };
        // 精确 seek：目标前两帧以外的非参考帧（B 帧）不用解
        vdec_.setSkipNonRef(it.pkt && it.pkt->pts != AV_NOPTS_VALUE &&
                            tsToSec(it.pkt->pts, info_.vtb) < trim - 4 * halfFrame);
        for (int tries = 0; tries < 100; ++tries) {
            int r = vdec_.send(it.pkt);
            drain();
            if (r != AVERROR(EAGAIN)) break;
        }
        av_packet_free(&it.pkt);
    }
}

void Player::audioLoop() {
    int decSerial = -1;
    double trim = -1e18;
    AVFrame* fr = av_frame_alloc();
    const int outRate = ring_.rate(), outCh = ring_.channels();
    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, outCh);
    int inRate = 0, inFmt = -1;
    AVChannelLayout inLayout{};
    double nextPts = 0;
    PacketQueue::Item it;
    while (aq_.get(&it)) {
        if (it.serial != decSerial) {
            avcodec_flush_buffers(adec_);
            swr_free(&swr_);  // 丢掉重采样器里缓存的旧样本
            decSerial = it.serial;
            trim = it.trim;
        }
        if (it.serial != serial_) {
            av_packet_free(&it.pkt);
            continue;
        }
        avcodec_send_packet(adec_, it.pkt);
        av_packet_free(&it.pkt);
        while (avcodec_receive_frame(adec_, fr) >= 0) {
            if (!swr_ || fr->sample_rate != inRate || fr->format != inFmt ||
                av_channel_layout_compare(&fr->ch_layout, &inLayout) != 0) {
                swr_free(&swr_);
                if (swr_alloc_set_opts2(&swr_, &outLayout, AV_SAMPLE_FMT_FLT, outRate, &fr->ch_layout,
                                        AVSampleFormat(fr->format), fr->sample_rate, 0, nullptr) < 0 ||
                    swr_init(swr_) < 0) {
                    swr_free(&swr_);
                    av_frame_unref(fr);
                    continue;
                }
                inRate = fr->sample_rate;
                inFmt = fr->format;
                av_channel_layout_uninit(&inLayout);
                av_channel_layout_copy(&inLayout, &fr->ch_layout);
            }
            int64_t ts = fr->best_effort_timestamp;
            double pts = ts != AV_NOPTS_VALUE ? tsToSec(ts, info_.atb) : nextPts;
            int cap = swr_get_out_samples(swr_, fr->nb_samples);
            AudioRing::Chunk c;
            c.s.resize(size_t(cap) * size_t(outCh));
            uint8_t* out = reinterpret_cast<uint8_t*>(c.s.data());
            int n = swr_convert(swr_, &out, cap, const_cast<const uint8_t**>(fr->extended_data), fr->nb_samples);
            av_frame_unref(fr);
            if (n <= 0) continue;
            c.s.resize(size_t(n) * size_t(outCh));
            nextPts = pts + double(n) / outRate;
            // 精确 seek 的目标；以及时钟已经由视频带着走了（音频晚就绪 / 解码落后）时，对齐到时钟当前位置
            double from = trim;
            if (!paused_) {
                double c = clock_.get(secondsNow());
                if (!std::isnan(c)) from = std::max(from, c);
            }
            if (nextPts <= from) continue;  // 整块已经过时
            if (pts < from) {               // 切掉过时的部分
                size_t cut = size_t((from - pts) * outRate) * size_t(outCh);
                c.s.erase(c.s.begin(), c.s.begin() + std::min(cut, c.s.size()));
                pts = from;
            }
            c.pts = pts;
            c.serial = decSerial;
            ring_.push(std::move(c), 0.3);
            if (abort_ || decSerial != serial_) break;
        }
    }
    av_channel_layout_uninit(&inLayout);
    av_channel_layout_uninit(&outLayout);
    av_frame_free(&fr);
}

double Player::bufferedAhead() const {
    if (info_.vidx >= 0) return tsToSec(vq_.duration(), info_.vtb);
    return haveAudio_ ? tsToSec(aq_.duration(), info_.atb) : 0.0;
}

void Player::setPaused(bool p) {
    if (!p && ended_) {  // 播完后再按播放：从头开始
        ended_ = false;
        seek(info_.startTime, true);
    }
    paused_ = p;
    buffering_ = false;  // 暂停 / 继续都重新判断要不要缓冲
    clock_.setPaused(p, secondsNow());
    if (haveAudio_) aout_.setPaused(p);
    wake();
}

void Player::seek(double sec, bool exact, int pauseAfter) {
    if (info_.duration > 0) sec = std::clamp(sec, info_.startTime, info_.startTime + info_.duration);
    {
        std::lock_guard lk(seekMu_);
        seekPending_ = true;
        seekTarget_ = sec;
        seekExact_ = exact;
        seekPauseAfter_ = pauseAfter;
    }
    demuxCv_.notify_all();
}

double Player::position(double nowSec) const {
    double t = clock_.get(nowSec);
    if (!std::isnan(t)) return t;
    std::lock_guard lk(curMu_);
    return cur_ ? cur_->pts : info_.startTime;
}

bool Player::hasCurrentFrame() const {
    std::lock_guard lk(curMu_);
    return cur_ && cur_->serial == serial_;
}

VFramePtr Player::pick(double now, double vsync, bool* changed) {
    *changed = false;
    const int s = serial_;
    std::lock_guard lk(curMu_);
    bool queueEmpty = fq_.with([&](std::deque<VFramePtr>& q, auto& pop) {
        while (!q.empty() && q.front()->serial != s) pop.pop();
        if (q.empty()) return true;
        const bool curValid = cur_ && cur_->serial == s;
        if (!curValid) {
            // seek 后 / 开播的第一帧：立即上屏；时钟还没定（无音轨或音频尚未出声）就从这帧开始走
            cur_ = q.front();
            pop.pop();
            *changed = true;
            if (!clock_.valid()) clock_.set(cur_->pts, now);
            return q.empty();
        }
        double t = clock_.get(now);
        if (std::isnan(t)) return false;
        const double due = t + vsync * 0.5;  // 下一次垂直同步时该显示的帧
        int popped = 0;
        while (!q.empty() && q.front()->pts <= due) {
            cur_ = q.front();
            pop.pop();
            ++popped;
        }
        if (popped) {
            *changed = true;
            dropped_ += uint64_t(popped - 1);
        }
        return q.empty();
    });
    // 网络流断粮（帧和包都空了、又没到结尾）：暂停时钟和声音，攒够 2 秒（或读到结尾）再接着播
    if (network_ && !paused_ && cur_ && cur_->serial == s) {
        const bool starving = queueEmpty && vq_.count() == 0 && !eof_ && videoDrainedSerial_ != s;
        if (!buffering_ && starving) {
            buffering_ = true;
            clock_.setPaused(true, now);
            if (haveAudio_) aout_.setPaused(true);
            trace(L"buffering...");
        } else if (buffering_ && (eof_ || tsToSec(vq_.duration(), info_.vtb) >= 2.0)) {
            buffering_ = false;
            clock_.setPaused(false, now);
            if (haveAudio_) aout_.setPaused(false);
            trace(L"buffering done");
        }
    }
    if (queueEmpty && !ended_ && ready_ && videoDrainedSerial_ == s && cur_ && cur_->serial == s && !paused_) {
        ended_ = true;  // 播完：停在最后一帧
        paused_ = true;
        clock_.setPaused(true, now);
        if (haveAudio_) aout_.setPaused(true);
        trace(L"playback ended");
    }
    return cur_;
}

}  // namespace fx
