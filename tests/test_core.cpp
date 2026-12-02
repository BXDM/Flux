// 核心逻辑单测：./build.sh test
#include <cmath>
#include <cstdio>
#include <string>

#include "core/clock.h"
#include "core/keyindex.h"
#include "core/lru.h"
#include "core/scrub_policy.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c)                                                     \
    do {                                                             \
        if (c) {                                                     \
            ++g_pass;                                                \
        } else {                                                     \
            ++g_fail;                                                \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); \
        }                                                            \
    } while (0)

using namespace fx;

static void testKeyIndex() {
    KeyIndex k;
    CHECK(k.floor(5) == KeyIndex::kNone);
    k.assign({200, 0, 100, 100, 300});
    CHECK(k.size() == 4);
    CHECK(k.floor(-10) == 0);
    CHECK(k.floor(0) == 0);
    CHECK(k.floor(99) == 0);
    CHECK(k.floor(100) == 100);
    CHECK(k.floor(250) == 200);
    CHECK(k.floor(10000) == 300);
    CHECK(k.next(100) == 200);
    CHECK(k.next(300) == KeyIndex::kNone);
}

static bool cacheHas100(int64_t key, void*) { return key == 100; }

static void testScrubPolicy() {
    KeyIndex k;
    k.assign({0, 100, 200, 300});
    const int64_t none = KeyIndex::kNone;
    ScrubDecoderPos nopos;
    ScrubDecoderPos at150{true, 100, 150};

    using M = ScrubMode;
    auto Q = [](int64_t t, M m, int64_t shown = KeyIndex::kNone, int64_t next = KeyIndex::kNone,
                int64_t gap = INT64_MAX) { return ScrubQuery{t, m, shown, next, gap}; };

    // 快速：没缓存 → seek 关键帧
    auto d = decideScrub(k, nopos, Q(250, M::Fast), cacheHas100, nullptr);
    CHECK(d.action == ScrubAction::SeekKey && d.key == 200);
    // 快速：缓存命中
    d = decideScrub(k, nopos, Q(130, M::Fast), cacheHas100, nullptr);
    CHECK(d.action == ScrubAction::ShowCached && d.key == 100);
    // 快速：屏上已经是同一 GOP
    d = decideScrub(k, nopos, Q(270, M::Fast, 210), cacheHas100, nullptr);
    CHECK(d.action == ScrubAction::None);
    // 精确：同 GOP、在目标之前 → 接着往前解
    d = decideScrub(k, at150, Q(180, M::Precise, 150), nullptr, nullptr);
    CHECK(d.action == ScrubAction::ContinueForward);
    // 精确：同 GOP 但已越过目标 → 重新 seek；屏上已是同 GOP，不贴缓存
    d = decideScrub(k, at150, Q(120, M::Exact, 150), cacheHas100, nullptr);
    CHECK(d.action == ScrubAction::SeekAndDecode && !d.showCachedFirst);
    // 精确：换 GOP，缓存有 → 先贴缓存
    d = decideScrub(k, ScrubDecoderPos{true, 200, 220}, Q(130, M::Exact, 220), cacheHas100, nullptr);
    CHECK(d.action == ScrubAction::SeekAndDecode && d.showCachedFirst);
    // 精确：已经正好显示目标
    d = decideScrub(k, at150, Q(150, M::Exact, 150), nullptr, nullptr);
    CHECK(d.action == ScrubAction::None);
    // 精确：目标落在屏上帧和下一帧之间 → 屏上就是精确帧
    d = decideScrub(k, ScrubDecoderPos{true, 100, 160}, Q(155, M::Exact, 150, 160), nullptr, nullptr);
    CHECK(d.action == ScrubAction::None);
    d = decideScrub(k, ScrubDecoderPos{true, 100, 160}, Q(165, M::Precise, 150, 160), nullptr, nullptr);
    CHECK(d.action == ScrubAction::ContinueForward);
    // Precise：要从关键帧重解且太远（超预算）→ 按 Fast（屏上同 GOP 则不动）；Exact 不受预算限制
    d = decideScrub(k, at150, Q(190, M::Precise, 120, KeyIndex::kNone, 50), nullptr, nullptr);
    CHECK(d.action == ScrubAction::ContinueForward);  // 往前接着解不受预算限制
    d = decideScrub(k, at150, Q(140, M::Precise, 150, KeyIndex::kNone, 20), nullptr, nullptr);
    CHECK(d.action == ScrubAction::None);
    d = decideScrub(k, at150, Q(110, M::Precise, 150, KeyIndex::kNone, 20), nullptr, nullptr);
    CHECK(d.action == ScrubAction::SeekAndDecode);  // 离关键帧 10，在预算内
    d = decideScrub(k, at150, Q(140, M::Exact, 150, KeyIndex::kNone, 20), nullptr, nullptr);
    CHECK(d.action == ScrubAction::SeekAndDecode);
    d = decideScrub(k, at150, Q(250, M::Precise, 150, KeyIndex::kNone, 20), cacheHas100, nullptr);
    CHECK(d.action == ScrubAction::SeekKey && d.key == 200);
    // 没有索引
    KeyIndex empty;
    d = decideScrub(empty, nopos, Q(50, M::Fast), nullptr, nullptr);
    CHECK(d.action == ScrubAction::SeekKey);
    d = decideScrub(empty, at150, Q(50, M::Precise, KeyIndex::kNone, KeyIndex::kNone, 1), nullptr, nullptr);
    CHECK(d.action == ScrubAction::SeekAndDecode);

    CHECK(modeForSpeed(1.0) == M::Precise);
    CHECK(modeForSpeed(20.0) == M::Fast);
    CHECK(preciseMaxGap(2.0, 30, 1.0 / 90000) == 60000);  // 40ms / 2ms = 20 帧
    CHECK(preciseMaxGap(0, 30, 1.0 / 90000) == INT64_MAX);
    (void)none;
}

static void testClock() {
    Clock c;
    CHECK(std::isnan(c.get(0)));
    c.set(10, 100);
    CHECK(std::fabs(c.get(101.5) - 11.5) < 1e-9);
    c.setPaused(true, 102);
    CHECK(std::fabs(c.get(200) - 12) < 1e-9);
    c.setPaused(false, 300);
    CHECK(std::fabs(c.get(301) - 13) < 1e-9);
    c.invalidate();
    CHECK(std::isnan(c.get(301)));
}

static void testLru() {
    ByteLru<int, std::string> l(10);
    int evicted = -1;
    l.onEvict = [&](const int& k) { evicted = k; };
    l.put(1, "a", 4);
    l.put(2, "b", 4);
    l.get(1);
    l.put(3, "c", 4);  // 超预算，挤掉最久没用的 2
    CHECK(evicted == 2);
    CHECK(l.contains(1) && l.contains(3) && !l.contains(2));
    CHECK(l.used() == 8);
}

int main() {
    testKeyIndex();
    testScrubPolicy();
    testClock();
    testLru();
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
