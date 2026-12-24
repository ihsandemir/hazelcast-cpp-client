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

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/thread/executors/executor.hpp>
#include <boost/thread/future.hpp>

#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/util/export.h"
#include "hazelcast/util/hz_thread_pool.h"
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
 * Tells a thread which waits for each of its calls from one which has several
 * of them in flight. The first one writes its request itself, which saves the
 * wake-up of the IO thread. The other one would spend its time in a system call
 * per request, while the IO thread writes all requests that are queued with
 * one.
 */
class HAZELCAST_API call_pattern
{
public:
    /**
     * Called for each request.
     * @param now the time in ns
     * @return true if this thread has made another call whose outcome it did
     * not read yet
     */
    static bool is_one_of_many(int64_t now);

    /// Called when this thread reads an outcome
    static void awaited();
};

/**
 * The executor of the futures which the client gives to the application. Boost
 * uses it for a continuation without a launch policy, which would get a new
 * thread otherwise.
 *
 * There is one for the process, which knows no client: a future of the client
 * launches its continuations itself, and a launch_scope then says where they
 * go. So nothing has to be freed with a client.
 */
class HAZELCAST_API default_executor final : public boost::executors::executor
{
public:
    /// Where the continuations go that this thread launches in the scope
    class HAZELCAST_API launch_scope
    {
    public:
        /**
         * @param here whether this thread runs them
         * @param pool runs them otherwise. If it is null or closed, each one
         * gets a new thread.
         * @param prepare called with the state on that other thread before the
         * continuation, if it is not null
         */
        launch_scope(
          bool here,
          util::hz_thread_pool* pool,
          void (*prepare)(boost::detail::shared_state_base*) = nullptr,
          boost::detail::shared_state_base* state = nullptr);
        ~launch_scope();

        launch_scope(const launch_scope&) = delete;
        launch_scope& operator=(const launch_scope&) = delete;

    private:
        friend class default_executor;

        const bool here_;
        util::hz_thread_pool* const pool_;
        void (*const prepare_)(boost::detail::shared_state_base*);
        boost::detail::shared_state_base* const state_;
        const launch_scope* const outer_;
    };

    /// The pointer counts no references
    static const boost::shared_ptr<boost::executors::executor>& instance();

    /// Whether the executor that Boost made for a continuation refers to this
    static bool is_behind(boost::executors::executor& of_continuation);

    void submit(work&& closure) override;
    void close() override {}
    bool closed() override;
    bool try_executing_one() override { return false; }

private:
    default_executor() = default;
};

/// What a result keeps alive as long as its outcome may be read
class HAZELCAST_API result_owner
{
public:
    virtual ~result_owner() = default;

    /// @return the user executor of the client, which the owner keeps alive
    virtual util::hz_thread_pool& user_executor() const = 0;
};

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
    virtual void set_owner(std::shared_ptr<result_owner> owner) = 0;

    /**
     * Whether the outcome is to be delivered even if the future is gone. Then
     * the invocation keeps the result alive until the outcome is there, and
     * calls set_owner only then.
     */
    virtual bool is_needed_without_future() const { return false; }

    /**
     * Whether set_value has much to do, not only to store the response. The
     * thread that reads the responses of a busy client leaves it to a response
     * thread then, since other responses would have to wait.
     */
    virtual bool is_costly_to_set() const { return false; }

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
 * The shared state of a future that the thread which received a response
 * completes: how a thread waits for the outcome, and how it is woken up.
 */
template<typename T>
class invocation_state : public boost::detail::shared_state<T>
{
public:
    invocation_state()
    {
        this->policy_ = boost::launch::executor;
        this->ex_ = default_executor::instance();
    }

    T get(boost::unique_lock<boost::mutex>& lock) override
    {
        sleep_until_outcome(lock);
        return boost::detail::shared_state<T>::get(lock);
    }

    typename boost::detail::shared_state<T>::shared_future_get_result_type
    get_sh(boost::unique_lock<boost::mutex>& lock) override
    {
        sleep_until_outcome(lock);
        return boost::detail::shared_state<T>::get_sh(lock);
    }

    /**
     * A thread which reads the value of the continuation has nothing to do
     * until the continuation has run, so it runs the continuation itself: see
     * run_for_reader. Boost calls the wait callback of a state before a thread
     * waits for it.
     */
    void set_continuation_ptr(
      boost::detail::shared_state_base::continuation_ptr_type continuation,
      boost::unique_lock<boost::mutex>& lock) override
    {
        const bool is_launched_here =
          continuation->policy_ == boost::launch::none;
        if (continuation->policy_ == boost::launch::executor &&
            default_executor::is_behind(*continuation->ex_)) {
            // Boost would let a continuation of this one refer to the executor
            // object of this one, and the next to that of the next, and use
            // them when they are freed
            continuation->policy_ = boost::launch::none;
        }
        if (!this->done) {
            // The state of an unwrap() is attached to its second future when
            // another thread may already wait for it. Boost locks the mutex of
            // a continuation before the one of its parent, so this must not
            // block. Without the callback the user executor runs it.
            boost::unique_lock<boost::mutex> own(continuation->mutex,
                                                 boost::try_to_lock);
            if (own.owns_lock()) {
                continuation->callback =
                  reader_of_continuation{ this->weak_from_this(),
                                          continuation.get() };
            }
        } else if (is_launched_here) {
            // With launch::sync or of an unwrap(): it is launched right here.
            // The state of an unwrap() is never ready if the value throws when
            // it is read. The others decode the value where they run: that may
            // wait for another request, which then() must not.
            decode_outcome();
        }
        // The owner of a result can come with the outcome, so it is not looked
        // at before. The continuation keeps this state until it has run.
        default_executor::launch_scope launching(
          false,
          this->done ? user_executor() : nullptr,
          &invocation_state::decode_before_launch,
          this);
        boost::detail::shared_state<T>::set_continuation_ptr(
          std::move(continuation), lock);
    }

protected:
    /**
     * set_value_deferred, but it constructs the value in the state. With Boost
     * 1.91 and later the assignment of an empty optional leaves the state
     * without a value.
     */
    template<typename Value>
    void emplace_deferred(Value&& value)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->has_value(lock)) {
            boost::throw_exception(boost::promise_already_satisfied());
        }
        this->result.emplace(std::forward<Value>(value));
        this->is_constructed = true;
    }

    /**
     * Called with the mutex held, right before the outcome is made available.
     * @return whether wake_sleeping_readers has to be called after the mutex
     * is released
     */
    bool publish_to_sleeping_reader()
    {
        return wait_word_.exchange(2, std::memory_order_release) == 1;
    }

    /**
     * Called with the mutex held and the outcome there, before a continuation
     * is launched on a thread which may block: decodes the value, so that the
     * continuation sees a failure of that as the exception of its future.
     */
    virtual void decode_outcome() {}

    /**
     * To be called only when the outcome is there: the owner of a result can
     * come with it, on another thread.
     * @return the user executor of the client, valid as long as this state, or
     * null if it is not known
     */
    virtual util::hz_thread_pool* user_executor() const { return nullptr; }

    /// Whether a thread sleeps in the get. Called with the mutex held.
    bool reader_sleeps() const
    {
        return wait_word_.load(std::memory_order_relaxed) == 1;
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
        if (!was_awaited_) {
            call_pattern::awaited();
        }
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
        {
            // This thread may block, so it needs no other one for a single
            // continuation
            default_executor::launch_scope launching(
              this->continuations.size() == 1, user_executor());
            this->mark_finished_internal(lock);
        }
        lock.unlock();
        if (reader_sleeps) {
            wake_sleeping_readers();
        }
        return true;
    }

private:
    /// The wait callback of a continuation
    struct reader_of_continuation
    {
        void operator()() const
        {
            // Boost marks the state as read before the get of a boost::future
            // waits. A wait which may end before the continuation has run,
            // such as wait_for, does not do that.
            if (continuation->is_valid_) {
                return;
            }
            if (auto parent = state.lock()) {
                static_cast<invocation_state*>(parent.get())
                  ->run_for_reader(continuation);
            }
        }

        boost::weak_ptr<boost::detail::shared_state_base> state;
        /// It owns this callback
        boost::detail::shared_state_base* continuation;
    };

    /**
     * Waits for the outcome and runs the continuation on this thread, whose
     * code waits for exactly that. So the outcome needs no user executor
     * thread, and the thread which received the response has only this one to
     * wake up. Does nothing if another thread is about to run the continuation.
     */
    void run_for_reader(boost::detail::shared_state_base* continuation)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        auto place = std::find_if(
          this->continuations.begin(),
          this->continuations.end(),
          [continuation](
            const boost::detail::shared_state_base::continuation_ptr_type&
              each) { return each.get() == continuation; });
        if (place == this->continuations.end()) {
            return;
        }
        auto taken = std::move(*place);
        this->continuations.erase(place);
        sleep_until_outcome(lock);
        // The continuation reads the value on this thread, which is the same
        // call and not another one
        was_awaited_ = true;
        try {
            this->wait_internal(lock, false);
        } catch (...) {
            // The thread was interrupted
            if (!this->done) {
                this->continuations.push_back(std::move(taken));
                throw;
            }
            launch(*taken, lock);
            throw;
        }
        launch(*taken, lock);
    }

    /// On the thread that is about to run a continuation without a launch
    /// policy, for which then() did not wait
    static void decode_before_launch(boost::detail::shared_state_base* state)
    {
        boost::unique_lock<boost::mutex> lock(state->mutex);
        static_cast<invocation_state*>(state)->decode_outcome();
    }

    /// @param lock holds the mutex; released when the function returns
    void launch(boost::detail::shared_state_base& continuation,
                boost::unique_lock<boost::mutex>& lock)
    {
        decode_outcome();
        lock.unlock();
        default_executor::launch_scope launching(true, nullptr);
        continuation.launch_continuation();
    }

    /// 0: no reader sleeps on this word, 1: at least one does, 2: the outcome
    /// is there. Changed only with the mutex held.
    std::atomic<std::int32_t> wait_word_{ 0 };
    /// Whether the thread which runs the continuation counted the call as
    /// awaited. Guarded by the mutex.
    bool was_awaited_{ false };
};

/**
 * Whether a decoder has something to do when the outcome arrives, even if the
 * caller does not read or even keep the future. Such a decoder defines:
 *
 * - using observes_arrival = void;
 * - void arrived(protocol::ClientMessage&): called with the response, before
 *   the future gets ready. What it throws is the exception of the future.
 * - boost::exception_ptr failed(const boost::exception_ptr&): called with the
 *   exception of the invocation. What it returns is the one of the future.
 * - void unread(protocol::ClientMessage&): called with the response if the
 *   last owner of the future drops it without reading the value.
 *
 * The functions may run on the thread which received the response, so they
 * must not block.
 */
template<typename Decoder, typename = void>
struct is_arrival_observer : std::false_type
{};

template<typename Decoder>
struct is_arrival_observer<Decoder, typename Decoder::observes_arrival>
  : std::true_type
{};

/**
 * Whether a decoder changes something of the caller besides the value it makes,
 * such as a container which the call fills. The change is there as soon as the
 * future is ready, also for a caller which only waits for the future: unless a
 * thread sleeps in the get of a boost::future, and so decodes right away, a
 * user executor thread decodes the response before the future gets ready. A
 * sleeper in the get of a boost::shared_future does not count: another thread
 * may wait for the same future without reading it. The change is made even if
 * nobody keeps the future. Such a decoder defines: using changes_caller = void;
 */
template<typename Decoder, typename = void>
struct is_caller_changer : std::false_type
{};

template<typename Decoder>
struct is_caller_changer<Decoder, typename Decoder::changes_caller>
  : std::true_type
{};

/// Makes a decoder of a function which changes something of the caller
template<typename F>
struct caller_changer
{
    using changes_caller = void;

    auto operator()(protocol::ClientMessage& response)
      -> decltype(std::declval<F&>()(response))
    {
        return f(response);
    }

    F f;
};

/**
 * Completes the future that the user holds with the response, and decodes the
 * value on the thread which reads it, like the Java client: the thread which
 * received the response neither decodes nor allocates the value. No
 * intermediate future is needed, and a thread waiting on the future is woken up
 * directly by the thread which received the response. If a continuation is
 * attached before the response arrives, the value is decoded before the
 * continuation is launched. If the response is there already, that is so for a
 * continuation with launch::sync or without a policy; the others decode the
 * value when they read it.
 *
 * The result is the shared state of the future, so a call allocates one object
 * for both. The future owns it; the invocation refers to it weakly, and the
 * result keeps the invocation alive (set_owner). Created with
 * make_decoded_result.
 */
template<typename T, typename Decoder>
class decoded_invocation_result final
  : public invocation_state<T>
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

    ~decoded_invocation_result() override
    {
        if (response_) {
            notify_unread(is_observer());
        }
    }

    void set_owner(std::shared_ptr<result_owner> owner) override
    {
        owner_ = std::move(owner);
    }

    bool is_needed_without_future() const override
    {
        // The caller may look at what the decoder changes, and not at the value
        return is_observer::value || is_caller_changer<Decoder>::value;
    }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        try {
            notify_arrived(*response, is_observer());
        } catch (...) {
            this->exception = boost::current_exception();
        }
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (is_observer::value && this->exception) {
            // The decoder refused the response when it arrived
            this->is_constructed = true;
            return this->finish(lock, may_block);
        }
        if (this->continuations.empty() &&
            (!is_caller_changer<Decoder>::value ||
             (has_only_reader_ && this->reader_sleeps()))) {
            // Without a continuation the value is decoded when it is read
            response_ = response;
            this->is_constructed = true;
            return this->finish(lock, may_block);
        }
        // A continuation was attached, possibly after the first call, or the
        // decoder has to run first: the value is decoded here, which only a
        // call that may block does.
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
            return finish_with(boost::current_exception(), may_block);
        }
        lock.lock();
        return this->finish(lock, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        return finish_with(notify_failed(exception, is_observer()), may_block);
    }

    void abandon() override
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->done || this->is_constructed) {
            return;
        }
        bool reader_sleeps = this->publish_to_sleeping_reader();
        default_executor::launch_scope launching(false, user_executor());
        this->mark_exceptional_finish_internal(
          boost::copy_exception(boost::broken_promise()), lock);
        lock.unlock();
        if (reader_sleeps) {
            this->wake_sleeping_readers();
        }
    }

    T get(boost::unique_lock<boost::mutex>& lock) override
    {
        has_only_reader_ = true;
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
    using is_observer = is_arrival_observer<Decoder>;

    bool finish_with(const boost::exception_ptr& exception, bool may_block)
    {
        this->set_exception_deferred(exception);
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return this->finish(lock, may_block);
    }

    void notify_arrived(protocol::ClientMessage&, std::false_type) {}

    void notify_arrived(protocol::ClientMessage& response, std::true_type)
    {
        // The call which delivers the outcome may be repeated
        if (!notified_) {
            notified_ = true;
            response.wrap_for_read();
            decoder_.arrived(response);
        }
    }

    static const boost::exception_ptr& notify_failed(
      const boost::exception_ptr& exception,
      std::false_type)
    {
        return exception;
    }

    boost::exception_ptr notify_failed(const boost::exception_ptr& exception,
                                       std::true_type)
    {
        if (notified_) {
            return this->exception;
        }
        notified_ = true;
        return decoder_.failed(exception);
    }

    void notify_unread(std::false_type) {}

    void notify_unread(std::true_type)
    {
        if (guard_ && !guard_->enter()) {
            return;
        }
        try {
            response_->wrap_for_read();
            decoder_.unread(*response_);
        } catch (...) {
            // Nobody is left to tell
        }
        leave_guard();
    }

    void store(protocol::ClientMessage& message, std::false_type)
    {
        this->result.emplace(decoder_(message));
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
        this->sleep_until_outcome(lock);
        if (!this->done) {
            // An exception is thrown by the get of the state, which follows
            this->wait_internal(lock, false);
        }
        decode_response();
    }

    void decode_outcome() override
    {
        try {
            decode_response();
        } catch (...) {
            // It is the exception of the state now
        }
    }

    void decode_response()
    {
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
        this->emplace_deferred(decoder_(response));
    }

    void set_decoded(protocol::ClientMessage& response, std::true_type)
    {
        decoder_(response);
        this->set_value_deferred();
    }

    util::hz_thread_pool* user_executor() const override
    {
        return owner_ ? &owner_->user_executor() : nullptr;
    }

    /// The invocation, which lives as long as the outcome may be read
    std::shared_ptr<result_owner> owner_;
    Decoder decoder_;
    std::shared_ptr<util::lifetime_guard> guard_;
    /// The response to decode when the value is read
    std::shared_ptr<protocol::ClientMessage> response_;
    /// Whether an arrival observer was told about the outcome
    bool notified_{ false };
    /// Whether the thread which reads the value has the only future of it.
    /// Guarded by the mutex of the state.
    bool has_only_reader_{ false };
};

template<typename T, typename Decoder>
boost::shared_ptr<decoded_invocation_result<T, Decoder>>
make_decoded_result(Decoder decoder,
                    std::shared_ptr<util::lifetime_guard> guard)
{
    return boost::make_shared<decoded_invocation_result<T, Decoder>>(
      std::move(decoder), std::move(guard));
}

/// For a caller which reads the response itself
struct whole_response
{
    protocol::ClientMessage operator()(protocol::ClientMessage& response) const
    {
        return response;
    }
};

inline boost::shared_ptr<
  decoded_invocation_result<protocol::ClientMessage, whole_response>>
make_message_result()
{
    return make_decoded_result<protocol::ClientMessage>(whole_response(),
                                                        nullptr);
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

/**
 * For an operation that has something to do when its outcome arrives, such as
 * bookkeeping of the client, whether or not the caller reads or even keeps the
 * future. Created with make_handled_result.
 *
 * The response handler runs on the thread which received the response, so it
 * must not block. The exception handler may block, for instance to repeat the
 * operation: it runs on a user executor thread. What a handler returns is the
 * value of the future, and what it throws is its exception.
 */
template<typename T, typename OnResponse, typename OnException>
class handled_invocation_result final
  : public invocation_state<T>
  , public invocation_result
{
public:
    handled_invocation_result(OnResponse on_response, OnException on_exception)
      : on_response_(std::move(on_response))
      , on_exception_(std::move(on_exception))
    {
    }

    void set_owner(std::shared_ptr<result_owner> owner) override
    {
        owner_ = std::move(owner);
    }

    bool is_needed_without_future() const override { return true; }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        if (!handled_) {
            response->wrap_for_read();
            handle(on_response_, *response);
        }
        return finish_handled(may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        if (!handled_) {
            if (!may_block) {
                return false;
            }
            handle(on_exception_, exception);
        }
        return finish_handled(may_block);
    }

    void abandon() override
    {
        set_exception(boost::copy_exception(boost::broken_promise()), true);
    }

private:
    template<typename Handler, typename Outcome>
    void handle(Handler& handler, Outcome& outcome)
    {
        handled_ = true;
        try {
            store(handler, outcome, std::is_void<T>());
        } catch (...) {
            this->set_exception_deferred(boost::current_exception());
        }
    }

    template<typename Handler, typename Outcome>
    void store(Handler& handler, Outcome& outcome, std::false_type)
    {
        this->emplace_deferred(handler(outcome));
    }

    template<typename Handler, typename Outcome>
    void store(Handler& handler, Outcome& outcome, std::true_type)
    {
        handler(outcome);
        this->set_value_deferred();
    }

    bool finish_handled(bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return this->finish(lock, may_block);
    }

    util::hz_thread_pool* user_executor() const override
    {
        return owner_ ? &owner_->user_executor() : nullptr;
    }

    OnResponse on_response_;
    OnException on_exception_;
    /// The invocation, once the outcome is there
    std::shared_ptr<result_owner> owner_;
    /// Whether a handler ran. The invocation delivers from one thread at a
    /// time.
    bool handled_{ false };
};

template<typename T, typename OnResponse, typename OnException>
boost::shared_ptr<handled_invocation_result<T, OnResponse, OnException>>
make_handled_result(OnResponse on_response, OnException on_exception)
{
    return boost::make_shared<
      handled_invocation_result<T, OnResponse, OnException>>(
      std::move(on_response), std::move(on_exception));
}

/// @return the future of the result; to be called once
template<typename T, typename OnResponse, typename OnException>
boost::future<T>
future_of(const boost::shared_ptr<
          handled_invocation_result<T, OnResponse, OnException>>& result)
{
    boost::future<T> future;
    future.future_ = result;
    return future;
}

/**
 * The state of a future whose outcome does not come from an invocation of its
 * own. Like invocation_result: the methods with may_block return false and do
 * nothing if there is a continuation that a thread which must not block may not
 * run; the call is then repeated on a user executor thread with may_block set.
 */
template<typename T>
class direct_state final : public invocation_state<T>
{
public:
    /// @param user_executor null if it is not known: each continuation without
    /// a launch policy then gets a new thread
    explicit direct_state(
      std::shared_ptr<util::hz_thread_pool> user_executor = nullptr)
      : user_executor_(std::move(user_executor))
    {
    }

    template<typename Value>
    bool set_value(const Value& value, bool may_block)
    {
        this->emplace_deferred(value);
        return finish_deferred(may_block);
    }

    bool set_exception(const boost::exception_ptr& exception, bool may_block)
    {
        this->set_exception_deferred(exception);
        return finish_deferred(may_block);
    }

    /// Takes the outcome of a ready future; finish_deferred makes it available
    void take_deferred(boost::future<T>& from)
    {
        try {
            take(from, std::is_void<T>());
        } catch (...) {
            this->set_exception_deferred(boost::current_exception());
        }
    }

    bool finish_deferred(bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return this->finish(lock, may_block);
    }

    /**
     * For a ready state which no future refers to any more.
     * @return false if it is not as good as a new one
     */
    bool can_be_used_again()
    {
        this->is_valid_ = true;
        return !this->exception && !this->callback &&
               this->continuations.empty() && this->external_waiters.empty();
    }

    /// Counts no reference if it is the same as before
    template<typename Owner>
    void set_user_executor(const std::shared_ptr<Owner>& owner,
                           util::hz_thread_pool* user_executor)
    {
        // This state keeps the owner, so another one has another address
        if (user_executor_.get() != user_executor) {
            user_executor_ = { owner, user_executor };
        }
    }

    /// For a state which no future refers to yet: takes no lock. Without an
    /// argument for void.
    template<typename... Value>
    void make_ready(Value&&... value)
    {
        emplace(std::forward<Value>(value)...);
        this->is_constructed = true;
        this->done = true;
    }

    /// As make_ready
    void make_exceptional(boost::exception_ptr exception)
    {
        this->exception = std::move(exception);
        this->is_constructed = true;
        this->done = true;
    }

private:
    void take(boost::future<T>& from, std::false_type)
    {
        this->emplace_deferred(from.get());
    }

    void take(boost::future<T>& from, std::true_type)
    {
        from.get();
        this->set_value_deferred();
    }

    void emplace() {}

    template<typename Value>
    void emplace(Value&& value)
    {
        this->result.emplace(std::forward<Value>(value));
    }

    util::hz_thread_pool* user_executor() const override
    {
        return user_executor_.get();
    }

    std::shared_ptr<util::hz_thread_pool> user_executor_;
};

/// @return the future of the state; to be called once
template<typename T>
boost::future<T>
future_of(const boost::shared_ptr<direct_state<T>>& state)
{
    boost::future<T> future;
    future.future_ = state;
    return future;
}

template<typename T>
boost::future<T>
future_of(boost::shared_ptr<direct_state<T>>&& state)
{
    boost::future<T> future;
    future.future_ = std::move(state);
    return future;
}

/**
 * boost::make_ready_future without a promise and the locks of it, for a future
 * that the application gets.
 * @param user_executor @see direct_state
 */
template<typename T>
boost::future<T>
ready_future(
  T value,
  const std::shared_ptr<util::hz_thread_pool>& user_executor = nullptr)
{
    auto state = boost::make_shared<direct_state<T>>(user_executor);
    state->make_ready(std::move(value));
    return future_of(std::move(state));
}

inline boost::future<void>
ready_void_future(const std::shared_ptr<util::hz_thread_pool>& user_executor)
{
    auto state = boost::make_shared<direct_state<void>>(user_executor);
    state->make_ready();
    return future_of(std::move(state));
}

template<typename T>
boost::future<T>
exceptional_future(boost::exception_ptr exception,
                   const std::shared_ptr<util::hz_thread_pool>& user_executor)
{
    auto state = boost::make_shared<direct_state<T>>(user_executor);
    state->make_exceptional(std::move(exception));
    return future_of(std::move(state));
}

/**
 * For a future that Boost made and the application gets: a continuation
 * without a launch policy runs on the user executor, as for the other futures
 * of the client.
 */
template<typename T>
boost::future<T>
on_user_executor(boost::future<T> from,
                 const std::shared_ptr<util::hz_thread_pool>& user_executor)
{
    auto state = boost::make_shared<direct_state<T>>(user_executor);
    auto future = future_of(state);
    from.then(boost::launch::sync,
              [state, user_executor](boost::future<T> outcome) {
                  state->take_deferred(outcome);
                  // This may be the only thread for something else
                  if (!state->finish_deferred(false)) {
                      user_executor->submit_frequent(
                        [state]() { state->finish_deferred(true); });
                  }
              });
    return future;
}

/**
 * Keeps the last state of ready_future_of_thread, and with that the mutex, the
 * condition variable and the memory of it.
 */
template<typename T>
class spare_state
{
public:
    template<typename Owner>
    static boost::shared_ptr<direct_state<T>> take(
      const std::shared_ptr<Owner>& owner,
      util::hz_thread_pool* user_executor)
    {
        auto make_state = [&] {
            return boost::make_shared<direct_state<T>>(
              std::shared_ptr<util::hz_thread_pool>(owner, user_executor));
        };
        if (is_destroyed()) {
            return make_state();
        }
        static thread_local spare_state spare;
        // With a count of one no future has it, on any thread
        if (!spare.state_ || spare.state_.use_count() != 1 ||
            !spare.state_->can_be_used_again()) {
            spare.state_ = make_state();
        } else {
            spare.state_->set_user_executor(owner, user_executor);
        }
        return spare.state_;
    }

private:
    spare_state() = default;

    ~spare_state() { is_destroyed() = true; }

    /// Another object of a thread which ends may still make a future
    static bool& is_destroyed()
    {
        static thread_local bool destroyed = false;
        return destroyed;
    }

    boost::shared_ptr<direct_state<T>> state_;
};

/**
 * Like ready_future, but uses the state of the last future again which this
 * thread got here, unless that is still in use. A value which nobody took out
 * of its future is freed later than the future: by the next call or when the
 * thread ends. So this is for small values without a destructor of the user.
 * The thread also keeps the user executor of the last client it was called for.
 * @param owner keeps the executor alive
 */
template<typename T, typename Owner>
boost::future<T>
ready_future_of_thread(T value,
                       const std::shared_ptr<Owner>& owner,
                       util::hz_thread_pool* user_executor)
{
    auto state = spare_state<T>::take(owner, user_executor);
    state->make_ready(std::move(value));
    return future_of(std::move(state));
}

/**
 * Collects the responses of several invocations and completes one result when
 * the last of them arrived. A call which the client splits into an invocation
 * per partition needs neither a thread which waits for all of them nor a
 * continuation on each: boost::when_all starts a thread per call for futures
 * which are not deferred.
 *
 * Each invocation gets a part of the collector as its result. The thread which
 * delivers the last outcome completes the target: with the first exception in
 * the order of the parts if there is one, else with a value, which the decoder
 * of the target makes from the responses when it is read.
 *
 * The decoder of the target holds the collector, see future_of_collected. The
 * collector refers to the target weakly, as an invocation does to its result.
 */
class response_collector
{
public:
    /// @param count the number of invocations, at least one
    explicit response_collector(std::size_t count)
      : parts_(count)
      , pending_(count)
    {
        for (auto& each : parts_) {
            each.collector_ = this;
        }
    }

    response_collector(const response_collector&) = delete;
    response_collector& operator=(const response_collector&) = delete;

    /// To be called before the first invocation is started
    void deliver_to(const boost::shared_ptr<invocation_result>& target)
    {
        target_ = target;
    }

    /// @return the result for the invocation at the index; it shares the
    /// ownership of the collector
    static boost::shared_ptr<invocation_result> part_result(
      const boost::shared_ptr<response_collector>& self,
      std::size_t index)
    {
        return boost::shared_ptr<invocation_result>(self, &self->parts_[index]);
    }

    /// Calls f with each response, in the order of the parts. For the decoder
    /// of the target, which runs after every response arrived.
    template<typename F>
    void for_each_response(F f)
    {
        for (auto& each : parts_) {
            each.response_->wrap_for_read();
            f(*each.response_);
        }
    }

private:
    class part final : public invocation_result
    {
    public:
        void set_owner(std::shared_ptr<result_owner> owner) override
        {
            owner_ = std::move(owner);
        }

        bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                       bool may_block) override
        {
            if (!counted_) {
                response_ = response;
            }
            return collector_->outcome_arrived(*this, may_block);
        }

        bool set_exception(const boost::exception_ptr& exception,
                           bool may_block) override
        {
            if (!counted_) {
                exception_ = exception;
            }
            return collector_->outcome_arrived(*this, may_block);
        }

        void abandon() override
        {
            set_exception(boost::copy_exception(boost::broken_promise()), true);
        }

    private:
        friend class response_collector;

        response_collector* collector_{ nullptr };
        /// The invocation, which lives as long as the outcome may be read
        std::shared_ptr<result_owner> owner_;
        std::shared_ptr<protocol::ClientMessage> response_;
        boost::exception_ptr exception_;
        /// Whether the outcome is in. An invocation delivers from one thread
        /// at a time, so only the count is shared between threads.
        bool counted_{ false };
    };

    /**
     * @return false if the target has a continuation which this thread must
     * not run; the invocation of the part then repeats the call with may_block
     * set.
     */
    bool outcome_arrived(part& arrived, bool may_block)
    {
        if (!arrived.counted_) {
            arrived.counted_ = true;
            if (pending_.fetch_sub(1, std::memory_order_acq_rel) != 1) {
                return true;
            }
        }
        // Every part has its outcome, and only the thread which delivered the
        // last one gets here.
        auto target = target_.lock();
        if (!target) {
            return true;
        }
        target->set_owner(arrived.owner_);
        for (auto& each : parts_) {
            if (each.exception_) {
                return target->set_exception(each.exception_, may_block);
            }
        }
        return target->set_value(parts_.front().response_, may_block);
    }

    std::vector<part> parts_;
    std::atomic<std::size_t> pending_;
    boost::weak_ptr<invocation_result> target_;
};

/// The decoder of a result which a response_collector completes
template<typename Merger>
struct collected_decoder
{
    boost::shared_ptr<response_collector> collector;
    Merger merger;

    auto operator()(protocol::ClientMessage&) -> decltype(merger(*collector))
    {
        return merger(*collector);
    }
};

/**
 * @param merger called with the collector when the value is read, to make the
 * value from the responses
 * @param guard as for make_decoded_result
 * @return the future of what the merger returns. The invocations are to be
 * started after this call, each with a part of the collector.
 */
template<typename T, typename Merger>
boost::future<T>
future_of_collected(const boost::shared_ptr<response_collector>& collector,
                    Merger merger,
                    std::shared_ptr<util::lifetime_guard> guard)
{
    auto result = make_decoded_result<T, collected_decoder<Merger>>(
      collected_decoder<Merger>{ collector, std::move(merger) },
      std::move(guard));
    collector->deliver_to(result);
    return future_of(std::move(result));
}

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
