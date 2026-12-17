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

#include <utility>

#include <boost/thread/future.hpp>

#include "hazelcast/client/protocol/ClientMessage.h"

namespace hazelcast {
namespace client {
namespace spi {
namespace impl {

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

    virtual bool set_value(protocol::ClientMessage& response,
                           bool may_block) = 0;

    virtual bool set_exception(const boost::exception_ptr& exception,
                               bool may_block) = 0;
};

/**
 * Decodes the response directly into the future that the user holds. No
 * intermediate future is needed, and a thread waiting on the future is woken up
 * directly by the thread which received the response.
 */
template<typename T, typename Decoder>
class decoded_invocation_result : public invocation_result
{
public:
    /**
     * @param decoder_may_block true if the decoder runs code of the user or
     * waits for another response.
     */
    decoded_invocation_result(Decoder decoder, bool decoder_may_block)
      : decoder_(std::move(decoder))
      , decoder_may_block_(decoder_may_block)
    {
    }

    /// Can be called only once.
    boost::future<T> get_future()
    {
        auto future = promise_.get_future();
        state_ = future.future_;
        return future;
    }

    bool set_value(protocol::ClientMessage& response, bool may_block) override
    {
        if (!may_block && (decoder_may_block_ || has_continuation())) {
            return false;
        }
        try {
            response.wrap_for_read();
            state_->set_value_deferred(decoder_(response));
        } catch (...) {
            return set_exception(boost::current_exception(), may_block);
        }
        return finish(may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        state_->set_exception_deferred(exception);
        return finish(may_block);
    }

private:
    bool has_continuation()
    {
        boost::lock_guard<boost::mutex> guard(state_->mutex);
        return !state_->continuations.empty();
    }

    bool finish(bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(state_->mutex);
        if (state_->continuations.empty() && state_->external_waiters.empty()) {
            // Notify without the lock. Otherwise the thread which wakes up
            // blocks again right away, on the lock.
            state_->done = true;
            lock.unlock();
            state_->waiters.notify_all();
            return true;
        }
        if (!may_block && !state_->continuations.empty()) {
            // If the repeated call never comes, the destructor of the promise
            // has to report a broken promise.
            state_->is_constructed = false;
            return false;
        }
        state_->mark_finished_internal(lock);
        return true;
    }

    Decoder decoder_;
    bool decoder_may_block_;
    boost::promise<T> promise_;
    boost::shared_ptr<boost::detail::shared_state<T>> state_;
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
