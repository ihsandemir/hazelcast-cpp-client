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

#include <atomic>
#include <chrono>
#include <cstdint>

namespace hazelcast {
namespace util {

/**
 * Tells whether several threads used the client at the same time within the
 * last window. The client then hands writes to the IO threads and responses
 * to the response threads; without concurrency the calling thread writes and
 * the IO thread completes the response, which saves the thread switches.
 *
 * Mirrors com.hazelcast.internal.util.ConcurrencyDetection of the Java client.
 */
class concurrency_detection
{
public:
    explicit concurrency_detection(std::chrono::nanoseconds window)
      : window_(window.count())
      , half_window_(window.count() / 2)
      , expiration_(now())
    {
    }

    bool is_detected() const
    {
        return now() - expiration_.load(std::memory_order_relaxed) < 0;
    }

    void on_detected()
    {
        auto now_nanos = now();
        // Only move the expiration when half the window has passed, so that
        // threads that detect concurrency all the time rarely write to it.
        if (now_nanos - (expiration_.load(std::memory_order_relaxed) -
                         half_window_) >
            0) {
            expiration_.store(now_nanos + window_, std::memory_order_relaxed);
        }
    }

private:
    static int64_t now()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                 std::chrono::steady_clock::now().time_since_epoch())
          .count();
    }

    const int64_t window_;
    const int64_t half_window_;
    std::atomic<int64_t> expiration_;
};

} // namespace util
} // namespace hazelcast
