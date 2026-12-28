#ifndef CLUSTER_TOOLS_RUNTIME_LOG_RING_H
#define CLUSTER_TOOLS_RUNTIME_LOG_RING_H

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <type_traits>

// LogRing - the duty thread never writes to a file descriptor (runtime/,
// shared by ct-forwarder and ct-bridge): it formats a fixed
// record into this single-producer / single-consumer ring and main drains it to stderr once a second. A full
// ring drops the record and counts it (forwarder_log_dropped_total, bridge_log_dropped_total). The last RESERVED slots
// take CRITICAL records only, so a flood of others never costs the line that says why. No allocation after construction;
// vsnprintf into the slot does not allocate for the integer/string formats the agent uses.

namespace cluster_tools { namespace runtime {

enum class LogLevel : std::uint8_t
{
    INFO = 0,
    WARN = 1,
    ERROR = 2,
    CRITICAL = 3,
};

inline const char *nameOf(LogLevel level) noexcept
{
    switch (level)
    {
        case LogLevel::INFO: return "INFO";
        case LogLevel::WARN: return "WARN";
        case LogLevel::ERROR: return "ERROR";
        case LogLevel::CRITICAL: return "CRITICAL";
    }
    return "?";
}

struct LogRecord
{
    LogLevel level = LogLevel::INFO;
    std::int64_t nowNs = 0;
    char text[248] = {};
};

class LogRing
{
public:
    static constexpr std::size_t CAPACITY = 4096;
    static constexpr std::size_t RESERVED = 256; // of CAPACITY, for CRITICAL records

    LogRing() : m_records(new LogRecord[CAPACITY]) {}

    // Producer (duty thread). False when full (the record is dropped and counted).
    bool push(LogLevel level, std::int64_t nowNs, const char *format, ...) noexcept __attribute__((format(printf, 4, 5)))
    {
        const std::uint64_t tail = m_tail.load(std::memory_order_relaxed);
        if (tail - m_head.load(std::memory_order_acquire) >= (LogLevel::CRITICAL == level ? CAPACITY : CAPACITY - RESERVED))
        {
            m_dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        LogRecord &r = m_records[tail & (CAPACITY - 1)];
        r.level = level;
        r.nowNs = nowNs;
        va_list args;
        va_start(args, format);
        std::vsnprintf(r.text, sizeof(r.text), format, args);
        va_end(args);
        m_tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer (main). False when empty.
    bool pop(LogRecord &out) noexcept
    {
        const std::uint64_t head = m_head.load(std::memory_order_relaxed);
        if (head == m_tail.load(std::memory_order_acquire))
        {
            return false;
        }
        out = m_records[head & (CAPACITY - 1)];
        m_head.store(head + 1, std::memory_order_release);
        return true;
    }

    // Hands every record to the writer. A writer that returns false could not take the record now: it stays the oldest
    // in the ring, for the next drain.
    template<typename Writer>
    std::size_t drain(Writer &&writer)
    {
        std::size_t n = 0;
        std::uint64_t head = m_head.load(std::memory_order_relaxed);
        for (; head != m_tail.load(std::memory_order_acquire); n++)
        {
            const LogRecord &r = m_records[head & (CAPACITY - 1)];
            if constexpr (std::is_void_v<std::invoke_result_t<Writer &, const LogRecord &>>)
            {
                writer(r);
            }
            else if (!writer(r))
            {
                break;
            }
            m_head.store(++head, std::memory_order_release);
        }
        return n;
    }

    // Consumer (main).
    bool empty() const noexcept
    {
        return m_head.load(std::memory_order_relaxed) == m_tail.load(std::memory_order_acquire);
    }

    std::uint64_t dropped() const noexcept { return m_dropped.load(std::memory_order_relaxed); }

private:
    std::unique_ptr<LogRecord[]> m_records;
    std::atomic<std::uint64_t> m_head{ 0 };
    std::atomic<std::uint64_t> m_tail{ 0 };
    std::atomic<std::uint64_t> m_dropped{ 0 };
};

// First and every 1000th occurrence of a repeated event.
inline bool shouldLog(std::uint64_t occurrences) noexcept
{
    return 1 == occurrences || 0 == occurrences % 1000;
}

}}

#endif
