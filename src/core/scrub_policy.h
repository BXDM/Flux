// 拖动预览的决策（纯函数，有单测）。
//
// 请求只有一个槽位，新的覆盖旧的（latest-wins）；拖动线程每次拿到最新请求后调用 decideScrub() 决定怎么做。
// 请求分三档（界面按拖动速度 / 停顿决定）：
//   - Fast（快速拖动）：只要目标所在 GOP 的关键帧。屏上已经是这个 GOP 就什么都不做，
//     缓存有就直接贴缓存，否则 seek 到关键帧、只解出关键帧。
//   - Precise（慢速拖动）：尽量精确。解码器已经在同一 GOP 且没越过目标，就接着往前解（不用重新 seek）；
//     要从关键帧重新解、而关键帧离目标太远（超出 maxGap，解码时间会超过预算）时，先按 Fast 处理，
//     精确帧留到停顿时补。长 GOP 里往回慢拖就是这种情况：否则每个请求都要从头解几百帧，永远做不完。
//   - Exact（按下 / 停顿 / 松手前）：必须精确到目标帧，不计代价。
#pragma once

#include <cstdint>

#include "core/keyindex.h"

namespace fx {

enum class ScrubMode { Fast, Precise, Exact };

struct ScrubDecoderPos {
    bool valid = false;               // 解码器有没有确定的位置（刚打开 / 出错后为 false）
    int64_t key = KeyIndex::kNone;    // 当前所在 GOP 的关键帧
    int64_t last = KeyIndex::kNone;   // 最后解出的一帧
};

enum class ScrubAction {
    None,             // 当前画面已经满足要求
    ShowCached,       // 直接显示缓存的关键帧
    SeekKey,          // seek 到关键帧，只解关键帧
    ContinueForward,  // 不 seek，从当前位置往前解到目标
    SeekAndDecode,    // seek 到关键帧，再往前解到目标
};

struct ScrubDecision {
    ScrubAction action = ScrubAction::None;
    int64_t key = KeyIndex::kNone;  // 目标所在 GOP 的关键帧（索引为空时为 kNone）
    bool showCachedFirst = false;   // 精确解码前先把缓存的关键帧贴上去，解到目标后再换
};

using ScrubCacheProbe = bool (*)(int64_t key, void* ctx);

struct ScrubQuery {
    int64_t target = 0;                   // 请求时间（流时基）
    ScrubMode mode = ScrubMode::Fast;
    int64_t shown = KeyIndex::kNone;      // 屏上正在显示的拖动帧
    int64_t shownNext = KeyIndex::kNone;  // 屏上那帧的下一帧（已知时）：目标落在 [shown, shownNext) 说明屏上就是精确帧
    int64_t maxGap = INT64_MAX;           // Precise 模式下，从关键帧重新解码允许的最大距离（流时基）
};

inline ScrubDecision decideScrub(const KeyIndex& idx, const ScrubDecoderPos& pos, const ScrubQuery& q,
                                 ScrubCacheProbe cached, void* ctx) {
    ScrubDecision d;
    const int64_t target = q.target;
    d.key = idx.floor(target);
    const bool haveIdx = d.key != KeyIndex::kNone;
    const bool shownSameGop = haveIdx && q.shown != KeyIndex::kNone && idx.floor(q.shown) == d.key;
    const bool inCache = haveIdx && cached && cached(d.key, ctx);

    auto fast = [&] {
        if (!haveIdx) d.action = ScrubAction::SeekKey;
        else if (shownSameGop) d.action = ScrubAction::None;
        else if (inCache) d.action = ScrubAction::ShowCached;
        else d.action = ScrubAction::SeekKey;
        return d;
    };
    if (q.mode == ScrubMode::Fast) return fast();

    if (q.shown == target ||
        (q.shown != KeyIndex::kNone && q.shownNext != KeyIndex::kNone && q.shown <= target && target < q.shownNext)) {
        d.action = ScrubAction::None;
    } else if (haveIdx && pos.valid && pos.key == d.key && pos.last != KeyIndex::kNone && pos.last <= target) {
        d.action = ScrubAction::ContinueForward;
    } else {
        // 没有索引时不知道关键帧在哪，无法估算代价，按要精确处理
        if (q.mode == ScrubMode::Precise && haveIdx && target - d.key > q.maxGap) return fast();
        d.action = ScrubAction::SeekAndDecode;
        d.showCachedFirst = inCache && !shownSameGop;
    }
    return d;
}

// 根据拖动速度选档。speed：媒体秒 / 真实秒（最近一小段的平均）。停顿超过 kIdleMs 由界面补发 Exact。
constexpr double kPreciseSpeed = 3.0;
constexpr double kIdleMs = 60.0;
inline ScrubMode modeForSpeed(double speed) { return speed < kPreciseSpeed ? ScrubMode::Precise : ScrubMode::Fast; }

// 精确解码的时间预算（ms）和由此推出的最大关键帧距离（流时基）。msPerFrame：最近的平均解码耗时。
constexpr double kPreciseBudgetMs = 40.0;
inline int64_t preciseMaxGap(double msPerFrame, double fps, double tbSec) {
    if (msPerFrame <= 0 || fps <= 0 || tbSec <= 0) return INT64_MAX;
    double frames = kPreciseBudgetMs / msPerFrame;
    return int64_t(frames / fps / tbSec + 0.5);
}

}  // namespace fx
