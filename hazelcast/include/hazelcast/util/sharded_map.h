/*
 * Copyright (c) 2008-2025, Hazelcast, Inc. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hazelcast {
namespace util {

/**
 * A map for many threads which read different keys at the same time. The
 * entries are spread over shards by the hash of the key, each with a mutex of
 * its own: with one mutex for all of them the threads would wait for each other
 * on every read.
 *
 * An operation on one key is atomic. The ones on the whole map go from shard to
 * shard, so they may miss a change which another thread makes meanwhile.
 */
template<typename K, typename V, typename Hash = std::hash<K>>
class sharded_map
{
public:
    using entry_type = std::pair<K, std::shared_ptr<V>>;

    virtual ~sharded_map() = default;

    bool contains_key(const K& key) const { return get(key) != nullptr; }

    /// @return null if there is no such key
    std::shared_ptr<V> get(const K& key) const
    {
        auto& shard = shard_of(key);
        std::lock_guard<std::mutex> guard(shard.mutex);
        auto found = shard.entries.find(key);
        return found == shard.entries.end() ? nullptr : found->second;
    }

    /**
     * Calls f with the value of the key, a const std::shared_ptr<V>&, and
     * counts no reference: the count of an entry that many threads read is a
     * cache line which they take from each other. No other operation on the
     * shard runs meanwhile, so f must be short and must not use the map.
     *
     * @return false if there is no such key
     */
    template<typename F>
    bool visit(const K& key, F f) const
    {
        auto& shard = shard_of(key);
        std::lock_guard<std::mutex> guard(shard.mutex);
        auto found = shard.entries.find(key);
        if (found == shard.entries.end()) {
            return false;
        }
        f(found->second);
        return true;
    }

    /// @return the previous value, null if there was none
    std::shared_ptr<V> put(const K& key, std::shared_ptr<V> value)
    {
        auto& shard = shard_of(key);
        std::lock_guard<std::mutex> guard(shard.mutex);
        auto result = shard.entries.emplace(key, value);
        if (result.second) {
            size_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        // The previous value is the one which is returned, and freed after the
        // mutex is
        result.first->second.swap(value);
        return value;
    }

    /// @return the removed value, null if there was none
    std::shared_ptr<V> remove(const K& key)
    {
        auto& shard = shard_of(key);
        std::lock_guard<std::mutex> guard(shard.mutex);
        auto found = shard.entries.find(key);
        if (found == shard.entries.end()) {
            return nullptr;
        }
        auto value = std::move(found->second);
        shard.entries.erase(found);
        size_.fetch_sub(1, std::memory_order_relaxed);
        return value;
    }

    std::vector<entry_type> entry_set() const
    {
        std::vector<entry_type> entries;
        entries.reserve(size());
        for (auto& shard : shards_) {
            std::lock_guard<std::mutex> guard(shard.mutex);
            entries.insert(
              entries.end(), shard.entries.begin(), shard.entries.end());
        }
        return entries;
    }

    void clear()
    {
        for (auto& shard : shards_) {
            std::lock_guard<std::mutex> guard(shard.mutex);
            size_.fetch_sub(shard.entries.size(), std::memory_order_relaxed);
            shard.entries.clear();
        }
    }

    std::size_t size() const { return size_.load(std::memory_order_relaxed); }

    /**
     * @param index the position in an iteration over all entries
     * @return null if there are not that many entries
     */
    std::unique_ptr<entry_type> get_entry(std::size_t index) const
    {
        for (auto& shard : shards_) {
            std::lock_guard<std::mutex> guard(shard.mutex);
            if (index < shard.entries.size()) {
                auto entry = std::next(shard.entries.begin(),
                                       static_cast<std::ptrdiff_t>(index));
                return std::unique_ptr<entry_type>(new entry_type(*entry));
            }
            index -= shard.entries.size();
        }
        return nullptr;
    }

private:
    static constexpr std::size_t SHARDS = 128;

    struct shard_type
    {
        mutable std::mutex mutex;
        std::unordered_map<K, std::shared_ptr<V>, Hash> entries;
        /// Two shards share no cache line, except at their edges
        char padding[64];
    };

    shard_type& shard_of(const K& key)
    {
        return shards_[index_of(Hash()(key))];
    }

    const shard_type& shard_of(const K& key) const
    {
        return shards_[index_of(Hash()(key))];
    }

    static std::size_t index_of(std::size_t hash)
    {
        // The higher bits too: the hash of a number may be the number itself
        return (hash ^ (hash >> 7) ^ (hash >> 14)) % SHARDS;
    }

    std::array<shard_type, SHARDS> shards_;
    std::atomic<std::size_t> size_{ 0 };
};

} // namespace util
} // namespace hazelcast
