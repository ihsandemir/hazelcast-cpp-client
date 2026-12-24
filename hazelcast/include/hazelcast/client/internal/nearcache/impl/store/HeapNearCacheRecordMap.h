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

#include <stdint.h>

#include "hazelcast/client/internal/eviction/Evictable.h"
#include "hazelcast/client/internal/nearcache/impl/SampleableNearCacheRecordMap.h"
#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/util/SampleableConcurrentHashMap.h"
#include "hazelcast/client/internal/eviction/EvictionCandidate.h"
#include "hazelcast/client/internal/eviction/EvictionListener.h"

namespace hazelcast {
namespace client {
namespace internal {
namespace nearcache {
namespace impl {
namespace store {
/**
 * @param R A type that extends NearCacheRecord
 */
template<typename K, typename V, typename KS, typename R>
class HeapNearCacheRecordMap
  : public util::SampleableConcurrentHashMap<K, V, KS, R>
  , public SampleableNearCacheRecordMap<K, V, KS, R>
{
public:
    typedef eviction::EvictionCandidate<K, V, KS, R> C;

    HeapNearCacheRecordMap(serialization::pimpl::SerializationService& ss,
                           int32_t initial_capacity,
                           bool is_sampled)
      : util::SampleableConcurrentHashMap<K, V, KS, R>(initial_capacity,
                                                       is_sampled)
      , serialization_service_(ss)
    {
    }

    ~HeapNearCacheRecordMap() override = default;

    class NearCacheEvictableSamplingEntry : public C
    {
    public:
        NearCacheEvictableSamplingEntry(
          typename util::SampleableConcurrentHashMap<K, V, KS, R>::sample_type&&
            sample,
          serialization::pimpl::SerializationService& ss)
          : key_(std::move(sample.first))
          , value_(std::move(sample.second))
          , serialization_service_(ss)
        {
        }

        ~NearCacheEvictableSamplingEntry() override = default;

        std::shared_ptr<KS> get_accessor() const override { return key_; }

        std::shared_ptr<R> get_evictable() const override { return value_; }

        std::shared_ptr<K> get_key() const override
        {
            return serialization_service_.to_shared_object<K>(key_);
        }

        std::shared_ptr<V> get_value() const override
        {
            return std::shared_ptr<V>(
              serialization_service_.to_shared_object<V>(value_->get_value()));
        }

        int64_t get_creation_time() const override
        {
            return value_->get_creation_time();
        }

        int64_t get_last_access_time() const override
        {
            return value_->get_last_access_time();
        }

        int64_t get_access_hit() const override
        {
            return value_->get_access_hit();
        }

    private:
        std::shared_ptr<KS> key_;
        std::shared_ptr<R> value_;
        serialization::pimpl::SerializationService& serialization_service_;
    };

    int evict(std::vector<std::shared_ptr<C>>* eviction_candidates,
              eviction::EvictionListener<KS, R>* eviction_listener) override
    {
        if (eviction_candidates == NULL) {
            return 0;
        }
        int actualEvictedCount = 0;
        for (typename std::vector<std::shared_ptr<C>>::const_iterator it =
               eviction_candidates->begin();
             it != eviction_candidates->end();
             ++it) {
            const std::shared_ptr<C>& evictionCandidate = *it;
            if (this->remove(evictionCandidate->get_accessor())) {
                actualEvictedCount++;
                if (eviction_listener != NULL) {
                    eviction_listener->on_evict(
                      evictionCandidate->get_accessor(),
                      evictionCandidate->get_evictable(),
                      false);
                }
            }
        }
        return actualEvictedCount;
    }

    std::unique_ptr<util::Iterable<C>> sample(int32_t sample_count) const
    {
        return std::unique_ptr<util::Iterable<C>>(new candidates(
          this->get_random_samples(sample_count), serialization_service_));
    }

private:
    /// All in one block: an eviction looks at each only for a moment
    class candidates
      : public util::Iterable<C>
      , public util::Iterator<C>
    {
    public:
        candidates(
          std::vector<typename util::SampleableConcurrentHashMap<K, V, KS, R>::
                        sample_type>&& samples,
          serialization::pimpl::SerializationService& ss)
        {
            entries_->reserve(samples.size());
            for (auto& sample : samples) {
                entries_->emplace_back(std::move(sample), ss);
            }
        }

        util::Iterator<C>* iterator() override { return this; }

        bool has_next() override { return next_ < entries_->size(); }

        /// The result keeps all candidates
        std::shared_ptr<C> next() override
        {
            if (!has_next()) {
                BOOST_THROW_EXCEPTION(exception::no_such_element(
                  "No more elements in the iterated collection"));
            }
            return std::shared_ptr<C>(entries_, &(*entries_)[next_++]);
        }

        void remove() override
        {
            BOOST_THROW_EXCEPTION(
              exception::unsupported_operation("Removing is not supported"));
        }

    private:
        std::shared_ptr<std::vector<NearCacheEvictableSamplingEntry>> entries_ =
          std::make_shared<std::vector<NearCacheEvictableSamplingEntry>>();
        std::size_t next_{ 0 };
    };

    serialization::pimpl::SerializationService& serialization_service_;
};
} // namespace store
} // namespace impl
} // namespace nearcache
} // namespace internal
} // namespace client
} // namespace hazelcast
