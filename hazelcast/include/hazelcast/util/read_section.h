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
#include <mutex>
#include <utility>
#include <vector>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {

/**
 * As long as a thread has a read section, no object is freed which other
 * threads take out of a lock-free structure and hand to removed_objects. So the
 * thread may follow the pointers of the structure without a lock and without
 * counting references.
 *
 * Costs one atomic write to a cache line of the thread. A section must be
 * short, since removed objects of every structure wait for its end. Sections
 * may be nested. One must end on the thread where it began.
 */
class HAZELCAST_API read_section
{
public:
    read_section();
    ~read_section();

    read_section(const read_section&) = delete;
    read_section& operator=(const read_section&) = delete;

    /// What other threads see of a thread which reads
    struct reader;

private:
    reader& reader_;
};

/**
 * The objects which were taken out of a lock-free structure and which a thread
 * in a read section may still use. Each is freed by a later call of add, once
 * every section has ended which was open when the object was removed; most of
 * the time that is the same call. Without another removal such objects stay
 * until the structure is destroyed.
 *
 * The structure has to load and store its pointers with
 * std::memory_order_seq_cst: a reader then either sees that an object is gone,
 * or is seen reading.
 */
class HAZELCAST_API removed_objects
{
public:
    /// Base of what a structure hands over
    class object
    {
    public:
        virtual ~object() = default;

    private:
        friend class removed_objects;
        object* next_removed_{ nullptr };
    };

    removed_objects() = default;

    /// No thread may use the structure any more
    ~removed_objects();

    removed_objects(const removed_objects&) = delete;
    removed_objects& operator=(const removed_objects&) = delete;

    /// @param removed can no longer be reached by a section which begins now
    void add(std::unique_ptr<object> removed);

private:
    /// @return false if there was no memory to note them
    bool find_open_sections();

    static void free_all(object* first);

    std::mutex mutex_;
    /// Removed after the sections below were looked up
    object* added_{ nullptr };
    /// Freed when none of the sections below is open any more
    object* waiting_{ nullptr };
    /// A reader and what its state was
    std::vector<std::pair<const read_section::reader*, std::uint64_t>>
      sections_;
};

} // namespace util
} // namespace hazelcast
