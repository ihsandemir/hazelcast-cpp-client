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

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace hazelcast {
namespace util {

/**
 * Picks entries of a map at random, without a walk over the map.
 *
 * It is told about each entry that is added, and not about the ones which are
 * removed: it refers to the values weakly, so an entry is there as long as the
 * map keeps its value. The entries are spread over stripes at random, each with
 * a mutex of its own, so the ones of a stripe are a sample by themselves.
 */
template<typename K, typename V>
class random_entries
{
public:
    using entry_type = std::pair<std::shared_ptr<K>, std::shared_ptr<V>>;

    void add(const std::shared_ptr<K>& key, const std::shared_ptr<V>& value)
    {
        auto& stripe = stripes_[random() % STRIPES];
        std::lock_guard<std::mutex> guard(stripe.mutex);
        auto& entries = stripe.entries;
        if (entries.size() >= stripe.limit) {
            stripe.remove_gone();
        }
        entries.emplace_back(key, value);
    }

    /// @return different entries, less than count only if there are not more
    std::vector<entry_type> pick(std::size_t count)
    {
        std::vector<entry_type> picked;
        picked.reserve(count);
        auto first = random();
        for (std::size_t i = 0; i < STRIPES && picked.size() < count; ++i) {
            auto& stripe = stripes_[(first + i) % STRIPES];
            std::lock_guard<std::mutex> guard(stripe.mutex);
            auto& entries = stripe.entries;
            // The entries before next are picked
            std::size_t next = 0;
            while (next < entries.size() && picked.size() < count) {
                auto& entry =
                  entries[next + random() % (entries.size() - next)];
                auto value = entry.second.lock();
                if (value) {
                    picked.emplace_back(entry.first, std::move(value));
                    std::swap(entry, entries[next]);
                    ++next;
                } else {
                    std::swap(entry, entries.back());
                    entries.pop_back();
                }
            }
        }
        return picked;
    }

    /**
     * To be called when an entry was removed: without additions nothing else
     * would free the keys. Looks at one stripe only, and most of the time only
     * at the number of its entries.
     *
     * @param entries_left the number of entries of the map
     */
    void on_removed(std::size_t entries_left)
    {
        auto& stripe = stripes_[random() % STRIPES];
        std::lock_guard<std::mutex> guard(stripe.mutex);
        if (stripe.entries.size() > 2 * (entries_left / STRIPES) + SPARE) {
            stripe.remove_gone();
        }
    }

    /// Frees the keys of the entries which are gone
    void remove_gone()
    {
        for (auto& stripe : stripes_) {
            std::lock_guard<std::mutex> guard(stripe.mutex);
            stripe.remove_gone();
        }
    }

private:
    using weak_entry = std::pair<std::shared_ptr<K>, std::weak_ptr<V>>;

    static constexpr std::size_t STRIPES = 16;
    /// The entries of a stripe which are never worth a cleaning
    static constexpr std::size_t SPARE = 64;

    struct stripe_type
    {
        void remove_gone()
        {
            entries.erase(std::remove_if(entries.begin(),
                                         entries.end(),
                                         [](const weak_entry& entry) {
                                             return entry.second.expired();
                                         }),
                          entries.end());
            // Twice as many, so an addition takes constant time on average
            limit = 2 * entries.size() + SPARE;
            if (entries.capacity() > 2 * limit) {
                entries.shrink_to_fit();
            }
        }

        std::mutex mutex;
        std::vector<weak_entry> entries;
        /// With that many entries the ones which are gone are removed
        std::size_t limit{ SPARE };
        /// Two stripes share no cache line, except at their edges
        char padding[64];
    };

    static std::size_t random()
    {
        // xorshift; it must not start with 0
        static thread_local std::uint64_t state =
          std::hash<std::thread::id>()(std::this_thread::get_id()) | 1;
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        // The lower bits alone would do for a power of two only
        return static_cast<std::size_t>(state >> 16);
    }

    std::array<stripe_type, STRIPES> stripes_;
};

} // namespace util
} // namespace hazelcast
