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

#include "hazelcast/client/internal/eviction/Expirable.h"
#include "hazelcast/client/serialization/pimpl/lookup_key.h"
#include "hazelcast/util/random_entries.h"
#include "hazelcast/util/sharded_map.h"
#include "hazelcast/util/Iterator.h"
#include "hazelcast/util/Iterable.h"

namespace hazelcast {
namespace util {
/**
 * ConcurrentHashMap to extend iterator capability.
 *
 * @param <K> Type of the key
 * @param <V> Type of the value
 */
template<typename K, typename V, typename KS, typename VS>
class SampleableConcurrentHashMap
  : public sharded_map<std::shared_ptr<KS>,
                       VS,
                       std::hash<std::shared_ptr<KS>>,
                       client::serialization::pimpl::stored_key>
{
public:
    using sample_type = typename random_entries<KS, VS>::entry_type;

    /// @param is_sampled false if get_random_samples is never called
    SampleableConcurrentHashMap(int32_t /* initial_capacity */, bool is_sampled)
      : is_sampled_(is_sampled)
    {
    }

    /// @return the previous value, null if there was none
    std::shared_ptr<VS> put(const std::shared_ptr<KS>& key,
                            const std::shared_ptr<VS>& value)
    {
        auto previous = map_type::put(key, value);
        if (is_sampled_) {
            entries_.add(key, value);
        }
        return previous;
    }

    /// @return the removed value, null if there was none
    std::shared_ptr<VS> remove(const std::shared_ptr<KS>& key)
    {
        auto removed = map_type::remove(key);
        if (removed && is_sampled_) {
            entries_.on_removed(this->size());
        }
        return removed;
    }

    void clear()
    {
        map_type::clear();
        entries_.remove_gone();
    }

    /**
     * @param sample_count Count of samples
     * @return different entries, chosen at random; less than sample_count only
     * if there are not more
     */
    std::vector<sample_type> get_random_samples(int32_t sample_count) const
    {
        if (sample_count < 0) {
            BOOST_THROW_EXCEPTION(client::exception::illegal_argument(
              "Sample count cannot be a negative value."));
        }
        return entries_.pick(static_cast<std::size_t>(sample_count));
    }

private:
    using map_type = sharded_map<std::shared_ptr<KS>,
                                 VS,
                                 std::hash<std::shared_ptr<KS>>,
                                 client::serialization::pimpl::stored_key>;

    const bool is_sampled_;
    /// Picking drops the entries which are gone
    mutable random_entries<KS, VS> entries_;
};
} // namespace util
} // namespace hazelcast
