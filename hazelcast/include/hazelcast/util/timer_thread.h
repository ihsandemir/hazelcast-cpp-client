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
#include <mutex>
#include <shared_mutex>
#include <thread>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/thread/executors/work.hpp>

#include "hazelcast/util/export.h"
#include "hazelcast/util/hz_thread_pool.h"

namespace hazelcast {
namespace util {
/// One thread that waits for timers. An expired timer hands its work to a
/// pool. The one piece of work that the thread runs itself is the watch of
/// the pools of a client (ClientExecutionServiceImpl::watch()), which is for
/// the pool that could not start a thread.
class HAZELCAST_API timer_thread
{
public:
    /// Starts the thread. Throws if it cannot be created.
    timer_thread();

    /// As close()
    ~timer_thread();

    /// Waits until no timer is left, then joins. Repeating timers must have
    /// been cancelled by their owners.
    void close();

    /// Hands the closure to pool.submit() after the delay. After close()
    /// runs it on the calling thread, at once.
    /// The pool must live until this is closed.
    void submit_after(hz_thread_pool& pool,
                      const std::chrono::milliseconds& delay,
                      boost::executors::work&& closure);

    /// For timers that are armed again: their handlers must only hand over.
    /// The watch of the pools is the exception, see the class.
    boost::asio::io_context& context();

private:
    boost::asio::io_context context_;
    /// Keeps the thread waiting while there is no timer
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type>
      guard_;
    std::atomic<bool> closed_{ false };
    // the thread ends with its last timer, so a new timer must not race
    // close()
    std::shared_timed_mutex close_mutex_;
    // close() may be called more than once, and each call waits for the thread
    std::mutex join_mutex_;
    std::thread thread_;
};
} // namespace util
} // namespace hazelcast
