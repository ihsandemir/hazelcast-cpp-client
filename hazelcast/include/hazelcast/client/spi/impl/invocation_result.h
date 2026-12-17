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
 * The thread which reads the response from the socket delivers the outcome. If
 * user code is attached to the result as a continuation, that thread must not
 * run it, since the code may block. Both methods then return false and do
 * nothing, and the caller repeats the call on a user executor thread with
 * run_continuations set.
 */
class invocation_result
{
public:
    virtual ~invocation_result() = default;

    virtual bool set_value(protocol::ClientMessage& response,
                           bool run_continuations) = 0;

    virtual bool set_exception(const boost::exception_ptr& exception,
                               bool run_continuations) = 0;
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
    explicit decoded_invocation_result(Decoder decoder)
      : decoder_(std::move(decoder))
    {
    }

    /// Can be called only once.
    boost::future<T> get_future()
    {
        auto future = promise_.get_future();
        state_ = future.future_;
        return future;
    }

    bool set_value(protocol::ClientMessage& response,
                   bool run_continuations) override
    {
        if (!run_continuations && has_continuation()) {
            return false;
        }
        boost::optional<T> value;
        try {
            response.wrap_for_read();
            value.emplace(decoder_(response));
        } catch (...) {
            return set_exception(boost::current_exception(), run_continuations);
        }
        boost::unique_lock<boost::mutex> lock(state_->mutex);
        if (!run_continuations && !state_->continuations.empty()) {
            return false;
        }
        state_->mark_finished_with_result_internal(std::move(*value), lock);
        return true;
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool run_continuations) override
    {
        boost::unique_lock<boost::mutex> lock(state_->mutex);
        if (!run_continuations && !state_->continuations.empty()) {
            return false;
        }
        state_->mark_exceptional_finish_internal(exception, lock);
        return true;
    }

private:
    bool has_continuation()
    {
        boost::lock_guard<boost::mutex> guard(state_->mutex);
        return !state_->continuations.empty();
    }

    Decoder decoder_;
    boost::promise<T> promise_;
    boost::shared_ptr<boost::detail::shared_state<T>> state_;
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
