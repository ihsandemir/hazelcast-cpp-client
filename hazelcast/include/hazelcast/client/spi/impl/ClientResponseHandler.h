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
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "hazelcast/util/concurrency_detection.h"
#include "hazelcast/util/export.h"

namespace boost {
namespace asio {
class io_context;
}
} // namespace boost

namespace hazelcast {
class logger;

namespace client {
namespace protocol {
class ClientMessage;
}
namespace spi {
namespace impl {
class ClientInvocationServiceImpl;

struct ResponseEntry
{
    int64_t correlation_id;
    std::shared_ptr<protocol::ClientMessage> message;
    // The IO thread that read the message frees it
    boost::asio::io_context* io;
};

class HAZELCAST_API ClientResponseHandler
{
public:
    /**
     * @param dynamic process a response on the IO thread unless concurrency
     * is detected
     */
    ClientResponseHandler(ClientInvocationServiceImpl& invocation_service,
                          logger& lg,
                          int thread_count,
                          bool dynamic,
                          const util::concurrency_detection& detection);

    void start();

    void shutdown();

    /// True if the response threads process the responses now
    bool offloads() const;

    /// Processes the response on the calling thread
    void process(std::shared_ptr<protocol::ClientMessage> message);

    /**
     * Queues each response to the response thread correlation_id %
     * thread_count, with one lock and one wake-up per thread, and clears them.
     */
    void enqueue(
      std::vector<std::shared_ptr<protocol::ClientMessage>>& messages,
      boost::asio::io_context& io);

private:
    struct ResponseQueue
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<ResponseEntry> entries;
    };

    void run(int thread_index);

    void process_response(const ResponseEntry& entry);
    static void release(std::vector<ResponseEntry>& batch);

    ClientInvocationServiceImpl& invocation_service_;
    logger& logger_;
    int thread_count_;
    bool dynamic_;
    const util::concurrency_detection& detection_;
    std::vector<std::unique_ptr<ResponseQueue>> queues_;
    std::vector<std::thread> threads_;
    std::atomic<bool> running_{ false };
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
