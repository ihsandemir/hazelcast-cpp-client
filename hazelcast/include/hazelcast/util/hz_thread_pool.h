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
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <boost/thread/executors/work.hpp>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {
/**
 * Runs closures on threads of its own, in the order in which they came. It
 * has no thread before the first work. It starts one when work waits and no
 * thread waits for work, up to its maximum, and a thread that found no work
 * for the idle time ends.
 *
 * A pool can be given extra threads: while threads of it are blocked, see
 * blocking_scope, it runs others in their place, above its maximum. As many as
 * the maximum run work that does not block.
 *
 * Must not be destroyed by one of its threads.
 */
class HAZELCAST_API hz_thread_pool
{
public:
    /// Makes a thread that runs the function; throws std::system_error if it
    /// cannot. A returned thread that is not joinable counts as a failed
    /// start too, and the function must then not run. Several threads may
    /// call it at once.
    using thread_starter = std::function<std::thread(std::function<void()>)>;
    static constexpr std::chrono::milliseconds DEFAULT_IDLE_TIME{ 60000 };
    /// The limit for a pool that runs code of the application, as many as the
    /// common pool of the JDK has. A faulty program that blocks more and more
    /// threads must not reach the limit of the process.
    static constexpr size_t MAX_EXTRA_THREADS = 256;

    /// Starts no thread. Throws if it lacks memory. A maximum of 0 counts as
    /// 1, an idle time below 0 as 0.
    /// @param max_extra_threads how many threads the pool may have above its
    /// maximum while others are blocked. With 0 it does not count blocked
    /// threads at all.
    explicit hz_thread_pool(
      size_t max_threads,
      std::chrono::milliseconds idle_time = DEFAULT_IDLE_TIME,
      thread_starter starter = {},
      size_t max_extra_threads = 0);

    /// Drops the work that no thread has started, unless close() was called
    /// before, and waits for the rest
    ~hz_thread_pool();

    /**
     * Lets the threads finish all work. Only the first call does anything.
     *
     * If the first call comes from outside the pool, it returns when all
     * work is finished and all threads have ended. Work that got no thread,
     * since none could be started, and that no thread is left for, runs on
     * the calling thread.
     *
     * If the first call comes from work of the pool, it waits for the other
     * threads only, not for the thread it is called on. That thread finishes
     * what is left after the work has returned, possibly with threads that
     * it starts, so work may still run and threads may still exist when
     * close() has returned.
     *
     * A later call returns at once: also while the first call still waits,
     * and also after a first call by work of the pool. So a call tells that
     * all work is finished and all threads are gone only if it is the first
     * one and comes from outside the pool. Who needs that and cannot be
     * sure of both relies on the destructor, which always waits for all
     * threads.
     */
    void close();

    bool closed();

    /** Runs the closure on the calling thread if the pool is closed. */
    void submit(boost::executors::work&& closure);

    /// As submit, but does nothing if the pool is closed: the closure is
    /// neither run nor moved from. Does not throw if no thread can be
    /// started: the work then waits for one.
    /// @return false if it is closed
    bool try_submit(boost::executors::work& closure);

    /**
     * Like submit(), for work that comes often and is mostly short. While a
     * thread is on its way to the work, handing more over wakes or starts no
     * other one: that thread wakes the next before it runs anything, and so
     * on while there is work.
     */
    void submit_frequent(boost::executors::work&& closure);

    /// As submit_frequent, but does nothing if the pool is closed
    /// @return false if it is closed
    bool try_submit_frequent(boost::executors::work& closure);

    struct frequent_work_state
    {
        /// The work that no thread has started
        std::size_t waiting;
        /// How much work threads have started so far
        uint64_t started;
    };

    /// If work waits and none is started, all threads are busy. Counts all
    /// work of the pool.
    frequent_work_state get_frequent_work_state();

    bool try_executing_one();

    /** If the calling thread is one of this pool. */
    bool running_in_this_thread() const;

    /// The pool whose thread calls, or null
    static hz_thread_pool* of_this_thread();

    /**
     * From its construction to its destruction the calling thread counts as
     * blocked, and the pool may run another in its place. To be put around a
     * wait only, and without a mutex that work of the pool may need: the
     * constructor may start a thread. Scopes of one thread nest and count
     * once.
     */
    class HAZELCAST_API blocking_scope
    {
    public:
        /// Does nothing if the calling thread is not one of the pool
        explicit blocking_scope(hz_thread_pool* pool_or_null);
        ~blocking_scope();

        blocking_scope(const blocking_scope&) = delete;
        blocking_scope& operator=(const blocking_scope&) = delete;

    private:
        /// Null if the end of this scope ends no block
        hz_thread_pool* pool_;
    };

    /// For a wait whose end cannot be seen: the calling thread counts as
    /// blocked until the work that it runs has returned. Does nothing if it is
    /// not one of the pool.
    void block_until_work_returns();

    /// How long a thread waits for work before it ends
    std::chrono::milliseconds idle_time() const;
    /// Threads that exist now
    size_t thread_count() const;
    /// Threads that count as blocked now
    size_t blocked_count() const;
    /// How many threads the pool may have above its maximum
    size_t max_extra_threads() const;
    /// Threads that wait for work now. A thread that has run its work is not
    /// one of them before it has looked for more.
    size_t waiting_thread_count() const;
    /// How often a thread could not be started so far
    uint64_t failed_starts() const;
    /**
     * Starts a thread if work waits, no thread is on its way to it, no
     * thread waits for work and the pool may have one more. Only a start
     * that failed leaves the pool so. Such work would else wait for the next
     * hand-over or for a thread that finishes its work, and neither comes
     * if the threads that are left block, for example on this very work.
     * For the owner's timer. Does nothing on a closed pool.
     */
    void start_thread_if_stranded();

    /**
     * Finds out that all threads of a pool have been busy for long while
     * frequent work waits. That can be a deadlock: work that waits for other
     * work.
     */
    class HAZELCAST_API busy_check
    {
    public:
        using clock = std::chrono::steady_clock;

        /**
         * @param limit how long is long
         * @param pause the time between two reports at least
         */
        busy_check(clock::duration limit, clock::duration pause);

        /// To be called again and again, by one thread at a time
        /// @return whether it is to be reported now
        bool is_due(const frequent_work_state& state, clock::time_point now);

    private:
        const clock::duration limit_;
        const clock::duration pause_;
        uint64_t started_{ 0 };
        /// Since when work waits and none is started, as far as seen
        clock::time_point since_;
        bool is_waiting_{ false };
        clock::time_point reported_;
        bool was_reported_{ false };
    };

    /**
     * Tells the owner of a pool when to report that threads could not be
     * started: when their number has moved since the last report, but not
     * more often than the pause allows.
     */
    class HAZELCAST_API failed_start_check
    {
    public:
        using clock = std::chrono::steady_clock;

        /// @param pause the time between two reports at least
        explicit failed_start_check(clock::duration pause);

        /// To be called again and again, by one thread at a time
        /// @param failed_starts what failed_starts() of the pool says
        /// @return whether it is to be reported now
        bool is_due(uint64_t failed_starts, clock::time_point now);

    private:
        const clock::duration pause_;
        /// The number of the last report
        uint64_t reported_{ 0 };
        clock::time_point reported_at_;
        bool was_reported_{ false };
    };

private:
    /// What the pool keeps of one of its threads
    struct worker;

    /// The function of a thread
    void run_thread(const std::shared_ptr<worker>& self);

    /// @param lock holds mutex_
    /// @return false if the idle time passed and nobody woke the thread
    bool wait_for_work(std::unique_lock<std::mutex>& lock,
                       const std::shared_ptr<worker>& self);

    /// The threads that run work or are on their way to it: all but the
    /// blocked ones and those that wait for work. Called with the mutex held.
    size_t running_count() const;

    /// Whether the pool may have one more. Called with the mutex held.
    bool may_start_thread() const;

    /// Counts the calling thread, one of this pool, as blocked. Work that
    /// waits gets a thread in its place.
    void begin_block();
    void end_block();

    /// For work that waits: wakes the thread that began to wait last, or
    /// starts one if none waits and the pool may have one more. Does neither
    /// if as many threads as the maximum run.
    /// @param lock holds mutex_; released when the function returns
    void get_thread(std::unique_lock<std::mutex>& lock);

    /// @param lock holds mutex_, and a thread waits; released when the
    /// function returns
    void wake_thread(std::unique_lock<std::mutex>& lock);

    /// Does not throw: a thread that cannot be started is counted.
    /// @param lock holds mutex_; released when the function returns
    void start_thread(std::unique_lock<std::mutex>& lock);

    /// Waits until the threads have ended and joins them. To be called when
    /// closed_ is set.
    /// @param lock holds mutex_; released when the function returns
    /// @param staying 1 if the calling thread is one of the pool, which
    /// cannot wait for its own end
    void end_threads(std::unique_lock<std::mutex>& lock, size_t staying);

    const size_t max_threads_;
    const size_t max_extra_threads_;
    const std::chrono::milliseconds idle_time_;
    const thread_starter starter_;

    /// For all that follows
    mutable std::mutex mutex_;
    /// Written with the mutex, so no work is handed over beside close()
    std::atomic<bool> closed_{ false };
    std::deque<boost::executors::work> queue_;
    /// How much work threads have taken from the queue
    uint64_t started_{ 0 };
    /// Threads that were counted to be started and have not ended
    size_t thread_count_{ 0 };
    /// Those of them that are blocked. Always 0 without extra threads.
    size_t blocked_{ 0 };
    /// Threads that were woken or are being started, and have not looked at
    /// the queue yet. Each of them does, and takes care of the work it
    /// leaves there.
    size_t on_the_way_{ 0 };
    /// Starts that are under way: their std::thread is not stored yet
    size_t starting_{ 0 };
    uint64_t failed_starts_{ 0 };
    /// The threads that wait, the one that began last at the back. That one
    /// is woken first, so that the others can reach their idle time while
    /// little work comes.
    std::vector<std::shared_ptr<worker>> waiting_;
    /// Threads that have ended and are not joined yet, linked
    std::shared_ptr<worker> ended_;
    /// For close(): a thread has ended, or a start is over
    std::condition_variable thread_ended_;
};
} // namespace util
} // namespace hazelcast
