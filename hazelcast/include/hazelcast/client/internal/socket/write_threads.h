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
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>

#include "hazelcast/util/export.h"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251) // for dll export
#endif

namespace hazelcast {
namespace client {
namespace internal {
namespace socket {
/**
 * The threads that write for the connections, each with a context of its own.
 * One thread that is mostly awake does it for less processor time than several
 * ones which have to be woken up for each write, but it can only do so much. So
 * a thread gets a few connections before the next one gets any, and it starts
 * when it gets its first one. It then stays until join().
 *
 * Has to live longer than the places in it.
 */
class HAZELCAST_API write_threads
{
public:
    static constexpr std::size_t CONNECTIONS_PER_THREAD = 3;
    /// The writer encrypts too, which keeps it busy with large values
    static constexpr std::size_t CONNECTIONS_PER_THREAD_WITH_TLS = 2;

    /// Makes the thread that runs a context; throws if it cannot
    using thread_starter = std::function<std::thread(boost::asio::io_context&)>;

    /**
     * A connection has one from its creation until it is closed, and keeps its
     * thread.
     */
    class HAZELCAST_API place
    {
    public:
        /// @throws exception::io if the thread for it cannot be started and
        /// no other one runs
        explicit place(write_threads& threads);
        ~place();

        place(const place&) = delete;
        place& operator=(const place&) = delete;

        /// Also valid after give_back
        boost::asio::io_context& context() const;

        /// Only the first call has an effect
        void give_back();

    private:
        write_threads& threads_;
        const std::size_t index_;
        std::atomic<bool> is_taken_{ true };
    };

    /**
     * @param contexts at least one
     * @param connections_per_thread how many a thread gets before the next one
     * gets any
     * @param start starts the thread of a context when the first connection
     * gets it. Without one the owner runs the contexts.
     */
    explicit write_threads(
      std::vector<boost::asio::io_context*> contexts,
      std::size_t connections_per_thread = CONNECTIONS_PER_THREAD,
      thread_starter start = {});

    /// The threads that were started so far
    std::size_t started_count() const;

    /**
     * Joins the threads that were started. Each ends when its context has no
     * work left and nothing else keeps it. Afterwards no thread starts, and a
     * connection that asks for a place gets none. Has no effect without a
     * starter.
     *
     * @throws std::system_error if one of these threads calls it, which cannot
     * wait for itself. Nothing has changed then, and a later call from another
     * thread joins them all.
     */
    void join();

private:
    /// The thread that takes the next connection, by the number of connections
    /// alone; with the mutex held.
    /// @param with_thread_only leaves out those whose thread was not started
    /// @return the number of contexts if there is none
    std::size_t next(bool with_thread_only) const;
    std::size_t take();
    void give_back(std::size_t index);

    const std::vector<boost::asio::io_context*> contexts_;
    const std::size_t connections_per_thread_;
    const thread_starter start_;
    /// Also held while a thread starts, which takes about 0.1 ms and happens
    /// once for each thread: a connection that asks for the same context
    /// meanwhile has to know whether it got its thread. No write takes it.
    std::mutex mutex_;
    /// How many each thread has
    std::vector<std::size_t> connections_;
    /// Of the contexts, if there is a starter. One that was started counts as
    /// running until join().
    std::vector<std::thread> threads_;
    std::atomic<std::size_t> started_{ 0 };
    bool is_joined_{ false };
};
} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
