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

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <boost/thread/latch.hpp>

#include <gtest/gtest.h>

#include <hazelcast/util/hz_thread_pool.h>
#include <hazelcast/util/serial_queue.h>
#include <hazelcast/util/timer_thread.h>

#include "TestHelperFunctions.h"

namespace hazelcast {
namespace client {
namespace test {

static bool
opens_eventually(boost::latch& latch)
{
    // Long, since the host that runs the tests may be busy
    return latch.wait_for(boost::chrono::seconds(120)) ==
           boost::cv_status::no_timeout;
}

// The tests close the pool before they assert: a queue must live until then,
// and a failed assertion would end it before.

TEST(serial_queue_test,
     runs_in_the_order_of_the_hand_over_and_never_two_at_once)
{
    constexpr int WORK_COUNT = 10000;
    std::vector<int> order;
    order.reserve(WORK_COUNT);
    std::atomic<int> inside{ 0 };
    std::atomic<bool> overlapped{ false };
    boost::latch done(1);
    util::hz_thread_pool pool(4);
    util::serial_queue queue(pool);

    for (int i = 0; i < WORK_COUNT; ++i) {
        queue.submit([&, i]() {
            if (inside.fetch_add(1) != 0) {
                overlapped = true;
            }
            // Without a lock: the queue alone keeps the threads apart
            order.push_back(i);
            inside.fetch_sub(1);
        });
    }
    queue.submit([&done]() { done.count_down(); });
    bool finished = opens_eventually(done);
    pool.close();

    ASSERT_TRUE(finished);
    ASSERT_FALSE(overlapped);
    ASSERT_EQ(static_cast<size_t>(WORK_COUNT), order.size());
    for (int i = 0; i < WORK_COUNT; ++i) {
        ASSERT_EQ(i, order[i]);
    }
}

TEST(serial_queue_test,
     work_from_several_threads_all_runs_and_keeps_each_thread_s_order)
{
    constexpr int THREAD_COUNT = 4;
    constexpr int WORK_COUNT = 2500;
    // Of each closure that ran: its thread, and its number among the ones of
    // that thread
    std::vector<std::pair<int, int>> order;
    order.reserve(THREAD_COUNT * WORK_COUNT);
    std::atomic<int> inside{ 0 };
    std::atomic<bool> overlapped{ false };
    boost::latch go(1);
    boost::latch done(1);
    util::hz_thread_pool pool(4);
    util::serial_queue queue(pool);

    std::vector<std::thread> threads;
    for (int thread = 0; thread < THREAD_COUNT; ++thread) {
        threads.emplace_back([&, thread]() {
            go.wait();
            for (int i = 0; i < WORK_COUNT; ++i) {
                queue.submit([&, thread, i]() {
                    if (inside.fetch_add(1) != 0) {
                        overlapped = true;
                    }
                    // Without a lock: the queue alone keeps the threads apart
                    order.emplace_back(thread, i);
                    inside.fetch_sub(1);
                });
            }
        });
    }
    go.count_down();
    for (auto& thread : threads) {
        thread.join();
    }
    queue.submit([&done]() { done.count_down(); });
    bool finished = opens_eventually(done);
    pool.close();

    ASSERT_TRUE(finished);
    ASSERT_FALSE(overlapped);
    ASSERT_EQ(static_cast<size_t>(THREAD_COUNT * WORK_COUNT), order.size());
    std::vector<int> next(THREAD_COUNT, 0);
    for (const auto& ran : order) {
        ASSERT_EQ(next[ran.first], ran.second) << "thread " << ran.first;
        ++next[ran.first];
    }
}

TEST(serial_queue_test, two_queues_run_beside_each_other)
{
    boost::latch b_ran(1);
    boost::latch done(1);
    std::atomic<bool> a_saw_b{ false };
    util::hz_thread_pool pool(2);
    util::serial_queue a(pool);
    util::serial_queue b(pool);

    a.submit([&]() {
        a_saw_b = opens_eventually(b_ran);
        done.count_down();
    });
    b.submit([&]() { b_ran.count_down(); });
    bool finished = opens_eventually(done);
    pool.close();

    ASSERT_TRUE(finished);
    ASSERT_TRUE(a_saw_b);
}

TEST(serial_queue_test, a_long_queue_lets_other_work_of_the_pool_run)
{
    constexpr int WORK_COUNT = 1000;
    boost::latch all_handed_over(1);
    boost::latch done(1);
    std::atomic<int> ran{ 0 };
    // How much work of the queue had run when the other work ran
    std::atomic<int> ran_before_other{ -1 };
    util::hz_thread_pool pool(1);
    util::serial_queue queue(pool);

    // Holds the queue up, or all of it could be over before the other work is
    // handed over
    queue.submit([&]() {
        all_handed_over.wait();
        ++ran;
    });
    for (int i = 1; i < WORK_COUNT - 1; ++i) {
        queue.submit([&ran]() { ++ran; });
    }
    queue.submit([&]() {
        ++ran;
        done.count_down();
    });
    pool.submit([&]() { ran_before_other = ran.load(); });
    all_handed_over.count_down();
    bool finished = opens_eventually(done);
    pool.close();

    ASSERT_TRUE(finished);
    ASSERT_EQ(WORK_COUNT, ran.load());
    ASSERT_GE(ran_before_other.load(), 0);
    ASSERT_LT(ran_before_other.load(), WORK_COUNT);
}

TEST(serial_queue_test, close_of_the_pool_runs_what_the_queue_was_handed_before)
{
    constexpr int WORK_COUNT = 1001;
    boost::latch go(1);
    std::vector<int> order;
    order.reserve(WORK_COUNT);
    util::hz_thread_pool pool(1);
    util::serial_queue queue(pool);

    queue.submit([&]() {
        go.wait();
        order.push_back(0);
    });
    for (int i = 1; i < WORK_COUNT; ++i) {
        queue.submit([&order, i]() { order.push_back(i); });
    }
    std::thread closer([&pool]() { pool.close(); });
    // So that the queue finds the pool closed when it hands itself over again
    WAIT_TRUE_EVENTUALLY(pool.closed());
    bool was_closed = pool.closed();
    go.count_down();
    closer.join();

    ASSERT_TRUE(was_closed);
    ASSERT_EQ(static_cast<size_t>(WORK_COUNT), order.size());
    for (int i = 0; i < WORK_COUNT; ++i) {
        ASSERT_EQ(i, order[i]);
    }
}

TEST(serial_queue_test, work_handed_over_during_the_drain_of_a_closed_pool_runs)
{
    constexpr int WORK_COUNT = 1001;
    boost::latch go(1);
    std::vector<int> order;
    order.reserve(WORK_COUNT + 1);
    util::hz_thread_pool pool(1);
    util::serial_queue queue(pool);

    queue.submit([&]() {
        go.wait();
        order.push_back(0);
    });
    for (int i = 1; i < WORK_COUNT; ++i) {
        queue.submit([&, i]() {
            order.push_back(i);
            if (i == 500) {
                // The pool is closed by now, and its thread still runs the
                // queue
                queue.submit([&]() { order.push_back(WORK_COUNT); });
            }
        });
    }
    std::thread closer([&pool]() { pool.close(); });
    // So that the closure hands the late one over to a closed pool
    WAIT_TRUE_EVENTUALLY(pool.closed());
    bool was_closed = pool.closed();
    go.count_down();
    closer.join();

    ASSERT_TRUE(was_closed);
    // The late one ran too, after all the others
    ASSERT_EQ(static_cast<size_t>(WORK_COUNT + 1), order.size());
    for (int i = 0; i <= WORK_COUNT; ++i) {
        ASSERT_EQ(i, order[i]);
    }
}

TEST(serial_queue_test, work_for_a_closed_pool_is_dropped)
{
    util::hz_thread_pool pool(1);
    util::serial_queue queue(pool);
    pool.close();
    auto guard = std::make_shared<int>(0);
    std::atomic<bool> ran{ false };

    queue.submit([guard, &ran]() { ran = true; });

    ASSERT_FALSE(ran);
    ASSERT_EQ(1, guard.use_count());
}

// A pool is declared before the timers that hand work to it: it must live
// longer. No test waits for a short time, since the host may be busy.

TEST(timer_thread_test, hands_work_over_after_the_delay_and_runs_none_itself)
{
    const std::chrono::seconds delay(2);
    boost::latch done(1);
    std::chrono::steady_clock::time_point ran_at;
    std::thread::id ran_on;
    bool ran_in_pool = false;
    util::hz_thread_pool pool(1);
    util::timer_thread timers;
    auto start = std::chrono::steady_clock::now();

    timers.submit_after(pool, delay, [&]() {
        ran_at = std::chrono::steady_clock::now();
        ran_on = std::this_thread::get_id();
        ran_in_pool = pool.running_in_this_thread();
        done.count_down();
    });
    bool finished = opens_eventually(done);
    timers.close();
    pool.close();

    ASSERT_TRUE(finished);
    ASSERT_GE(ran_at - start, delay);
    ASSERT_TRUE(ran_in_pool);
    ASSERT_NE(std::this_thread::get_id(), ran_on);
}

TEST(timer_thread_test, a_long_task_does_not_delay_another_timer)
{
    boost::latch second_ran(1);
    std::atomic<bool> first_saw_second{ false };
    util::hz_thread_pool pool(2);
    util::timer_thread timers;

    // A timer thread that ran this itself would never get to the second timer
    timers.submit_after(pool, std::chrono::milliseconds(0), [&]() {
        first_saw_second = opens_eventually(second_ran);
    });
    timers.submit_after(pool, std::chrono::milliseconds(50), [&second_ran]() {
        second_ran.count_down();
    });
    timers.close();
    pool.close();

    ASSERT_TRUE(first_saw_second);
}

TEST(timer_thread_test, close_waits_for_delayed_work)
{
    std::atomic<bool> ran{ false };
    util::hz_thread_pool pool(1);
    util::timer_thread timers;
    timers.submit_after(
      pool, std::chrono::milliseconds(200), [&ran]() { ran = true; });

    timers.close();
    pool.close();

    ASSERT_TRUE(ran);
}

TEST(timer_thread_test, work_scheduled_after_close_runs_on_the_caller)
{
    bool ran = false;
    std::thread::id ran_on;
    util::hz_thread_pool pool(1);
    util::timer_thread timers;
    timers.close();

    timers.submit_after(pool, std::chrono::seconds(10), [&]() {
        ran = true;
        ran_on = std::this_thread::get_id();
    });

    ASSERT_TRUE(ran);
    ASSERT_EQ(std::this_thread::get_id(), ran_on);
}

TEST(timer_thread_test, delayed_work_runs_beside_a_stream_of_frequent_work)
{
    std::atomic<bool> ran{ false };
    std::atomic<bool> ran_beside{ false };
    // Shorter than the wait for the end, so the stream ends in any case
    auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(100);
    boost::latch stream_runs(1);
    boost::latch done(1);
    util::hz_thread_pool pool(1);
    util::timer_thread timers;
    // Each run submits the next one, so there is always some
    std::function<void()> next = [&]() {
        stream_runs.try_count_down();
        if (ran || std::chrono::steady_clock::now() > deadline) {
            ran_beside = ran.load();
            done.count_down();
            return;
        }
        pool.submit_frequent([&next]() { next(); });
    };

    pool.submit_frequent([&next]() { next(); });
    // The only thread of the pool is in the stream when the timer expires
    bool stream_started = opens_eventually(stream_runs);
    timers.submit_after(
      pool, std::chrono::milliseconds(1), [&ran]() { ran = true; });
    bool finished = opens_eventually(done);
    timers.close();
    pool.close();

    ASSERT_TRUE(stream_started);
    ASSERT_TRUE(finished);
    ASSERT_TRUE(ran_beside);
}

// The race is not forced: many rounds make it likely, not certain.
TEST(timer_thread_test, work_scheduled_while_closing_is_not_lost)
{
    constexpr int ROUNDS = 500;
    constexpr int WORK_COUNT = 200;
    for (int round = 0; round < ROUNDS; ++round) {
        std::atomic<int> ran{ 0 };
        boost::latch started(1);
        util::hz_thread_pool pool(1);
        util::timer_thread timers;
        std::thread submitter([&]() {
            started.count_down();
            for (int i = 0; i < WORK_COUNT; ++i) {
                timers.submit_after(
                  pool, std::chrono::milliseconds(0), [&ran]() { ++ran; });
            }
        });

        started.wait();
        timers.close();
        submitter.join();
        pool.close();

        ASSERT_EQ(WORK_COUNT, ran.load()) << "round " << round;
    }
}

} // namespace test
} // namespace client
} // namespace hazelcast
