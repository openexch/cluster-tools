#ifndef CLUSTER_TOOLS_DOMAIN_FORWARDER_START_CHECK_H
#define CLUSTER_TOOLS_DOMAIN_FORWARDER_START_CHECK_H

#include <cstdint>

#include "cluster_tools/domain/forwarder/TestSeams.h"

// StartCheck - the match part of the core's start check. After a leader change the core keeps order entry
// closed until the match engine's journal head is known not to be ahead of what the core has read. The
// forwarder is the one with a session on both sides: it asks the ME for its journal head (RequestJournalHead
// 11 -> JournalHead 29) and reports the answer to the core (StartCheckReport 83).
//
//   - Only the NEWEST open check of StartCheckState 120 is asked for and reported.
//   - A check is named by its term AND its time: a lost log tail can make a term number come twice.
//   - Every report carries a head the ME answered to a question asked for this very check, and one answer
//     makes one report. Nothing is reported from memory; a report the core refused to take (back pressure)
//     stays due until a fresher answer, another check or the end replaces it.
//   - The question is asked again every second until a 120 shows no open check, so that a core that found
//     the ME older sees a later, higher head by itself.
//   - Another ME session or leader makes the question due at once, and an answer without a question asked
//     since then is dropped.
//
// No clock, no I/O: the agent owns the sessions, the terms and the frames.

namespace cluster_tools { namespace domain { namespace forwarder {

struct CheckName
{
    std::int64_t term = 0;
    std::int64_t timeUs = 0;

    bool operator==(const CheckName &other) const noexcept { return term == other.term && timeUs == other.timeUs; }
    bool operator!=(const CheckName &other) const noexcept { return !(*this == other); }
};

class StartCheck
{
public:
    static constexpr std::int64_t ASK_INTERVAL_NS = 1'000'000'000LL;
    static constexpr std::int64_t LONG_OPEN_NS = 5'000'000'000LL; // an ordinary leader change takes milliseconds

    // A 120 with at least one open check; newest = its last entry.
    void onOpen(const CheckName &newest, std::int64_t nowNs) noexcept
    {
        if (!m_open)
        {
            m_open = true;
            m_openSinceNs = nowNs;
            m_longReported = false;
        }
        else if (sameCheck(newest))
        {
            return; // the same check seen again (another part passed, an ORIGIN copy): the rhythm goes on
        }
        m_check = newest;
        m_asked = false;
        if (!test_seams::disabled(test_seams::Rule::START_CHECK_NEWER_DROPS_ANSWER))
        {
            m_reportDue = false;
        }
        m_haveHead = false;
    }

    // A 120 without an open check, or the core session it was read on is gone.
    void onClosed() noexcept
    {
        m_open = false;
        m_asked = false;
        m_reportDue = false;
        m_haveHead = false;
    }

    // Another ME session or another ME leader: what was asked before may never be answered.
    void onMatchChanged() noexcept
    {
        if (!test_seams::disabled(test_seams::Rule::START_CHECK_MATCH_CHANGE_ASKS))
        {
            m_asked = false;
        }
    }

    bool askDue(std::int64_t nowNs) const noexcept { return m_open && (!m_asked || nowNs - m_askedNs >= ASK_INTERVAL_NS); }
    void onAsked(std::int64_t nowNs) noexcept
    {
        m_asked = true;
        m_askedNs = nowNs;
    }

    // An answer of the ME. False = not an answer to a question for the newest open check: dropped.
    bool onAnswer(const CheckName &check, std::int64_t journalHead) noexcept
    {
        if (!m_open || !m_asked || !sameCheck(check) || journalHead < 0)
        {
            return false;
        }
        m_head = journalHead;
        m_haveHead = true;
        m_reportDue = true;
        return true;
    }

    bool reportDue(std::int64_t nowNs) const noexcept
    {
        if (test_seams::disabled(test_seams::Rule::START_CHECK_FRESH_HEAD) && m_haveHead && nowNs - m_reportedNs >= ASK_INTERVAL_NS)
        {
            return true; // RED shape: the last head is sent again without an answer
        }
        return m_reportDue;
    }
    void onReported(std::int64_t nowNs) noexcept
    {
        m_reportDue = false;
        m_reportedNs = nowNs;
    }

    // True once per open period, when it has lasted LONG_OPEN_NS.
    bool takeLongOpen(std::int64_t nowNs) noexcept
    {
        if (!m_open || m_longReported || nowNs - m_openSinceNs < LONG_OPEN_NS)
        {
            return false;
        }
        m_longReported = true;
        return true;
    }

    bool open() const noexcept { return m_open; }
    const CheckName &check() const noexcept { return m_check; }
    bool haveHead() const noexcept { return m_haveHead; } // the ME has answered for this check
    std::int64_t head() const noexcept { return m_head; }
    std::int64_t openAgeNs(std::int64_t nowNs) const noexcept { return m_open ? nowNs - m_openSinceNs : 0; }

private:
    bool sameCheck(const CheckName &other) const noexcept
    {
        if (test_seams::disabled(test_seams::Rule::START_CHECK_NAMED_BY_TIME))
        {
            return m_check.term == other.term; // RED shape: the term alone names a check
        }
        return m_check == other;
    }

    bool m_open = false;
    bool m_asked = false;
    bool m_reportDue = false;
    bool m_haveHead = false;
    bool m_longReported = false;
    CheckName m_check;
    std::int64_t m_head = 0;
    std::int64_t m_openSinceNs = 0;
    std::int64_t m_askedNs = 0;
    std::int64_t m_reportedNs = 0;
};

}}}

#endif
