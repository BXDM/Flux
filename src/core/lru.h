// 按字节预算淘汰的 LRU。只在 UI 线程使用，不加锁。
// pinned 谓词返回 true 的条目永不淘汰，哪怕暂时超预算。onEvict 在条目因超预算被挤掉时调用。
#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <memory>
#include <unordered_map>
#include <utility>

namespace fx {

template <class K, class V, class Hash = std::hash<K>>
class ByteLru {
public:
    explicit ByteLru(size_t budgetBytes) : budget_(budgetBytes) {}

    V* get(const K& key) {
        auto it = map_.find(key);
        if (it == map_.end()) return nullptr;
        order_.splice(order_.begin(), order_, it->second);
        return std::addressof(it->second->value);  // V 可能重载 operator&（如 WRL ComPtr 会清空自身）
    }

    bool contains(const K& key) const { return map_.count(key) != 0; }

    void put(const K& key, V value, size_t bytes, const std::function<bool(const K&)>& pinned = {}) {
        erase(key);
        order_.push_front(Node{key, std::move(value), bytes});
        map_[key] = order_.begin();
        used_ += bytes;
        // 刚放进来的条目不能被自己挤掉。
        trim([&](const K& k) { return k == key || (pinned && pinned(k)); });
    }

    void erase(const K& key) {
        auto it = map_.find(key);
        if (it == map_.end()) return;
        used_ -= it->second->bytes;
        order_.erase(it->second);
        map_.erase(it);
    }

    void clear() {
        order_.clear();
        map_.clear();
        used_ = 0;
    }

    void trim(const std::function<bool(const K&)>& pinned = {}) {
        for (auto it = order_.end(); used_ > budget_ && it != order_.begin();) {
            --it;
            if (pinned && pinned(it->key)) continue;
            used_ -= it->bytes;
            if (onEvict) onEvict(it->key);
            map_.erase(it->key);
            it = order_.erase(it);
        }
    }

    std::function<void(const K&)> onEvict;

    size_t used() const { return used_; }
    size_t size() const { return map_.size(); }
    size_t budget() const { return budget_; }

private:
    struct Node {
        K key;
        V value;
        size_t bytes;
    };
    size_t budget_;
    size_t used_ = 0;
    std::list<Node> order_;
    std::unordered_map<K, typename std::list<Node>::iterator, Hash> map_;
};

}  // namespace fx
