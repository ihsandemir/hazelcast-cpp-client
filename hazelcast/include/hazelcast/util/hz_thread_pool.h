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
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>

#include <boost/asio/thread_pool.hpp>
#include <boost/thread/executors/work.hpp>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {
class HAZELCAST_API hz_thread_pool
{
public:
    explicit hz_thread_pool();

    explicit hz_thread_pool(size_t num_threads);

    ~hz_thread_pool();

    void close();

    bool closed();

    /** Runs the closure on the calling thread if the pool is closed. */
    void submit(boost::executors::work&& closure);

    /**
     * Like submit(), for work that comes often and is mostly short. The thread
     * that submits it wakes at most one thread of the pool. That one wakes the
     * next before it runs anything, and goes on while there is such work.
     * So this work keeps its order among itself, but not the one with other
     * work of the pool.
     */
    void submit_frequent(boost::executors::work&& closure);

    /// As submit_frequent, but does nothing if the pool is closed
    /// @return false if it is closed
    bool try_submit_frequent(boost::executors::work& closure);

    /** Runs the closure after the delay, or like submit() on a closed pool. */
    void submit_after(const std::chrono::milliseconds& delay,
                      boost::executors::work&& closure);

    bool try_executing_one();

    boost::asio::thread_pool::executor_type get_executor() const;

    /** If the calling thread is one of this pool. */
    bool running_in_this_thread() const;

private:
    /// Runs frequent work on a thread of the pool
    void run_frequent();

    /// @param lock holds frequent_mutex_; released when the function returns
    void wake_one_if_needed(std::unique_lock<std::mutex>& lock);

    std::unique_ptr<boost::asio::thread_pool> pool_;
    std::atomic<bool> closed_{ false };
    // a closed pool never runs new work, so handing it over must not race
    // close()
    std::shared_timed_mutex close_mutex_;

    std::mutex frequent_mutex_;
    std::deque<boost::executors::work> frequent_;
    /// Whether a thread was woken up and did not get to the work yet. It wakes
    /// the next one before it runs anything, so more work needs no other
    /// wake-up
    bool is_waking_{ false };
    /// Whether the work that is left is dropped
    bool is_stopped_{ false };
};
} // namespace util
} // namespace hazelcast
