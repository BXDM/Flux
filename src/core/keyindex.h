// 关键帧索引：视频流全部关键帧的时间戳（流时基），升序。平台无关，有单测。
// MP4 的 stss / MKV 的 Cues 打开时就在 AVStream 索引里，免费拿到；没有索引的格式（TS 等）为空，
// 拖动时退化为每次都 seek。
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace fx {

class KeyIndex {
public:
    static constexpr int64_t kNone = INT64_MIN;

    void assign(std::vector<int64_t> pts) {
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
        keys_ = std::move(pts);
    }
    bool empty() const { return keys_.empty(); }
    size_t size() const { return keys_.size(); }

    // ≤ t 的最后一个关键帧；t 在第一个关键帧之前时返回第一个；索引为空返回 kNone
    int64_t floor(int64_t t) const {
        if (keys_.empty()) return kNone;
        auto it = std::upper_bound(keys_.begin(), keys_.end(), t);
        return it == keys_.begin() ? keys_.front() : *(it - 1);
    }
    // > key 的下一个关键帧；没有返回 kNone
    int64_t next(int64_t key) const {
        auto it = std::upper_bound(keys_.begin(), keys_.end(), key);
        return it == keys_.end() ? kNone : *it;
    }

private:
    std::vector<int64_t> keys_;
};

}  // namespace fx
