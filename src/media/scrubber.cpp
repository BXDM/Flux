#include "media/scrubber.h"

#include "trace.h"

namespace fx {

void Scrubber::start(const std::wstring& path, const AVCodecParameters* par, const MediaInfo& info) {
    par_ = avcodec_parameters_alloc();
    avcodec_parameters_copy(par_, par);
    info_ = info;
    th_ = std::thread([this, path] { run(path); });
}

void Scrubber::stop() {
    abort_ = true;
    reqCv_.notify_all();
    if (th_.joinable()) th_.join();
    {
        std::lock_guard lk(outMu_);
        out_ = Result{};
    }
    last_.reset();
    cache_.clear();
    dec_.close();
    av_packet_free(&pkt_);
    closeInput(&fmt_);
    avcodec_parameters_free(&par_);
}

void Scrubber::request(double sec, ScrubMode mode) {
    dragOver_ = false;
    {
        std::lock_guard lk(reqMu_);
        req_ = Req{sec, mode, ++gen_, nowMs()};
    }
    reqCv_.notify_all();
}

void Scrubber::cancel() {
    {
        std::lock_guard lk(reqMu_);
        Req r = req_;
        r.gen = ++gen_;
        r.cancel = true;
        req_ = r;
    }
    reqCv_.notify_all();
}

void Scrubber::resetShown() {
    resetShown_ = true;
    dragOver_ = true;
}

bool Scrubber::takeNewer(Req* r) {
    if (gen_ == r->gen) return false;
    std::lock_guard lk(reqMu_);
    if (req_.gen == r->gen) return false;
    *r = req_;
    return true;
}

void Scrubber::run(std::wstring path) {
    // 网络盘：开播时不开第二个连接（会和播放管线抢带宽、拖慢首帧）。1.5 秒后在后台打开，
    // 或者用户更早就拖了，那就立即打开
    if (isNetworkPath(path)) {
        std::unique_lock lk(reqMu_);
        reqCv_.wait_for(lk, std::chrono::milliseconds(1500), [&] { return abort_ || req_.gen > 0; });
        if (abort_) return;
    }
    double t0 = nowMs();
    std::string err;
    fmt_ = openInput(path, &abort_, false, &err, true);
    if (!fmt_ || info_.vidx < 0 || unsigned(info_.vidx) >= fmt_->nb_streams) {
        trace(L"scrubber: open failed %hs", err.c_str());
        return;
    }
    for (unsigned i = 0; i < fmt_->nb_streams; ++i)
        if (int(i) != info_.vidx) fmt_->streams[i]->discard = AVDISCARD_ALL;
    pkt_ = av_packet_alloc();
    // Matroska / WebM 的关键帧索引（Cues）第一次 seek 时才读进来：先 seek 一次，再刷新索引
    av_seek_frame(fmt_, info_.vidx, secToTs(info_.startTime, info_.vtb), AVSEEK_FLAG_BACKWARD);
    refreshKeys();
    trace(L"scrubber ready %.1f ms, %zu keyframes", nowMs() - t0, info_.keys.size());

    uint64_t handled = 0;
    bool decoderOpen = false;
    double lastWork = nowMs();
    auto pending = [&] { return abort_ || req_.gen > handled; };
    while (!abort_) {
        Req r;
        {
            std::unique_lock lk(reqMu_);
            if (decoderOpen) {
                // 拖动结束 2 秒后释放解码器和缓存（4K 时解码器纹理池要几百 MB），下次拖动再建
                if (!reqCv_.wait_for(lk, std::chrono::milliseconds(500), pending)) {
                    lk.unlock();
                    if (dragOver_ && nowMs() - lastWork > 2000) {
                        releaseDecoder();
                        decoderOpen = false;
                    }
                    continue;
                }
            } else {
                reqCv_.wait(lk, pending);
            }
            if (abort_) break;
            r = req_;
        }
        if (!decoderOpen) {
            double td = nowMs();
            if (!dec_.open(par_, info_.vtb, gpu_, true, 5)) {
                trace(L"scrubber: decoder open failed");
                return;
            }
            decoderOpen = true;
            trace(L"scrubber decoder open %.1f ms", nowMs() - td);
        }
        if (resetShown_.exchange(false)) shownTs_ = KeyIndex::kNone;
        handle(r);  // 中途接手了更新的请求时 r 会被换成新的
        handled = std::max(handled, r.gen);
        lastWork = nowMs();
    }
}

void Scrubber::refreshKeys() {
    AVStream* st = fmt_->streams[info_.vidx];
    int n = avformat_index_get_entries_count(st);
    if (size_t(n) > info_.keys.size()) {
        std::vector<int64_t> keys;
        for (int i = 0; i < n; ++i) {
            const AVIndexEntry* e = avformat_index_get_entry(st, i);
            if (e && (e->flags & AVINDEX_KEYFRAME)) keys.push_back(e->timestamp);
        }
        info_.keys.assign(std::move(keys));
    }
    // 只有一两个条目的“索引”对长片没用（多半是还没读到），当作没有索引：每次直接按时间 seek
    if (info_.keys.size() <= 1 && info_.duration > 5) info_.keys.assign({});
}

void Scrubber::releaseDecoder() {
    {
        std::lock_guard lk(outMu_);
        out_.frame.reset();
    }
    last_.reset();
    cache_.clear();
    dec_.close();
    gpu_->trim();
    pos_ = ScrubDecoderPos{};
    shownTs_ = KeyIndex::kNone;
    trace(L"scrubber idle: decoder and cache released");
}

bool Scrubber::seekTo(int64_t ts) {
    int r = avformat_seek_file(fmt_, info_.vidx, INT64_MIN, ts, ts, 0);
    if (r < 0) r = av_seek_frame(fmt_, info_.vidx, ts, AVSEEK_FLAG_BACKWARD);
    dec_.flush();
    eof_ = false;
    last_.reset();
    pos_ = ScrubDecoderPos{r >= 0, KeyIndex::kNone, KeyIndex::kNone};
    return r >= 0;
}

bool Scrubber::decodeOne(VFramePtr* out) {
    for (;;) {
        int r = dec_.receive(out);
        if (r == 0) return true;
        if (r != AVERROR(EAGAIN) || abort_) return false;
        if (eof_) return false;
        r = av_read_frame(fmt_, pkt_);
        if (r < 0) {
            eof_ = true;
            dec_.send(nullptr);  // 排空解码器里剩下的帧
            continue;
        }
        if (pkt_->stream_index == info_.vidx) {
            dec_.setSkipNonRef(skipBefore_ != KeyIndex::kNone && pkt_->pts != AV_NOPTS_VALUE && pkt_->pts < skipBefore_);
            dec_.send(pkt_);
        }
        av_packet_unref(pkt_);
    }
}

void Scrubber::publish(const VFramePtr& f, const Req& r, Kind k, int decoded) {
    if (!f) return;
    {
        std::lock_guard lk(outMu_);
        out_ = Result{f, r.gen, k, r.at, nowMs(), decoded};
    }
    shownTs_ = f->ts;
    if (onWake_) onWake_();
}

void Scrubber::cacheKey(int64_t key, const VFramePtr& f) {
    if (key == KeyIndex::kNone || cache_.contains(key)) return;
    if (VFramePtr c = copyFrame(*f, *gpu_)) {
        size_t b = c->bytes();
        cache_.put(key, std::move(c), b);
    }
}

void Scrubber::handle(Req& r) {
    if (r.cancel) return;
    const AVRational tb = info_.vtb;
    int64_t target = secToTs(r.sec, tb);
    auto probe = [](int64_t key, void* ctx) { return static_cast<Scrubber*>(ctx)->cache_.contains(key); };
    // 屏上帧的下一帧：屏上是 last_ 之前那帧时，last_ 就是它的下一帧
    int64_t shownNext = (last_ && shownTs_ != KeyIndex::kNone && last_->ts > shownTs_) ? last_->ts : KeyIndex::kNone;
    const int64_t maxGap = preciseMaxGap(msPerFrame_, info_.fps, av_q2d(tb));
    ScrubDecision d = decideScrub(info_.keys, pos_, ScrubQuery{target, r.mode, shownTs_, shownNext, maxGap}, probe, this);
    // 目标前两帧以外的非参考帧（B 帧）不用解：它们不出图，也不被别的帧参考
    const int64_t twoFrames = info_.fps > 0 ? secToTs(2.0 / info_.fps, tb) : 0;

    switch (d.action) {
    case ScrubAction::None:
        return;
    case ScrubAction::ShowCached:
        publish(*cache_.get(d.key), r, Kind::Cached, 0);
        return;
    case ScrubAction::SeekKey: {
        skipBefore_ = KeyIndex::kNone;
        seekTo(d.key != KeyIndex::kNone ? d.key : target);
        VFramePtr f;
        if (!decodeOne(&f)) return;
        pos_.key = d.key != KeyIndex::kNone ? d.key : f->ts;
        pos_.last = f->ts;
        last_ = f;
        cacheKey(pos_.key, f);
        publish(f, r, Kind::Key, 1);
        return;
    }
    case ScrubAction::ContinueForward:
    case ScrubAction::SeekAndDecode:
        break;
    }

    if (d.showCachedFirst) publish(*cache_.get(d.key), r, Kind::Intermediate, 0);
    VFramePtr prev;
    if (d.action == ScrubAction::SeekAndDecode) {
        seekTo(d.key != KeyIndex::kNone ? d.key : target);
        pos_.key = d.key;
    } else {
        prev = last_;
    }
    skipBefore_ = target - twoFrames;
    int decoded = 0;
    for (;;) {
        if (abort_) return;
        Req nr = r;
        if (takeNewer(&nr)) {
            int64_t nt = secToTs(nr.sec, tb);
            const bool sameGop = info_.keys.empty() ? false : info_.keys.floor(nt) == pos_.key;
            if (!nr.cancel && nr.mode != ScrubMode::Fast && sameGop && (pos_.last == KeyIndex::kNone || pos_.last <= nt)) {
                r = nr;  // 新目标还在同一 GOP 前方：接着解，不重新 seek
                target = nt;
                skipBefore_ = target - twoFrames;
                ++superseded;
            } else {
                ++superseded;
                return;  // 交给外层按最新请求重新决策
            }
        }
        if (prev && prev->ts == target) {
            publish(prev, r, Kind::Precise, decoded);
            return;
        }
        VFramePtr f;
        const double td = nowMs();
        if (!decodeOne(&f)) {
            if (prev) publish(prev, r, Kind::Precise, decoded);
            return;
        }
        ++decoded;
        if (decoded > 1) msPerFrame_ = msPerFrame_ * 0.8 + (nowMs() - td) * 0.2;  // 第一帧含 seek，不计
        if (pos_.key == KeyIndex::kNone) pos_.key = f->ts;  // 没有索引：第一帧就是关键帧
        pos_.last = f->ts;
        last_ = f;
        if (decoded == 1 && d.action == ScrubAction::SeekAndDecode) cacheKey(pos_.key, f);
        if (f->ts > target) {  // 越过目标：上一帧就是目标帧
            publish(prev ? prev : f, r, Kind::Precise, decoded);
            return;
        }
        if (f->ts == target) {
            publish(f, r, Kind::Precise, decoded);
            return;
        }
        // 中途解出的帧不贴出来：长 GOP 里一帧帧往前贴，看起来就像在快进。屏上保持关键帧，解到目标一次跳过去
        prev = f;
    }
}

}  // namespace fx
