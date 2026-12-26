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

#include <deque>
#include <mutex>
#include <utility>

#include <boost/thread/executors/work.hpp>

#include "hazelcast/util/hz_thread_pool.h"

namespace hazelcast {
namespace util {
/// Closures run on threads of the pool one at a time, in the order in which
/// they were handed over. A queue with work occupies at most one thread.
/// Its work refers to it, so it must live until the threads of the pool have
/// ended: until the pool's destructor, or the first close() of the pool if
/// that comes from outside the pool. A close() by work of the pool, and any
/// later close(), return while work of the queue may still run.
class serial_queue
{
public:
    explicit serial_queue(hz_thread_pool& pool)
      : pool_(pool)
      , run_closure_([this]() { run(); })
    {
    }

    /// On a closed pool the closure is dropped, with all that still wait. But
    /// what was handed over while the pool still ran the queue is run, if the
    /// pool was closed with close(): that finishes the work that it has. A
    /// pool that is destroyed without close() drops the work that no thread
    /// has started, so a queue that still waits for a thread then never runs
    /// what it holds.
    void submit(boost::executors::work&& closure)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            waiting_.push_back(std::move(closure));
            if (is_handed_over_) {
                // Who runs the queue finds this closure too
                return;
            }
            is_handed_over_ = true;
        }
        if (hand_over()) {
            return;
        }
        // No thread of the pool runs the queue, and the caller must not
        std::deque<boost::executors::work> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            is_handed_over_ = false;
            dropped.swap(waiting_);
        }
        // Dropped here, without the lock: the end of a closure may submit
        // other work to this queue
    }

private:
    /// Lets a thread of the pool run the queue. To be called without the
    /// lock, by the one who set is_handed_over_.
    /// @return false if the pool is closed
    bool hand_over()
    {
        try {
            // The pool moves from what it gets, so it gets a copy
            boost::executors::work run_closure(run_closure_);
            return pool_.try_submit(run_closure);
        } catch (...) {
            // Or no later submit would hand the queue over any more
            std::lock_guard<std::mutex> lock(mutex_);
            is_handed_over_ = false;
            throw;
        }
    }

    /// Runs on a thread of the pool
    void run()
    {
        // Other work of the pool gets its turn after this many
        constexpr int MAX_IN_A_ROW = 64;

        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            for (int i = 0; i < MAX_IN_A_ROW && !waiting_.empty(); ++i) {
                {
                    auto next = std::move(waiting_.front());
                    waiting_.pop_front();
                    lock.unlock();
                    next();
                    // And it ends without the lock, as it may submit other
                    // work
                }
                lock.lock();
            }
            if (waiting_.empty()) {
                // The next submit hands the queue over again
                is_handed_over_ = false;
                return;
            }
            lock.unlock();
            if (hand_over()) {
                return;
            }
            // The pool is closed. It lets this thread finish, so the thread
            // goes on, or work that was handed over in time would be lost.
            lock.lock();
        }
    }

    hz_thread_pool& pool_;
    /// What the pool runs for the queue. Made once: a copy shares the closure
    /// and allocates nothing.
    const boost::executors::work run_closure_;
    std::mutex mutex_;
    std::deque<boost::executors::work> waiting_;
    /// Whether the pool has the queue, or a thread is about to hand it over:
    /// then a submit only adds its closure. Only one thread runs the queue
    /// that way.
    bool is_handed_over_{ false };
};
} // namespace util
} // namespace hazelcast
