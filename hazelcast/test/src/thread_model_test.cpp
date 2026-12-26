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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#endif

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/thread/future.hpp>
#include <boost/thread/latch.hpp>

#include <gtest/gtest.h>

#include <hazelcast/client/client_config.h>
#include <hazelcast/client/client_properties.h>
#include <hazelcast/client/connection/ClientConnectionManagerImpl.h>
#include <hazelcast/client/hazelcast_client.h>
#include <hazelcast/client/imap.h>
#include <hazelcast/client/spi/ClientContext.h>
#include <hazelcast/client/spi/impl/ClientExecutionServiceImpl.h>
#include <hazelcast/client/spi/impl/ClientInvocationServiceImpl.h>
#include <hazelcast/client/spi/impl/ClientResponseHandler.h>
#include <hazelcast/client/spi/impl/invocation_result.h>
#include <hazelcast/logger.h>
#include <hazelcast/util/hz_thread_pool.h>
#include <hazelcast/util/serial_queue.h>
#include <hazelcast/util/timer_thread.h>

#include "ClientTest.h"
#include "HazelcastServer.h"
#include "HazelcastServerFactory.h"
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

TEST(thread_idle_property_test, has_its_name_and_a_minute_as_default)
{
    ASSERT_EQ("hazelcast.client.internal.thread.idle.millis",
              client_properties::THREAD_IDLE_MILLIS);
    client_properties not_set({});
    client_properties set({ { client_properties::THREAD_IDLE_MILLIS, "200" } });

    ASSERT_EQ(60000, not_set.get_long(not_set.get_thread_idle_millis()));
    ASSERT_EQ(200, set.get_long(set.get_thread_idle_millis()));
}

class client_thread_count_test : public ClientTest
{
protected:
    /// The pools of such a client end a thread that got no work for 200 ms
    static client_config config_with_short_idle_time()
    {
        auto config = get_config();
        config.set_property(client_properties::THREAD_IDLE_MILLIS, "200");
        config.set_property(client_properties::IO_THREAD_COUNT, "1");
        return config;
    }

    static util::hz_thread_pool& user_executor(const hazelcast_client& client)
    {
        return spi::ClientContext(client)
          .get_client_execution_service()
          .get_user_executor();
    }

    /// The response threads that have started. They stay.
    static int response_threads(const hazelcast_client& client)
    {
        return static_cast<int>(spi::ClientContext(client)
                                  .get_invocation_service()
                                  .get_response_handler()
                                  .started_thread_count());
    }
};

/// Asks again and again, until the limit
template<typename Condition>
static bool
holds_eventually(Condition condition, std::chrono::seconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

#ifdef __linux__
/// The threads of this process
static int
thread_count()
{
    int count = 0;
    DIR* tasks = opendir("/proc/self/task");
    if (!tasks) {
        return -1;
    }
    while (auto* entry = readdir(tasks)) {
        if (entry->d_name[0] != '.') {
            ++count;
        }
    }
    closedir(tasks);
    return count;
}

/// The threads that the process has without the client that is to come
static int
thread_count_before_the_client()
{
    // ThreadSanitizer starts a thread of its own with the first thread of the
    // process, which is not one of the client
    std::thread([]() {}).join();
    return thread_count();
}

// What a client that does nothing keeps, with one IO thread and one member:
// 1 reading thread, 1 write thread, 1 thread of the resolver, the timer
// thread, and 1 thread of the internal executor, which has a task every
// 100 ms: 5. The internal executor gets a second thread for the idle time
// when two of its tasks are due at once. No response thread: one starts when
// the reading thread first leaves responses to it.
constexpr int IDLE_CLIENT_THREADS = 6;

// Less than the idle time that a pool has without the property, or the tests
// would pass without it. It is 200 times the idle time that they set, for a
// host that is busy.
constexpr std::chrono::seconds IDLE_THREADS_END_WITHIN{ 40 };

TEST_F(client_thread_count_test, an_idle_client_has_few_threads)
{
    HazelcastServer server(default_server_factory());
    const int before = thread_count_before_the_client();
    ASSERT_GT(before, 0);
    auto client = new_client(config_with_short_idle_time()).get();
    auto map = client.get_map(get_test_name()).get();
    map->put(1, 2).get();
    ASSERT_EQ(2, (map->get<int, int>(1).get().value_or(0)));

    int threads = 0;
    ASSERT_TRUE(holds_eventually(
      [&]() {
          threads = thread_count() - before;
          return threads <= IDLE_CLIENT_THREADS;
      },
      IDLE_THREADS_END_WITHIN))
      << threads << " threads";
    // One thread used the client: the reading thread kept every response
    ASSERT_EQ(0, response_threads(client));
}

TEST_F(client_thread_count_test, threads_come_back_after_a_burst_and_go_again)
{
    constexpr int CONTINUATIONS = 64;
    HazelcastServer server(default_server_factory());
    boost::latch release(1);
    const int before = thread_count_before_the_client();
    ASSERT_GT(before, 0);
    auto client = new_client(config_with_short_idle_time()).get();
    // The client cannot be destroyed while its threads wait
    std::shared_ptr<void> release_at_exit(
      nullptr, [&release](void*) { release.try_count_down(); });
    auto map = client.get_map(get_test_name()).get();
    map->put(0, 0).get();
    int threads = 0;
    // Without the response threads which the burst may start: they stay
    auto has_idle_threads_only = [&]() {
        threads = thread_count() - before - response_threads(client);
        return threads <= IDLE_CLIENT_THREADS;
    };
    ASSERT_TRUE(
      holds_eventually(has_idle_threads_only, IDLE_THREADS_END_WITHIN))
      << threads << " threads before the burst";

    // Each occupies a thread of the user executor, which may have 8 or more
    std::vector<boost::future<void>> continuations;
    for (int i = 0; i < CONTINUATIONS; ++i) {
        continuations.push_back(map->put(i, i).then(
          [&release](boost::future<boost::optional<int>>) { release.wait(); }));
    }
    ASSERT_TRUE(holds_eventually(
      [&]() {
          threads = thread_count() - before;
          return threads > IDLE_CLIENT_THREADS;
      },
      std::chrono::seconds(120)))
      << threads << " threads in the burst";
    release.count_down();
    for (auto& continuation : continuations) {
        ASSERT_EQ(boost::future_status::ready,
                  continuation.wait_for(boost::chrono::seconds(120)));
    }
    ASSERT_TRUE(
      holds_eventually(has_idle_threads_only, IDLE_THREADS_END_WITHIN))
      << threads << " threads after the burst";
}

TEST_F(client_thread_count_test, a_client_that_fails_to_start_leaves_no_thread)
{
    // Bound, but it does not listen: an attempt to connect to it is refused
    boost::asio::io_context context;
    boost::asio::ip::tcp::socket socket(
      context,
      boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(),
                                     0));
    auto config = get_config();
    config.get_network_config().add_address(
      address("127.0.0.1", socket.local_endpoint().port()));
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(1));
    // A thread that is left in a pool does not end by itself in this test
    config.set_property(client_properties::THREAD_IDLE_MILLIS, "3600000");
    const int before = thread_count_before_the_client();
    ASSERT_GT(before, 0);

    ASSERT_THROW(new_client(std::move(config)).get(), exception::illegal_state);

    int threads = 0;
    ASSERT_TRUE(holds_eventually(
      [&]() {
          threads = thread_count() - before;
          return threads <= 0;
      },
      std::chrono::seconds(120)))
      << threads << " threads";
}
#endif // __linux__

// Three reading threads, and as many write threads at most. The connection
// to the one member needs one of them: a write thread gets three connections
// before the next one starts.
TEST_F(client_thread_count_test, a_client_of_one_member_starts_one_write_thread)
{
    HazelcastServer server(default_server_factory());
    auto config = get_config();
    config.set_property(client_properties::IO_THREAD_COUNT, "3");
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map(get_test_name()).get();
    map->put(1, 2).get();
    ASSERT_EQ(2, (map->get<int, int>(1).get().value_or(0)));

    ASSERT_EQ(1U,
              spi::ClientContext(client)
                .get_connection_manager()
                .started_write_thread_count());
}

TEST_F(client_thread_count_test, the_idle_time_of_the_pools_is_the_property)
{
    using times = std::vector<std::chrono::milliseconds>;
    HazelcastServer server(default_server_factory());
    // What the service gives to the pools of the other services, and what the
    // two pools have that a test can reach
    auto idle_times_with = [](const std::string& value) {
        auto config = get_config();
        config.set_property(client_properties::THREAD_IDLE_MILLIS, value);
        auto client = new_client(std::move(config)).get();
        auto& service =
          spi::ClientContext(client).get_client_execution_service();
        return times{ service.thread_idle_time(),
                      service.get_user_executor().idle_time(),
                      service.get_schema_replication_executor().idle_time() };
    };

    ASSERT_EQ(times(3, std::chrono::milliseconds(200)), idle_times_with("200"));
    ASSERT_EQ(times(3, std::chrono::milliseconds(0)), idle_times_with("0"));
    // Not a time: the default
    ASSERT_EQ(times(3, std::chrono::minutes(1)), idle_times_with("-1"));
}

// The continuation must not wait for the shutdown, which waits for it. It
// runs on a thread that the pool started for it, and the shutdown ends that
// thread.
TEST_F(client_thread_count_test, shutdown_from_a_continuation_on_a_pool_thread)
{
    HazelcastServer server(default_server_factory());
    boost::latch called(1);
    boost::future<void> shut_down;
    bool ran_in_pool = false;
    auto client = new_client(config_with_short_idle_time()).get();
    auto& pool = user_executor(client);
    auto map = client.get_map(get_test_name()).get();

    auto continuation =
      map->put(1, 1).then([&](boost::future<boost::optional<int>>) {
          ran_in_pool = pool.running_in_this_thread();
          shut_down = client.shutdown();
          called.count_down();
      });

    ASSERT_TRUE(opens_eventually(called));
    ASSERT_EQ(boost::future_status::ready,
              shut_down.wait_for(boost::chrono::seconds(120)));
    ASSERT_TRUE(ran_in_pool);
    ASSERT_FALSE(client.get_lifecycle_service().is_running());
    ASSERT_EQ(0U, pool.thread_count());
}

// The shutdown ends the event threads too, but the one that runs the listener
// cannot wait for its own end.
TEST_F(client_thread_count_test, shutdown_from_a_listener_on_an_event_thread)
{
    HazelcastServer server(default_server_factory());
    for (const bool with_client : { true, false }) {
        boost::latch returned(1);
        boost::future<void> shut_down;
        bool on_client_thread = false;
        auto client = new_client(config_with_short_idle_time()).get();
        spi::ClientContext context(client);
        auto map = client.get_map(get_test_name()).get();
        auto on_added = [&](entry_event&&) {
            on_client_thread =
              client.get_lifecycle_service().running_in_this_thread() &&
              !user_executor(client).running_in_this_thread();
            if (with_client) {
                // Another thread shuts down, and waits for this one
                shut_down = client.shutdown();
            } else {
                client.get_lifecycle_service().shutdown();
            }
            returned.count_down();
        };
        map
          ->add_entry_listener(entry_listener().on_added(std::move(on_added)),
                               false)
          .get();

        // A key of its own, so that it is added. The client may shut down
        // before the response comes.
        auto put = map->put(with_client ? 1 : 2, 1);

        ASSERT_TRUE(opens_eventually(returned)) << "client: " << with_client;
        if (with_client) {
            ASSERT_EQ(boost::future_status::ready,
                      shut_down.wait_for(boost::chrono::seconds(120)));
        }
        ASSERT_TRUE(on_client_thread) << "client: " << with_client;
        ASSERT_FALSE(client.get_lifecycle_service().is_running());
        // The shutdown closes this one last. It logs what is thrown, such as
        // by a thread that joins itself, and does not get that far then.
        ASSERT_TRUE(context.get_client_execution_service()
                      .get_schema_replication_executor()
                      .closed())
          << "client: " << with_client;
    }
}

TEST_F(client_thread_count_test,
       a_blocked_continuation_for_each_thread_but_one_leaves_the_client_working)
{
    constexpr int POOL_SIZE = 4;
    HazelcastServer server(default_server_factory());
    boost::latch blocked(POOL_SIZE - 1);
    boost::latch release(1);
    boost::latch done(1);
    bool ran_in_pool = false;
    int value = 0;
    auto config = config_with_short_idle_time();
    config.set_executor_pool_size(POOL_SIZE);
    auto client = new_client(std::move(config)).get();
    // The client cannot be destroyed while its threads wait
    std::shared_ptr<void> release_at_exit(
      nullptr, [&release](void*) { release.try_count_down(); });
    auto& pool = user_executor(client);
    auto map = client.get_map(get_test_name()).get();
    map->put(1, 2).get();
    std::vector<boost::future<void>> continuations;
    for (int i = 0; i < POOL_SIZE - 1; ++i) {
        continuations.push_back(
          map->get<int, int>(1).then([&](boost::future<boost::optional<int>>) {
              blocked.count_down();
              release.wait();
          }));
    }
    ASSERT_TRUE(opens_eventually(blocked));

    // The pool starts its last thread for this while the others are blocked
    continuations.push_back(map->get<int, int>(1).then(
      [&](boost::future<boost::optional<int>> result) {
          ran_in_pool = pool.running_in_this_thread();
          value = result.get().value_or(0);
          done.count_down();
      }));

    ASSERT_TRUE(opens_eventually(done));
    ASSERT_TRUE(ran_in_pool);
    ASSERT_EQ(2, value);
}

// No cluster is needed for these: the test delivers the results.

// Whether the result comes before the thread sleeps, while it tells the pool,
// or after that is not forced: many rounds make each likely.
TEST(blocked_result_test, results_that_come_while_threads_of_a_pool_wait)
{
    constexpr int ROUNDS = 2000;
    constexpr int READERS = 3;
    std::atomic<int> sum{ 0 };
    util::hz_thread_pool pool(1, std::chrono::seconds(60), {}, 4);
    for (int round = 0; round < ROUNDS; ++round) {
        auto state = boost::make_shared<spi::impl::direct_state<int>>();
        auto future = spi::impl::future_of(state).share();
        auto done = std::make_shared<boost::latch>(READERS);
        for (int i = 0; i < READERS; ++i) {
            pool.submit([&sum, future, done]() {
                sum += future.get();
                done->count_down();
            });
        }
        std::this_thread::sleep_for(std::chrono::microseconds(round % 100));
        state->set_value(1, true);

        ASSERT_TRUE(opens_eventually(*done)) << "round " << round;
    }
    pool.close();

    ASSERT_EQ(ROUNDS * READERS, sum.load());
    ASSERT_EQ(0U, pool.blocked_count());
}

TEST(blocked_result_test, a_thread_of_a_pool_that_waits_is_replaced)
{
    boost::latch b_ran(1);
    boost::latch a_done(1);
    std::atomic<int> value{ 0 };
    auto state = boost::make_shared<spi::impl::direct_state<int>>();
    auto future = spi::impl::future_of(state).share();
    util::hz_thread_pool pool(1, std::chrono::seconds(60), {}, 4);
    pool.submit([&]() {
        value = future.get();
        a_done.count_down();
    });
    pool.submit([&b_ran]() { b_ran.count_down(); });

    // The result comes after that, so the first had to be replaced
    bool b_ran_meanwhile = opens_eventually(b_ran);
    state->set_value(1, true);

    ASSERT_TRUE(opens_eventually(a_done));
    ASSERT_TRUE(b_ran_meanwhile);
    ASSERT_EQ(1, value.load());
}

// Boost runs a deferred continuation on the thread that waits for it. That
// thread waits for the result, and not while it runs the continuation.
TEST(blocked_result_test, a_thread_that_runs_a_deferred_continuation_counts)
{
    for (const bool with_get : { true, false }) {
        const size_t not_run = 100;
        size_t blocked_inside = not_run;
        size_t blocked_after = not_run;
        boost::latch done(1);
        auto state = boost::make_shared<spi::impl::direct_state<int>>();
        auto future = spi::impl::future_of(state);
        util::hz_thread_pool pool(1, std::chrono::seconds(60), {}, 2);
        pool.submit([&]() {
            auto continuation =
              future.then(boost::launch::deferred, [&](boost::future<int> f) {
                  blocked_inside = pool.blocked_count();
                  return f.get();
              });
            if (with_get) {
                continuation.get();
            } else {
                continuation.wait();
            }
            blocked_after = pool.blocked_count();
            done.count_down();
        });
        // Until then the result is not there, and the thread waits for it
        bool waited =
          holds_eventually([&]() { return pool.blocked_count() == 1; },
                           std::chrono::seconds(120));
        state->set_value(1, true);
        bool finished = opens_eventually(done);
        pool.close();

        ASSERT_TRUE(waited) << "get: " << with_get;
        ASSERT_TRUE(finished) << "get: " << with_get;
        ASSERT_EQ(0U, blocked_inside) << "get: " << with_get;
        ASSERT_EQ(0U, blocked_after) << "get: " << with_get;
    }
}

TEST(blocked_result_test,
     a_thread_that_waits_for_the_deferred_continuation_of_another_is_blocked)
{
    boost::latch runs(1);
    boost::latch done(2);
    std::function<bool()> is_one_blocked;
    std::atomic<bool> only_the_other_is_blocked{ false };
    auto state = boost::make_shared<spi::impl::direct_state<int>>();
    auto continuation = spi::impl::future_of(state)
                          .then(boost::launch::deferred,
                                [&](boost::future<int> f) {
                                    runs.count_down();
                                    only_the_other_is_blocked =
                                      is_one_blocked();
                                    return f.get();
                                })
                          .share();
    state->set_value(1, true);
    util::hz_thread_pool pool(2, std::chrono::seconds(60), {}, 2);
    is_one_blocked = [&pool]() {
        return holds_eventually([&]() { return pool.blocked_count() == 1; },
                                std::chrono::seconds(120));
    };
    pool.submit([&]() {
        continuation.get();
        done.count_down();
    });
    pool.submit([&]() {
        opens_eventually(runs);
        continuation.get();
        done.count_down();
    });
    bool finished = opens_eventually(done);
    pool.close();

    ASSERT_TRUE(finished);
    ASSERT_TRUE(only_the_other_is_blocked);
}

class blocked_continuation_test : public ClientTest
{
protected:
    using int_future = boost::future<boost::optional<int>>;

    /// A client whose continuations have threads for as many at once
    static std::shared_ptr<hazelcast_client> client_with_threads(int count)
    {
        auto config = get_config();
        config.set_executor_pool_size(count);
        return { new hazelcast_client(new_client(std::move(config)).get()),
                 [](hazelcast_client* client) {
                     // After a failure a continuation may wait for ever, and
                     // the end of the client would wait for it
                     if (!HasFailure()) {
                         delete client;
                     }
                 } };
    }
};

TEST_F(blocked_continuation_test,
       a_continuation_that_waits_for_a_call_does_not_hold_up_the_next)
{
    HazelcastServer server(default_server_factory());
    boost::latch a_is_inside(1);
    boost::latch b_ran(1);
    boost::latch a_done(1);
    auto client = client_with_threads(1);
    auto map = client->get_map(get_test_name()).get();
    // Another thread that writes the key has to wait
    map->lock(1).get();
    auto a = map->get<int, int>(2).then([&](int_future) {
        a_is_inside.count_down();
        map->put(1, 2).get();
        a_done.count_down();
    });
    ASSERT_TRUE(opens_eventually(a_is_inside));

    auto b =
      map->get<int, int>(2).then([&b_ran](int_future) { b_ran.count_down(); });
    bool b_ran_meanwhile = opens_eventually(b_ran);
    map->unlock(1).get();

    ASSERT_TRUE(opens_eventually(a_done));
    ASSERT_TRUE(b_ran_meanwhile);
    ASSERT_EQ(2, (map->get<int, int>(1).get().value_or(0)));
}

TEST_F(
  blocked_continuation_test,
  continuations_that_create_data_structures_complete_on_a_pool_of_their_number)
{
    constexpr int THREADS = 2;
    HazelcastServer server(default_server_factory());
    // shared: after a failure the continuations still use them
    auto all_inside = std::make_shared<boost::latch>(THREADS);
    auto done = std::make_shared<boost::latch>(THREADS);
    auto client = client_with_threads(THREADS);
    auto* the_client = client.get();
    auto map = client->get_map(get_test_name()).get();
    std::vector<boost::future<void>> continuations;
    for (int i = 0; i < THREADS; ++i) {
        const auto name = get_test_name() + std::to_string(i);
        continuations.push_back(map->get<int, int>(1).then(
          [all_inside, done, the_client, name](int_future) {
              all_inside->count_down();
              // So that no thread is left
              opens_eventually(*all_inside);
              the_client->get_map(name).get();
              done->count_down();
          }));
    }

    ASSERT_TRUE(opens_eventually(*done));
}

// The continuation that is waited for has a thread of its own, which runs it
// already. Boost waits for it, and the client is told of the begin only.
TEST_F(
  blocked_continuation_test,
  a_continuation_that_waits_for_the_result_of_then_does_not_hold_up_the_next)
{
    HazelcastServer server(default_server_factory());
    boost::latch c_is_attached(1);
    boost::latch c_runs(1);
    boost::latch b_ran(1);
    boost::latch a_done(1);
    std::atomic<bool> c_saw_b{ false };
    auto client = client_with_threads(1);
    auto map = client->get_map(get_test_name()).get();
    // The result must not be there when the continuation is attached
    map->lock(1).get();
    auto a = map->get<int, int>(2).then([&](int_future) {
        auto c = map->put(1, 2).then(boost::launch::async, [&](int_future) {
            c_runs.count_down();
            c_saw_b = opens_eventually(b_ran);
        });
        c_is_attached.count_down();
        opens_eventually(c_runs);
        c.wait();
        a_done.count_down();
    });
    ASSERT_TRUE(opens_eventually(c_is_attached));
    map->unlock(1).get();

    auto b =
      map->get<int, int>(2).then([&b_ran](int_future) { b_ran.count_down(); });

    ASSERT_TRUE(opens_eventually(a_done));
    ASSERT_TRUE(c_saw_b);
}

// The waiting continuation has the only thread, and the one that it waits for
// needs another. get() is not here: it runs that one itself.
TEST_F(blocked_continuation_test,
       a_continuation_can_wait_in_each_of_these_ways_for_the_result_of_then)
{
    HazelcastServer server(default_server_factory());
    auto client = client_with_threads(1);
    auto map = client->get_map(get_test_name()).get();
    auto completes = [&](std::function<void(boost::future<int>)> wait) {
        // shared: after a failure the continuation still uses it
        auto done = std::make_shared<boost::latch>(1);
        auto a = map->get<int, int>(1).then([map, wait, done](int_future) {
            wait(map->get<int, int>(1).then([](int_future) { return 1; }));
            done->count_down();
        });
        return opens_eventually(*done);
    };

    ASSERT_TRUE(completes([](boost::future<int> f) { f.wait(); })) << "wait";
    ASSERT_TRUE(completes([](boost::future<int> f) { f.share().get(); }))
      << "shared_future";
    ASSERT_TRUE(completes([](boost::future<int> f) {
        // Longer than the test waits
        f.wait_for(boost::chrono::seconds(240));
    }))
      << "wait_for";
    ASSERT_TRUE(completes([](boost::future<int> f) {
        boost::promise<int> never;
        auto other = never.get_future();
        boost::wait_for_any(other, f);
    }))
      << "wait_for_any";
    ASSERT_TRUE(completes([](boost::future<int> f) { f.get_exception_ptr(); }))
      << "get_exception_ptr";
}

TEST_F(blocked_continuation_test,
       only_the_user_executor_of_a_client_has_extra_threads)
{
    HazelcastServer server(default_server_factory());
    auto client = client_with_threads(1);
    auto& service = spi::ClientContext(*client).get_client_execution_service();
    const size_t limit = util::hz_thread_pool::MAX_EXTRA_THREADS;

    ASSERT_EQ(256U, limit);
    ASSERT_EQ(limit, service.get_user_executor().max_extra_threads());
    ASSERT_EQ(0U,
              service.get_schema_replication_executor().max_extra_threads());
}

TEST_F(blocked_continuation_test,
       shutdown_ends_continuations_that_wait_for_a_call)
{
    constexpr int CONTINUATIONS = 3;
    HazelcastServer server(default_server_factory());
    auto client = client_with_threads(1);
    auto& service = spi::ClientContext(*client).get_client_execution_service();
    auto& pool = service.get_user_executor();
    auto map = client->get_map(get_test_name()).get();
    // Another thread that writes the key has to wait, and it is never unlocked
    map->lock(1).get();
    std::vector<boost::future<void>> continuations;
    for (int i = 0; i < CONTINUATIONS; ++i) {
        continuations.push_back(map->get<int, int>(2).then(
          [map](int_future) { map->put(1, 2).get(); }));
    }
    ASSERT_TRUE(
      holds_eventually([&]() { return pool.blocked_count() == CONTINUATIONS; },
                       std::chrono::seconds(120)));
    // Both are pending when the shutdown comes to them, which waits for the
    // delayed one
    auto delayed_ran = std::make_shared<std::atomic<bool>>(false);
    service.schedule([delayed_ran]() { *delayed_ran = true; },
                     std::chrono::seconds(2));
    service.schedule_with_repetition(
      []() {}, std::chrono::milliseconds(100), std::chrono::milliseconds(100));

    auto shut_down = client->shutdown();

    ASSERT_EQ(boost::future_status::ready,
              shut_down.wait_for(boost::chrono::seconds(120)));
    ASSERT_TRUE(*delayed_ran);
    for (auto& continuation : continuations) {
        ASSERT_EQ(boost::future_status::ready,
                  continuation.wait_for(boost::chrono::seconds(0)));
        // What a call gets that the shutdown ends
        ASSERT_THROW(continuation.get(),
                     exception::hazelcast_client_not_active);
    }
    ASSERT_EQ(0U, pool.thread_count());
}

class client_pool_watch_test : public ClientTest
{
protected:
    static const std::string& report_of_two_failures()
    {
        static const std::string text =
          "Could not start a thread of the client, work waits (2 failures so "
          "far). The process or its container may have reached its limit of "
          "threads.";
        return text;
    }

    /// The reports of failed starts that the client logs at level severe
    struct reports
    {
        std::mutex mutex;
        std::vector<std::string> lines;

        std::vector<std::string> get()
        {
            std::lock_guard<std::mutex> guard(mutex);
            return lines;
        }
    };

    static client_config config_that_keeps(std::shared_ptr<reports> kept)
    {
        auto config = get_config();
        config.get_logger_config().handler([kept](const std::string&,
                                                  const std::string&,
                                                  logger::level level,
                                                  const std::string& message) {
            if (level == logger::level::severe &&
                message.find("Could not start a thread") == 0) {
                std::lock_guard<std::mutex> guard(kept->mutex);
                kept->lines.push_back(message);
            }
        });
        return config;
    }

    /// For a pool that cannot start a thread, as at the limit of threads of
    /// the process, for as many calls as failures says
    static util::hz_thread_pool::thread_starter failing(std::atomic<int>& calls,
                                                        int failures)
    {
        return [&calls, failures](std::function<void()> run) {
            if (++calls <= failures) {
                throw std::system_error(std::make_error_code(
                  std::errc::resource_unavailable_try_again));
            }
            return std::thread(std::move(run));
        };
    }
};

// Nothing is handed to these pools after the start that failed, and they have
// no thread that could finish work: only the timer of the client comes back
// to them.
TEST_F(client_pool_watch_test,
       a_failed_start_is_tried_again_and_reported_once_for_each_pool)
{
    constexpr int FAILURES = 3;
    HazelcastServer server(default_server_factory());
    auto kept = std::make_shared<reports>();
    auto client = new_client(config_that_keeps(kept)).get();
    auto& service = spi::ClientContext(client).get_client_execution_service();
    std::atomic<int> calls_of_first{ 0 };
    std::atomic<int> calls_of_second{ 0 };
    boost::latch ran(2);
    util::hz_thread_pool first(
      1, std::chrono::seconds(600), failing(calls_of_first, FAILURES));
    util::hz_thread_pool second(
      1, std::chrono::seconds(600), failing(calls_of_second, FAILURES));
    // The first failure of each, before the timer of the client can look
    first.submit([&ran]() { ran.count_down(); });
    second.submit([&ran]() { ran.count_down(); });

    const auto start = std::chrono::steady_clock::now();
    service.watch(first);
    service.watch(second);
    bool both_ran = opens_eventually(ran);
    service.unwatch(first);
    service.unwatch(second);
    const auto watched_for = std::chrono::steady_clock::now() - start;

    ASSERT_TRUE(both_ran);
    ASSERT_EQ(FAILURES + 1, calls_of_first.load());
    ASSERT_EQ(FAILURES + 1, calls_of_second.load());
    ASSERT_EQ(static_cast<uint64_t>(FAILURES), first.failed_starts());
    ASSERT_EQ(static_cast<uint64_t>(FAILURES), second.failed_starts());
    // The first look of the timer at a pool is its second failure, and it is
    // reported, whatever was reported of the other pool
    auto lines = kept->get();
    ASSERT_EQ(2,
              std::count(lines.begin(), lines.end(), report_of_two_failures()));
    // The third failure comes a second later: too early for another report,
    // unless the host stood still for long
    constexpr std::chrono::seconds REPORT_PAUSE{ 10 };
    const auto reports_of_a_pool_at_most = 1 + watched_for / REPORT_PAUSE;
    ASSERT_LE(lines.size(), static_cast<size_t>(2 * reports_of_a_pool_at_most));
}

// A pool may be destroyed when unwatch() has returned
TEST_F(client_pool_watch_test,
       after_unwatch_the_timer_thread_does_not_use_the_pool)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    auto& service = spi::ClientContext(client).get_client_execution_service();
    boost::latch timer_is_in_the_pool(1);
    boost::latch release(1);
    std::atomic<int> calls{ 0 };
    std::atomic<int> calls_after_unwatch{ 0 };
    std::atomic<bool> unwatched{ false };
    // It never gets a thread. The first call is the hand-over below, the
    // second is the timer of the client, which is kept there.
    util::hz_thread_pool pool(
      1, std::chrono::seconds(600), [&](std::function<void()>) -> std::thread {
          if (unwatched) {
              ++calls_after_unwatch;
          }
          if (++calls == 2) {
              timer_is_in_the_pool.count_down();
              release.wait();
          }
          throw std::system_error(
            std::make_error_code(std::errc::resource_unavailable_try_again));
      });
    service.watch(pool);
    pool.submit([]() {});
    bool timer_came = opens_eventually(timer_is_in_the_pool);

    std::thread unwatcher([&]() {
        service.unwatch(pool);
        unwatched = true;
    });
    // Too short a time could hide the defect, but not fail the test
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    bool returned_while_in_use = unwatched;
    release.count_down();
    unwatcher.join();
    // The timer comes every second. As above for the time.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));

    ASSERT_TRUE(timer_came);
    ASSERT_FALSE(returned_while_in_use);
    // The timer may have come once more before unwatch() got its turn
    ASSERT_GE(calls.load(), 2);
    ASSERT_EQ(0, calls_after_unwatch.load());
    // Not watched any more: does nothing
    ASSERT_NO_THROW(service.unwatch(pool));
}

// The client always shuts its service down. One that is destroyed without
// that must not wait for ever for the timer of the watch, which is armed
// again every second.
TEST_F(client_pool_watch_test,
       a_service_that_is_destroyed_without_shutdown_ends_its_watch)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    spi::ClientContext context(client);
    auto* service =
      new spi::impl::ClientExecutionServiceImpl("second",
                                                context.get_client_properties(),
                                                1,
                                                context.get_lifecycle_service(),
                                                context.get_logger());
    service->start();
    auto destroyed = std::make_shared<boost::latch>(1);

    // On a thread that the test can leave behind if it never ends
    std::thread([service, destroyed]() {
        delete service;
        destroyed->count_down();
    }).detach();

    ASSERT_TRUE(opens_eventually(*destroyed));
}

// As above, for a task that repeats and that nobody cancelled. It runs when the
// destructor begins, and ends while the destructor waits for it.
TEST_F(client_pool_watch_test,
       a_service_that_is_destroyed_without_shutdown_ends_a_repeating_task)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    spi::ClientContext context(client);
    auto* service =
      new spi::impl::ClientExecutionServiceImpl("second",
                                                context.get_client_properties(),
                                                1,
                                                context.get_lifecycle_service(),
                                                context.get_logger());
    service->start();
    // shared: after a failure the task still uses them
    auto runs = std::make_shared<std::atomic<int>>(0);
    auto in_third_run = std::make_shared<boost::latch>(1);
    service->schedule_with_repetition(
      [runs, in_third_run]() {
          if (++*runs == 3) {
              in_third_run->count_down();
              // Too short a time could hide a defect, but not fail the test
              std::this_thread::sleep_for(std::chrono::milliseconds(500));
          }
      },
      std::chrono::milliseconds(1),
      std::chrono::milliseconds(1));
    ASSERT_TRUE(opens_eventually(*in_third_run));
    auto destroyed = std::make_shared<boost::latch>(1);

    // On a thread that the test can leave behind if it never ends
    std::thread([service, destroyed]() {
        delete service;
        destroyed->count_down();
    }).detach();

    ASSERT_TRUE(opens_eventually(*destroyed));
}

} // namespace test
} // namespace client
} // namespace hazelcast
