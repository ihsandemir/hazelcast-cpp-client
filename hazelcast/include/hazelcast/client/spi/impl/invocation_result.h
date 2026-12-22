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
};

/**
 * Completes the future that the user holds with the response, and decodes the
 * value on the thread which reads it, like the Java client: the thread which
 * received the response neither decodes nor allocates the value. No
 * intermediate future is needed, and a thread waiting on the future is woken up
 * directly by the thread which received the response. If a continuation is
 * attached, the value is decoded before the continuation runs.
 */
template<typename T, typename Decoder>
class decoded_invocation_result : public invocation_result
{
public:
    /**
     * @param guard closed before the client destroys what the decoder uses;
     * null if the decoder uses nothing of the client
     */
    decoded_invocation_result(Decoder decoder,
                              std::shared_ptr<util::lifetime_guard> guard)
      : state_owner_(boost::make_shared<owning_state>(std::move(decoder),
                                                      std::move(guard)))
      , state_(state_owner_)
    {
    }

    ~decoded_invocation_result() override
    {
        auto state = state_.lock();
        if (!state) {
            return;
        }
        boost::unique_lock<boost::mutex> lock(state->mutex);
        if (!state->done && !state->is_constructed) {
            bool reader_sleeps = state->publish_to_sleeping_reader();
            state->mark_exceptional_finish_internal(
              boost::copy_exception(boost::broken_promise()), lock);
            lock.unlock();
            if (reader_sleeps) {
                state->wake_sleeping_readers();
            }
        }
    }

    /// Can be called only once.
    boost::future<T> get_future()
    {
        boost::future<T> future;
        future.future_ = std::move(state_owner_);
        return future;
    }

    void set_owner(std::shared_ptr<void> owner) override
    {
        if (auto state = state_.lock()) {
            state->owner = std::move(owner);
        }
    }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        auto state = state_.lock();
        if (!state) {
            // Nobody waits for the outcome
            return true;
        }
        bool decode_later;
        {
            boost::lock_guard<boost::mutex> guard(state->mutex);
            // Without a continuation the value is decoded when it is read. If
            // one was attached after the first call, the repeated call decodes
            // here.
            decode_later = state->continuations.empty();
            state->response = decode_later ? response : nullptr;
            state->is_constructed = decode_later;
        }
        if (decode_later) {
            return finish(*state, may_block);
        }
        if (!may_block) {
            return false;
        }
        try {
            response->wrap_for_read();
            set_decoded(*state, *response, std::is_void<T>());
        } catch (...) {
            return set_exception(boost::current_exception(), may_block);
        }
        return finish(*state, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        auto state = state_.lock();
        if (!state) {
            return true;
        }
        state->set_exception_deferred(exception);
        return finish(*state, may_block);
    }

private:
    /// The future holds the owner, and the owner holds this result.
    struct owning_state : boost::detail::shared_state<T>
    {
        owning_state(Decoder d, std::shared_ptr<util::lifetime_guard> g)
          : decoder(std::move(d))
          , guard(std::move(g))
        {
        }

        std::shared_ptr<void> owner;
        Decoder decoder;
        std::shared_ptr<util::lifetime_guard> guard;
        /// The response to decode when the value is read
        std::shared_ptr<protocol::ClientMessage> response;

        /// 0: no reader sleeps on this word, 1: at least one does, 2: the
        /// outcome is there. Changed only with the mutex held.
        std::atomic<std::int32_t> wait_word{ 0 };

        /**
         * Called with the mutex held, right before the outcome is made
         * available.
         * @return whether wake_sleeping_readers has to be called after the
         * mutex is released
         */
        bool publish_to_sleeping_reader()
        {
            return wait_word.exchange(2, std::memory_order_release) == 1;
        }

        void wake_sleeping_readers()
        {
#ifdef __linux__
            wake_sleepers(wait_word);
#endif
        }

        /**
         * Sleeps until the outcome is there, on a futex word rather than on
         * the condition variable of the state. A thread which returns from a
         * wait on a condition variable holds a mutex that the kernel marked as
         * contended, so its next unlock is a system call that wakes nobody.
         * Here the reader makes one system call, and none if the outcome is
         * already there.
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
            wait_word.store(1, std::memory_order_relaxed);
            lock.unlock();
            while (wait_word.load(std::memory_order_acquire) == 1) {
                sleep_while_equal(wait_word, 1);
            }
            lock.lock();
#else
            (void)lock;
#endif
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

        void store(protocol::ClientMessage& message, std::false_type)
        {
            this->result = decoder(message);
        }

        /// A response without a value
        void store(protocol::ClientMessage& message, std::true_type)
        {
            decoder(message);
        }

        void leave_guard()
        {
            if (guard) {
                guard->leave();
            }
        }

        /// Decodes the response once, on the first thread which reads the value
        void decode(boost::unique_lock<boost::mutex>& lock)
        {
            sleep_until_outcome(lock);
            this->wait_internal(lock);
            if (!response) {
                return;
            }
            auto message = std::move(response);
            response.reset();
            try {
                if (guard && !guard->enter()) {
                    BOOST_THROW_EXCEPTION(
                      exception::hazelcast_client_not_active(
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
    };

    static void set_decoded(owning_state& state,
                            protocol::ClientMessage& response,
                            std::false_type)
    {
        state.set_value_deferred(state.decoder(response));
    }

    static void set_decoded(owning_state& state,
                            protocol::ClientMessage& response,
                            std::true_type)
    {
        state.decoder(response);
        state.set_value_deferred();
    }

    static bool finish(owning_state& state, bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(state.mutex);
        if (state.continuations.empty() && state.external_waiters.empty()) {
            // Notify without the lock. Otherwise the thread which wakes up
            // blocks again right away, on the lock.
            bool reader_sleeps = state.publish_to_sleeping_reader();
            state.done = true;
            lock.unlock();
            state.waiters.notify_all();
            if (reader_sleeps) {
                state.wake_sleeping_readers();
            }
            return true;
        }
        if (!may_block && !state.continuations.empty()) {
            // If the repeated call never comes, the destructor has to report a
            // broken promise.
            state.is_constructed = false;
            return false;
        }
        bool reader_sleeps = state.publish_to_sleeping_reader();
        state.mark_finished_internal(lock);
        lock.unlock();
        if (reader_sleeps) {
            state.wake_sleeping_readers();
        }
        return true;
    }

    // Owned until the future is taken
    boost::shared_ptr<owning_state> state_owner_;
    boost::weak_ptr<owning_state> state_;
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
