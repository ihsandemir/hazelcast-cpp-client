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
#include <memory>
#include <thread>
#include <vector>

#include <boost/thread/latch.hpp>

#include <gtest/gtest.h>

#include <hazelcast/util/hz_thread_pool.h>
#include <hazelcast/util/serial_queue.h>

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
    go.count_down();
    closer.join();

    ASSERT_EQ(static_cast<size_t>(WORK_COUNT), order.size());
    for (int i = 0; i < WORK_COUNT; ++i) {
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

} // namespace test
} // namespace client
} // namespace hazelcast
