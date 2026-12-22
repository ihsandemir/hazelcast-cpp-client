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
#include <cstdint>
#include <memory>
#include <utility>

#include <boost/thread/future.hpp>

#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/util/export.h"
#include "hazelcast/util/lifetime_guard.h"

namespace hazelcast {
namespace client {
namespace spi {
namespace impl {

#ifdef __linux__
/// Sleeps as long as the word holds the value (futex wait).
HAZELCAST_API void
sleep_while_equal(std::atomic<std::int32_t>& word, std::int32_t value);

/// Wakes all threads which sleep on the word (futex wake).
HAZELCAST_API void
wake_sleepers(std::atomic<std::int32_t>& word);
#endif

/**
 * The receiver of the outcome of one invocation.
 *
 * The thread which reads the response from the socket delivers the outcome.
 * That thread must not run code which may block, such as a continuation of the
 * user. If there is such code to run, both methods return false and do nothing,
 * and the caller repeats the call on a user executor thread with may_block set.
 */
class invocation_result
{
public:
    virtual ~invocation_result() = default;

    /**
     * Keeps the owner alive until the outcome is no longer needed. The thread
     * which drops the outcome last frees the owner, and that is usually the
     * thread which allocated it.
     */
    virtual void set_owner(std::shared_ptr<void> owner) = 0;

    virtual bool set_value(
      const std::shared_ptr<protocol::ClientMessage>& response,
      bool may_block) = 0;

    virtual bool set_exception(const boost::exception_ptr& exception,
                               bool may_block) = 0;

    /**
     * Called when no outcome will be delivered: a thread which waits for the
     * outcome gets a broken promise.
     */
    virtual void abandon() = 0;
};

/**
 * Completes the future that the user holds with the response, and decodes the
 * value on the thread which reads it, like the Java client: the thread which
 * received the response neither decodes nor allocates the value. No
 * intermediate future is needed, and a thread waiting on the future is woken up
 * directly by the thread which received the response. If a continuation is
 * attached, the value is decoded before the continuation runs.
 *
 * The result is the shared state of the future, so a call allocates one object
 * for both. The future owns it; the invocation refers to it weakly, and the
 * result keeps the invocation alive (set_owner). Created with
 * make_decoded_result.
 */
template<typename T, typename Decoder>
class decoded_invocation_result final
  : public boost::detail::shared_state<T>
  , public invocation_result
{
public:
    /**
     * @param guard closed before the client destroys what the decoder uses;
     * null if the decoder uses nothing of the client
     */
    decoded_invocation_result(Decoder decoder,
                              std::shared_ptr<util::lifetime_guard> guard)
      : decoder_(std::move(decoder))
      , guard_(std::move(guard))
    {
    }

    void set_owner(std::shared_ptr<void> owner) override
    {
        owner_ = std::move(owner);
    }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->continuations.empty()) {
            // Without a continuation the value is decoded when it is read
            response_ = response;
            this->is_constructed = true;
            return finish(lock, may_block);
        }
        // A continuation was attached, possibly after the first call: the
        // value is decoded here, which only a call that may block does.
        response_ = nullptr;
        this->is_constructed = false;
        lock.unlock();
        if (!may_block) {
            return false;
        }
        try {
            response->wrap_for_read();
            set_decoded(*response, std::is_void<T>());
        } catch (...) {
            return set_exception(boost::current_exception(), may_block);
        }
        lock.lock();
        return finish(lock, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        this->set_exception_deferred(exception);
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return finish(lock, may_block);
    }

    void abandon() override
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->done || this->is_constructed) {
            return;
        }
        bool reader_sleeps = publish_to_sleeping_reader();
        this->mark_exceptional_finish_internal(
          boost::copy_exception(boost::broken_promise()), lock);
        lock.unlock();
        if (reader_sleeps) {
            wake_sleeping_readers();
        }
    }

    T get(boost::unique_lock<boost::mutex>& lock) override
    {
        decode(lock);
        return boost::detail::shared_state<T>::get(lock);
    }

    typename boost::detail::shared_state<T>::shared_future_get_result_type
    get_sh(boost::unique_lock<boost::mutex>& lock) override
    {
        decode(lock);
        return boost::detail::shared_state<T>::get_sh(lock);
    }

private:
    /**
     * Called with the mutex held, right before the outcome is made available.
     * @return whether wake_sleeping_readers has to be called after the mutex
     * is released
     */
    bool publish_to_sleeping_reader()
    {
        return wait_word_.exchange(2, std::memory_order_release) == 1;
    }

    void wake_sleeping_readers()
    {
#ifdef __linux__
        wake_sleepers(wait_word_);
#endif
    }

    /**
     * Sleeps until the outcome is there, on a futex word rather than on the
     * condition variable of the state. A thread which returns from a wait on a
     * condition variable holds a mutex that the kernel marked as contended, so
     * its next unlock is a system call that wakes nobody. Here the reader
     * makes one system call, and none if the outcome is already there.
     *
     * A boost thread which can be interrupted, and a state with a wait
     * callback, keep to the condition variable.
     */
    void sleep_until_outcome(boost::unique_lock<boost::mutex>& lock)
    {
#ifdef __linux__
        if (this->done || this->is_deferred_ || this->callback ||
            boost::this_thread::interruption_enabled()) {
            return;
        }
        wait_word_.store(1, std::memory_order_relaxed);
        lock.unlock();
        while (wait_word_.load(std::memory_order_acquire) == 1) {
            sleep_while_equal(wait_word_, 1);
        }
        lock.lock();
#else
        (void)lock;
#endif
    }

    void store(protocol::ClientMessage& message, std::false_type)
    {
        this->result = decoder_(message);
    }

    /// A response without a value
    void store(protocol::ClientMessage& message, std::true_type)
    {
        decoder_(message);
    }

    void leave_guard()
    {
        if (guard_) {
            guard_->leave();
        }
    }

    /// Decodes the response once, on the first thread which reads the value
    void decode(boost::unique_lock<boost::mutex>& lock)
    {
        sleep_until_outcome(lock);
        if (!this->done) {
            // An exception is thrown by the get of the state, which follows
            this->wait_internal(lock, false);
        }
        if (!response_) {
            return;
        }
        auto message = std::move(response_);
        response_.reset();
        try {
            if (guard_ && !guard_->enter()) {
                BOOST_THROW_EXCEPTION(exception::hazelcast_client_not_active(
                  "decoded_invocation_result::decode",
                  "The client was destroyed before the value was read"));
            }
            try {
                message->wrap_for_read();
                store(*message, std::is_void<T>());
            } catch (...) {
                leave_guard();
                throw;
            }
            leave_guard();
        } catch (...) {
            this->exception = boost::current_exception();
            throw;
        }
    }

    void set_decoded(protocol::ClientMessage& response, std::false_type)
    {
        this->set_value_deferred(decoder_(response));
    }

    void set_decoded(protocol::ClientMessage& response, std::true_type)
    {
        decoder_(response);
        this->set_value_deferred();
    }

    /// @param lock holds the mutex; released when the function returns
    bool finish(boost::unique_lock<boost::mutex>& lock, bool may_block)
    {
        if (this->continuations.empty() && this->external_waiters.empty()) {
            // Notify without the lock. Otherwise the thread which wakes up
            // blocks again right away, on the lock.
            bool reader_sleeps = publish_to_sleeping_reader();
            this->done = true;
            lock.unlock();
            this->waiters.notify_all();
            if (reader_sleeps) {
                wake_sleeping_readers();
            }
            return true;
        }
        if (!may_block && !this->continuations.empty()) {
            // If the repeated call never comes, abandon has to report a broken
            // promise.
            this->is_constructed = false;
            return false;
        }
        bool reader_sleeps = publish_to_sleeping_reader();
        this->mark_finished_internal(lock);
        lock.unlock();
        if (reader_sleeps) {
            wake_sleeping_readers();
        }
        return true;
    }

    /// The invocation, which lives as long as the outcome may be read
    std::shared_ptr<void> owner_;
    Decoder decoder_;
    std::shared_ptr<util::lifetime_guard> guard_;
    /// The response to decode when the value is read
    std::shared_ptr<protocol::ClientMessage> response_;
    /// 0: no reader sleeps on this word, 1: at least one does, 2: the outcome
    /// is there. Changed only with the mutex held.
    std::atomic<std::int32_t> wait_word_{ 0 };
};

template<typename T, typename Decoder>
boost::shared_ptr<decoded_invocation_result<T, Decoder>>
make_decoded_result(Decoder decoder,
                    std::shared_ptr<util::lifetime_guard> guard)
{
    return boost::make_shared<decoded_invocation_result<T, Decoder>>(
      std::move(decoder), std::move(guard));
}

/// @return the future of the result; to be called once
template<typename T, typename Decoder>
boost::future<T>
future_of(
  const boost::shared_ptr<decoded_invocation_result<T, Decoder>>& result)
{
    boost::future<T> future;
    future.future_ = result;
    return future;
}

/**
 * For a caller which does not need its pointer to the result any more: the
 * pointer becomes the pointer of the future, and no reference is counted.
 */
template<typename T, typename Decoder>
boost::future<T>
future_of(boost::shared_ptr<decoded_invocation_result<T, Decoder>>&& result)
{
    boost::future<T> future;
    future.future_ = std::move(result);
    return future;
}

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
