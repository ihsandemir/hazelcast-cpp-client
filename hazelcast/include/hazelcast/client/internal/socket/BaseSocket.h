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

#include <boost/asio.hpp>
#include <boost/format.hpp>
#include <boost/lockfree/queue.hpp>
#ifdef HZ_BUILD_WITH_SSL
// Avoid <boost/asio/ssl.hpp> because in Boost <= 1.83 it transitively
// includes rfc2818_verification, whose .ipp dereferences private
// ASN1_STRING fields that became opaque in OpenSSL 3.x and breaks the
// MSVC build. We use the modern host_name_verification instead, so pull
// in only the specific subheaders we actually need.
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream.hpp>
#endif

#include "hazelcast/client/socket.h"
#include "hazelcast/client/connection/Connection.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/socket_interceptor.h"

namespace hazelcast {
namespace client {
namespace internal {
namespace socket {

struct OutboundEntry
{
    int64_t correlation_id;
    std::shared_ptr<protocol::ClientMessage> message;
    std::shared_ptr<spi::impl::ClientInvocation> invocation;
};

template<typename T>
class BaseSocket : public hazelcast::client::socket
{
public:
    template<typename = std::enable_if<
               std::is_same<T, boost::asio::ip::tcp::socket>::value>>
    BaseSocket(boost::asio::ip::tcp::resolver& io_resolver,
               const address& addr,
               client::config::socket_options& socket_options,
               boost::asio::io_context& io,
               boost::asio::io_context& output_io,
               std::chrono::milliseconds& connect_timeout_in_millis)
      : socket_options_(socket_options)
      , remote_endpoint_(addr)
      , io_(io)
      , socket_strand_(io)
      , write_strand_(output_io)
      , connect_timeout_(connect_timeout_in_millis)
      , resolver_(io_resolver)
      , socket_(io)
      , write_queue_(WRITE_QUEUE_INITIAL_SIZE)
    {
    }

#ifdef HZ_BUILD_WITH_SSL

    template<typename CONTEXT,
             typename = std::enable_if<std::is_same<
               T,
               boost::asio::ssl::stream<boost::asio::ip::tcp::socket>>::value>>
    BaseSocket(boost::asio::ip::tcp::resolver& io_resolver,
               const address& addr,
               client::config::socket_options& socket_options,
               boost::asio::io_context& io,
               std::chrono::milliseconds& connect_timeout_in_millis,
               CONTEXT& context)
      : socket_options_(socket_options)
      , remote_endpoint_(addr)
      , io_(io)
      , socket_strand_(io)
      , write_strand_(io)
      , connect_timeout_(connect_timeout_in_millis)
      , resolver_(io_resolver)
      , socket_(io, context)
      , write_queue_(WRITE_QUEUE_INITIAL_SIZE)
    {
    }
#endif // HZ_BUILD_WITH_SSL

    ~BaseSocket() override
    {
        clear_batch();
        delete_queued_entries();
    }

    void connect(
      const std::shared_ptr<connection::Connection> connection) override
    {
        boost::asio::steady_timer connectTimer(io_);
        connectTimer.expires_after(connect_timeout_);
        connectTimer.async_wait([=](const boost::system::error_code& ec) {
            if (ec == boost::asio::error::operation_aborted) {
                return;
            }
            resolver_.cancel();
            close();
            return;
        });
        try {
            auto addresses =
              resolver_
                .async_resolve(remote_endpoint_.get_host(),
                               std::to_string(remote_endpoint_.get_port()),
                               boost::asio::use_future)
                .get();
            boost::asio::async_connect(
              socket_.lowest_layer(), addresses, boost::asio::use_future)
              .get();
            post_connect();
            connectTimer.cancel();
            set_socket_options(socket_options_);
            static constexpr const char* PROTOCOL_TYPE_BYTES = "CP2";
            boost::asio::write(socket_,
                               boost::asio::buffer(PROTOCOL_TYPE_BYTES, 3));
        } catch (...) {
            connectTimer.cancel();
            close();
            throw;
        }

        socket_.lowest_layer().non_blocking(true);
        do_read(std::move(connection));
    }

    bool enqueue_write(const std::shared_ptr<connection::Connection> connection,
                       OutboundEntry* entry,
                       bool write_through) override
    {
        write_queue_.push(entry);
        if (writing_.exchange(true)) {
            // The current writer checks the queue again before it stops.
            return true;
        }
        if (write_through && write_on_this_thread(connection)) {
            return false;
        }
        boost::asio::post(write_strand(), [this, connection]() {
            flush_write_queue(connection);
        });
        return false;
    }

    // always called from within the socket_strand_
    void close() override
    {
        boost::system::error_code ignored;
        {
            std::lock_guard<std::mutex> guard(close_mutex_);
            socket_.lowest_layer().close(ignored);
        }

        // Drain write queue to prevent memory leaks
        delete_queued_entries();
    }

    address get_address() const override
    {
        return address(
          socket_.lowest_layer().remote_endpoint().address().to_string(),
          remote_endpoint_.get_port());
    }

    /**
     *
     * This function is used to obtain the locally bound endpoint of the socket.
     *
     * @returns An address that represents the local endpoint of the socket.
     */
    boost::optional<address> local_socket_address() const override
    {
        boost::system::error_code ec;
        boost::asio::ip::basic_endpoint<boost::asio::ip::tcp> localEndpoint =
          socket_.lowest_layer().local_endpoint(ec);
        if (ec) {
            return boost::none;
        }
        return boost::optional<address>(
          address(localEndpoint.address().to_string(), localEndpoint.port()));
    }

    const address& get_remote_endpoint() const override
    {
        return remote_endpoint_;
    }

    boost::asio::io_context::strand& get_executor() noexcept override
    {
        return socket_strand_;
    }

protected:
    static constexpr std::size_t WRITE_QUEUE_INITIAL_SIZE = 128;

    void set_socket_options(const client::config::socket_options& options)
    {
        auto& lowestLayer = socket_.lowest_layer();

        lowestLayer.set_option(
          boost::asio::ip::tcp::no_delay(options.is_tcp_no_delay()));

        lowestLayer.set_option(
          boost::asio::socket_base::keep_alive(options.is_keep_alive()));

        lowestLayer.set_option(
          boost::asio::socket_base::reuse_address(options.is_reuse_address()));

        int lingerSeconds = options.get_linger_seconds();
        if (lingerSeconds > 0) {
            lowestLayer.set_option(
              boost::asio::socket_base::linger(true, lingerSeconds));
        }

        int bufferSize = options.get_buffer_size_in_bytes();
        if (bufferSize > 0) {
            lowestLayer.set_option(
              boost::asio::socket_base::receive_buffer_size(bufferSize));
            lowestLayer.set_option(
              boost::asio::socket_base::send_buffer_size(bufferSize));
        }

        // SO_NOSIGPIPE seems to be internally handled by asio on connect and
        // accept. no such option is defined at the api, hence not setting this
        // option
    }

    void do_read(const std::shared_ptr<connection::Connection> connection)
    {
        socket_.async_read_some(
          boost::asio::buffer(connection->read_handler.byte_buffer.ix(),
                              connection->read_handler.byte_buffer.remaining()),
          boost::asio::bind_executor(
            socket_strand_,
            [=](const boost::system::error_code& ec, std::size_t bytes_read) {
                if (ec) {
                    // prevent any exceptions
                    util::IOUtil::close_resource(
                      connection.get(),
                      (boost::format("Socket read error. %1% for %2%") % ec %
                       (*connection))
                        .str()
                        .c_str());
                    return;
                }

                connection->read_handler.byte_buffer.safe_increment_position(
                  bytes_read);

                connection->read_handler.handle();

                do_read(std::move(connection));
            }));
    }

    // @return true if there is nothing left to do for the writer
    bool stop_writing()
    {
        // An exchange and not a store, so that the entries pushed before a
        // failed attempt to become the writer are visible to empty().
        writing_.exchange(false);
        return write_queue_.empty() || writing_.exchange(true);
    }

    // Called by the writer on the thread of the caller. Writes as much as the
    // socket accepts. @return false if the strand has to continue the write.
    bool write_on_this_thread(
      const std::shared_ptr<connection::Connection>& connection)
    {
        fill_batch();
        boost::system::error_code ec;
        std::size_t written = 0;
        {
            std::lock_guard<std::mutex> guard(close_mutex_);
            written = send_now(socket_, batch_buffers_, ec);
        }
        if (!consume(written)) {
            return false;
        }
        clear_batch();
        connection->last_write_time(std::chrono::steady_clock::now());
        return stop_writing();
    }

    // Drops the written bytes from the batch. @return true if all are written
    bool consume(std::size_t written)
    {
        std::size_t done = 0;
        while (done < batch_buffers_.size() &&
               written >= batch_buffers_[done].size()) {
            written -= batch_buffers_[done++].size();
        }
        batch_buffers_.erase(batch_buffers_.begin(),
                             batch_buffers_.begin() + done);
        if (!batch_buffers_.empty()) {
            batch_buffers_.front() += written;
            return false;
        }
        return true;
    }

    // A plain socket is written on a strand of its own, on another thread than
    // the one that reads it. A TLS stream needs all its operations on one
    // strand.
    boost::asio::io_context::strand& write_strand()
    {
        return std::is_same<T, boost::asio::ip::tcp::socket>::value
                 ? write_strand_
                 : socket_strand_;
    }

    static std::size_t send_now(
      boost::asio::ip::tcp::socket& s,
      const std::vector<boost::asio::const_buffer>& buffers,
      boost::system::error_code& ec)
    {
        return s.write_some(buffers, ec);
    }

    template<typename S>
    static std::size_t send_now(S&,
                                const std::vector<boost::asio::const_buffer>&,
                                boost::system::error_code&)
    {
        return 0;
    }

    void clear_batch()
    {
        for (auto* entry : drain_batch_) {
            delete entry;
        }
        drain_batch_.clear();
        batch_buffers_.clear();
    }

    // Called by the writer: drain lock-free queue, batch into scatter-gather
    // buffers
    void fill_batch()
    {
        OutboundEntry* e;
        while (write_queue_.pop(e)) {
            drain_batch_.push_back(e);
        }

        // Correlation IDs already set and registered in global map by
        // caller thread (in invoke() + send()), matching Java client pattern.
        // Build scatter-gather buffers for batch write.
        batch_buffers_.clear();
        for (auto* entry : drain_batch_) {
            auto& datas = entry->message->get_buffer();
            for (const auto& data : datas) {
                batch_buffers_.emplace_back(boost::asio::buffer(data));
            }
        }
    }

    // Called by the writer on the strand
    void flush_write_queue(
      const std::shared_ptr<connection::Connection>& connection)
    {
        while (batch_buffers_.empty()) {
            fill_batch();
            if (batch_buffers_.empty() && stop_writing()) {
                return;
            }
        }

        write_batch(connection);
    }

    // Called by the writer on the write strand
    void write_batch(const std::shared_ptr<connection::Connection>& connection)
    {
        if (std::is_same<T, boost::asio::ip::tcp::socket>::value) {
            write_now(connection);
            return;
        }
        socket_.async_write_some(
          batch_buffers_,
          boost::asio::bind_executor(
            write_strand(),
            [this, connection](const boost::system::error_code& ec,
                               std::size_t bytes_written) {
                if (ec) {
                    fail_write(connection, ec);
                    return;
                }

                if (!consume(bytes_written)) {
                    write_batch(connection);
                    return;
                }
                clear_batch();
                connection->last_write_time(std::chrono::steady_clock::now());

                if (!stop_writing()) {
                    flush_write_queue(connection);
                }
            }));
    }

    // Writes a plain socket on the write strand without waiting: the socket is
    // non-blocking, and the strand waits for it only when it is full.
    void write_now(const std::shared_ptr<connection::Connection>& connection)
    {
        boost::system::error_code ec;
        std::size_t written = 0;
        bool done = false;
        {
            std::lock_guard<std::mutex> guard(close_mutex_);
            written = send_now(socket_, batch_buffers_, ec);
            if (!ec || ec == boost::asio::error::would_block) {
                done = consume(written);
                if (!done) {
                    // Under the lock, so that a close does not run meanwhile
                    socket_.lowest_layer().async_wait(
                      boost::asio::socket_base::wait_write,
                      boost::asio::bind_executor(
                        write_strand(),
                        [this, connection](const boost::system::error_code& e) {
                            if (e) {
                                fail_write(connection, e);
                                return;
                            }
                            write_now(connection);
                        }));
                    return;
                }
            }
        }
        if (!done) {
            fail_write(connection, ec);
            return;
        }
        clear_batch();
        connection->last_write_time(std::chrono::steady_clock::now());
        if (!stop_writing()) {
            // Posted, so that other sockets of the thread get their turn
            boost::asio::post(write_strand(), [this, connection]() {
                flush_write_queue(connection);
            });
        }
    }

    void fail_write(const std::shared_ptr<connection::Connection>& connection,
                    const boost::system::error_code& ec)
    {
        clear_batch();
        connection->close(
          (boost::format("Error %1% during batch write on connection %2%") %
           ec % *connection)
            .str());
        do {
            delete_queued_entries();
        } while (!stop_writing());
    }

    // The invocations of the entries are notified by the connection
    void delete_queued_entries()
    {
        OutboundEntry* e;
        while (write_queue_.pop(e)) {
            delete e;
        }
    }

    virtual void post_connect() {}

    client::config::socket_options& socket_options_;
    address remote_endpoint_;
    boost::asio::io_context& io_;
    boost::asio::io_context::strand socket_strand_;
    boost::asio::io_context::strand write_strand_;
    std::chrono::milliseconds connect_timeout_;
    boost::asio::ip::tcp::resolver& resolver_;
    T socket_;

    // Lock-free MPSC write queue: user threads push, IO strand drains
    boost::lockfree::queue<OutboundEntry*> write_queue_;

    // Strand-only state for batch writing
    std::atomic<bool> writing_{ false };
    std::mutex close_mutex_;
    std::vector<OutboundEntry*> drain_batch_;
    std::vector<boost::asio::const_buffer> batch_buffers_;
};
} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast
