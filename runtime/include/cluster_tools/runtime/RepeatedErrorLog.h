#ifndef CLUSTER_TOOLS_RUNTIME_REPEATED_ERROR_LOG_H
#define CLUSTER_TOOLS_RUNTIME_REPEATED_ERROR_LOG_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "cluster_tools/runtime/JournalLine.h"

// RepeatedErrorLog - the log lines of errors that can repeat thousands of times a second (the rule of the engines'
// class of the same name in cluster-kit). A flood fills the disk, and a journal that limits its input drops the line
// that says why the process ended.
//
// The first error of a kind is printed at once and in full. Another one of that kind is counted, and one line every
// INTERVAL_NS says how often it came and what the last one said. A kind is the type of the error, its message without
// the numbers in it, and its place: where it was raised and the "[function, file" frames the Aeron C client puts into
// its messages. At most MAX_KINDS are remembered; the one not seen for the longest time makes room. A place whose
// message varies in more than its numbers gets MAX_TEXTS_PER_PLACE kinds; its further messages share one more.
//
// Only the lines are limited: the caller counts every error and acts on it. Any thread may call it except a duty
// thread (it takes a lock and writes). A thread that prints a count when no further error comes runs only while a
// count is open. Pure POSIX.

namespace cluster_tools { namespace runtime {

class RepeatedErrorLog
{
public:
    static constexpr std::int64_t INTERVAL_NS = 10'000'000'000LL;
    static constexpr std::size_t MAX_KINDS = 64;
    static constexpr std::size_t MAX_TEXTS_PER_PLACE = 8;

    // Writes one message (no newline at its end).
    using Writer = std::function<void(Priority priority, const std::string &text)>;
    using NanoClock = std::function<std::int64_t()>;

    explicit RepeatedErrorLog(Writer writer);
    // With the clock given, and without the thread (tests).
    RepeatedErrorLog(Writer writer, NanoClock clock, bool ownThread);
    // Prints nothing: the owner decides whether the open counts are still to be told. Nothing is written after it.
    ~RepeatedErrorLog();
    RepeatedErrorLog(const RepeatedErrorLog &) = delete;
    RepeatedErrorLog &operator=(const RepeatedErrorLog &) = delete;

    // Prints or counts the process's `number`th error.
    void onError(std::uint64_t number, std::string_view type, std::string_view where, std::string_view message);

    // Prints the counts that are still open, before the last line of the process. It waits a moment for a thread that
    // is printing, then gives up rather than hold the end. `writer` replaces the usual one when given.
    void printOpenCounts(const Writer &writer = nullptr);

private:
    struct State;
    std::shared_ptr<State> m_state; // shared with the thread, which can outlive this object
};

}}

#endif
