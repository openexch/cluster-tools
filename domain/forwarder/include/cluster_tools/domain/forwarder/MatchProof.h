#ifndef CLUSTER_TOOLS_DOMAIN_FORWARDER_MATCH_PROOF_H
#define CLUSTER_TOOLS_DOMAIN_FORWARDER_MATCH_PROOF_H

#include <cstdint>

#include "cluster_tools/domain/forwarder/StartCheck.h"
#include "cluster_tools/domain/forwarder/TestSeams.h"

// MatchProof - may this forwarder send to the ME?
//
// An ME that lost the end of its log assigns journal numbers again that the core has read already. Commands sent to
// it fill those numbers with other records, and then its head says nothing any more. So nothing is sent (no command,
// no release, no tick) before the ME is proved not older than the core:
//   - For every ME session and every ME leader term: first the core's feed cursor (QueryFeedPosition 7), then the ME's
//     journal head (RequestJournalHead 11). The order matters: the feed goes on, so a head from before the cursor
//     proves nothing, and neither does a cursor from before the ME changed.
//   - head >= cursor: proved, until the ME session or its leader changes. A core session or leader change takes
//     nothing back, but a core that came back with newer disks can have read more than the proof compared. Its start
//     check finds that out, and a 120 that names the ME as older ends the proof: both are asked again.
//   - head < cursor: older. Nothing is sent, and both are asked again after a constant pause. While nobody sends, only
//     an ME with newer disks can answer with a higher head.
//   - No answer is no proof. Every question has its own number and only the answer to the one under way counts.
//   - The questions of the start check go to the same ME session. Theirs name a core term, which is never negative.
//
// It also says what the core registration may do, because a registered forwarder tells the core that orders reach the ME:
//   - The clock that ends the core session runs in the agent, for a missing ME and for an unproved one alike.
//   - A forwarder that may not send still registers and stays while the core may have a start check open: only its
//     reports make the core say that the ME is older. A check opens only at a core term, and the core names its open
//     checks (120) at each registration, so a term without that message is one that may have a check.
//
// No clock, no I/O: the agent owns the sessions and the frames.

namespace cluster_tools { namespace domain { namespace forwarder {

// The ME's command session as its client sees it. changes counts the leader events of the client: a lost log tail can
// make a term number come twice.
struct MatchLeader
{
    std::uint64_t session = 0;
    std::int64_t term = -1;
    std::uint64_t changes = 0;

    bool operator==(const MatchLeader &o) const noexcept
    {
        return session == o.session && term == o.term && changes == o.changes;
    }
};

class MatchProof
{
public:
    static constexpr std::int64_t PAUSE_NS = 1'000'000'000LL;
    static constexpr std::int64_t ANSWER_WAIT_NS = 2'000'000'000LL;
    static constexpr std::int64_t HEAD_QUESTION_TERM = -1;                    // checkTerm of our 11
    static constexpr std::int64_t QUESTION_BASE = 0x0007'0000'0000'0000LL;    // no correlation id of another request

    enum class Step : std::uint8_t
    {
        NO_MATCH, // no ME leader, or its epoch is not verified
        CURSOR,   // the core's cursor is asked for
        HEAD,     // the ME's head is asked for
        OLDER,    // the head was below the cursor: the pause
        PROVED,
    };

    // ---- the links, every iteration before anything is sent
    void onMatchGone() noexcept
    {
        m_step = Step::NO_MATCH;
        m_asked = false;
    }

    // An ME leader with a verified epoch.
    void onMatch(const MatchLeader &leader, std::int64_t nowNs) noexcept
    {
        if (Step::NO_MATCH != m_step &&
            (m_leader == leader || test_seams::disabled(test_seams::Rule::MATCH_PROOF_PER_LEADER)))
        {
            return;
        }
        m_leader = leader;
        m_leaderSinceNs = nowNs;
        m_firstAnswerWaitNs = nowNs;
        start();
    }

    // The core session, connected or not. A question lost with it is asked again on the next one.
    void onCore(bool connected, std::uint64_t session, std::int64_t term, std::int64_t nowNs) noexcept
    {
        if (Step::CURSOR == m_step && m_asked && (!connected || session != m_coreSession || term != m_coreTerm))
        {
            m_asked = false;
        }
        if (connected && (!m_coreConnected || session != m_coreSession))
        {
            m_firstAnswerWaitNs = nowNs;
        }
        m_coreConnected = connected;
        if (connected)
        {
            m_coreSession = session;
            m_coreTerm = term;
        }
    }

    // A 120, with the core term it was sent in.
    void onStartChecks(bool open, std::int64_t term) noexcept
    {
        m_haveNoCheckTerm = !open;
        m_noCheckTerm = term;
    }

    // A 120 that names the ME as older. A cursor that is still asked for is answered after it, and is a new one.
    void onCoreSaysOlder(std::int64_t nowNs) noexcept
    {
        if ((Step::PROVED == m_step || Step::HEAD == m_step) &&
            !test_seams::disabled(test_seams::Rule::MATCH_PROOF_ENDS_ON_CHECK))
        {
            m_leaderSinceNs = nowNs;
            start();
        }
    }

    // The agent ended the core session, because its clock ran out; and it saw a usable ME again, after the links of that
    // iteration. A proof alone does not end the absence: the ME leader can be gone in the same poll.
    void onLeftCore() noexcept { m_left = true; }
    void onUsableAgain() noexcept { m_left = false; }

    void tick(std::int64_t nowNs) noexcept
    {
        if (Step::OLDER == m_step && nowNs - m_answeredNs >= PAUSE_NS)
        {
            start();
        }
        else if (m_asked && (Step::CURSOR == m_step || Step::HEAD == m_step) && nowNs - m_askedNs >= ANSWER_WAIT_NS)
        {
            m_unanswered++;
            start();
        }
    }

    // ---- the questions. A refused offer is tried again at the next iteration, with the same number.
    bool cursorDue() const noexcept { return Step::CURSOR == m_step && !m_asked && m_coreConnected; }
    bool headDue() const noexcept { return Step::HEAD == m_step && !m_asked; }
    std::int64_t cursorQuestion() const noexcept { return QUESTION_BASE + m_question; } // correlationId of our 7
    CheckName headQuestion() const noexcept { return CheckName{ HEAD_QUESTION_TERM, QUESTION_BASE + m_question }; }
    void onAsked(std::int64_t nowNs) noexcept
    {
        m_asked = true;
        m_askedNs = nowNs;
    }

    // ---- the answers. False = dropped: another question's, or not one that can be compared.
    // coreEpoch: the ME epoch the core's cursor counts in, 0 before its feed has bound (then the cursor is 0 too).
    bool onCursor(std::int64_t correlationId, std::int64_t cursor, std::int64_t coreEpoch, std::int64_t matchEpoch) noexcept
    {
        if (Step::CURSOR != m_step || !m_asked || !current(correlationId))
        {
            m_dropped++;
            return false;
        }
        if (cursor < 0 || (0 == coreEpoch ? 0 != cursor : coreEpoch != matchEpoch))
        {
            m_dropped++;
            return false; // unanswered: asked again after ANSWER_WAIT_NS
        }
        m_askedCursor = cursor;
        m_step = Step::HEAD;
        next();
        return true;
    }

    // answerTerm: the ME leadership term the frame was sent in.
    bool onHead(const CheckName &question, std::int64_t answerTerm, std::int64_t head, std::int64_t nowNs) noexcept
    {
        if (Step::HEAD != m_step || !m_asked || HEAD_QUESTION_TERM != question.term || !current(question.timeUs) ||
            answerTerm != m_leader.term || head < 0)
        {
            m_dropped++;
            return false;
        }
        m_cursor = m_askedCursor;
        m_head = head;
        m_asked = false;
        m_answeredNs = nowNs;
        const bool older = head < m_cursor && !test_seams::disabled(test_seams::Rule::MATCH_PROOF_COMPARES);
        if (older != m_older)
        {
            m_older = older;
            m_olderSinceNs = nowNs;
            m_olderNews = true;
        }
        m_step = older ? Step::OLDER : Step::PROVED;
        if (!older)
        {
            m_proofs++;
            m_lastProofNs = nowNs - m_leaderSinceNs;
        }
        return true;
    }

    // ---- what the agent may do
    bool maySend() const noexcept
    {
        return Step::PROVED == m_step || test_seams::disabled(test_seams::Rule::MATCH_PROOF_HOLDS);
    }
    // A forwarder that has left comes back when it may send, or to see whether a core term it has not seen has a check.
    bool mayRegister() const noexcept { return !m_left || maySend() || checkMayBeOpen(); }
    // With the agent's clock run out: does the core session end now? Not in the first moment of an ME leader or of a
    // core session: the first answers may be the proof. Later ones do not count, an ME that never answers has some always.
    bool mayLeaveCore(std::int64_t nowNs) const noexcept
    {
        if (Step::NO_MATCH == m_step)
        {
            return true;
        }
        if (maySend() || checkMayBeOpen())
        {
            return false;
        }
        return Step::OLDER == m_step || nowNs - m_firstAnswerWaitNs >= ANSWER_WAIT_NS;
    }
    // The cursor can be asked for without a registration, so a forwarder that has left keeps an unregistered session
    // while there is an ME.
    bool needsCoreSession() const noexcept { return !m_left || Step::NO_MATCH != m_step; }

    // ---- state
    Step step() const noexcept { return m_step; }
    bool left() const noexcept { return m_left; }
    bool older() const noexcept { return m_older; }               // the last answers: kept until others say otherwise
    std::int64_t cursor() const noexcept { return m_cursor; }     // the two numbers compared last
    std::int64_t head() const noexcept { return m_head; }
    std::int64_t olderAgeNs(std::int64_t nowNs) const noexcept { return m_older ? nowNs - m_olderSinceNs : 0; }
    std::uint64_t proofs() const noexcept { return m_proofs; }
    std::int64_t lastProofNs() const noexcept { return m_lastProofNs; } // from the ME leader seen, or the proof ended by the core, to the proof
    std::uint64_t unanswered() const noexcept { return m_unanswered; }
    std::uint64_t dropped() const noexcept { return m_dropped; }
    // True once per change of older(): the log line.
    bool takeOlderNews() noexcept
    {
        const bool news = m_olderNews;
        m_olderNews = false;
        return news;
    }

private:
    void next() noexcept
    {
        m_question++;
        m_asked = false;
    }

    void start() noexcept
    {
        m_step = Step::CURSOR;
        if (test_seams::disabled(test_seams::Rule::MATCH_PROOF_CURSOR_FIRST) && m_askedCursor >= 0)
        {
            m_step = Step::HEAD; // RED shape: compared with the cursor of an earlier round
        }
        next();
    }

    bool current(std::int64_t number) const noexcept
    {
        return QUESTION_BASE + m_question == number ||
            (test_seams::disabled(test_seams::Rule::MATCH_PROOF_NUMBERED) && number >= QUESTION_BASE);
    }

    bool checkMayBeOpen() const noexcept
    {
        return !(m_haveNoCheckTerm && m_noCheckTerm == m_coreTerm) &&
            !test_seams::disabled(test_seams::Rule::MATCH_PROOF_STAYS_FOR_CHECK);
    }

    Step m_step = Step::NO_MATCH;
    MatchLeader m_leader;
    std::int64_t m_question = 0;
    bool m_asked = false;
    std::int64_t m_askedNs = 0;
    std::int64_t m_leaderSinceNs = 0;
    std::int64_t m_lastProofNs = 0;
    std::int64_t m_answeredNs = 0;
    std::int64_t m_firstAnswerWaitNs = 0; // the ME leader or the core session is new
    std::int64_t m_askedCursor = -1;
    std::int64_t m_cursor = 0;
    std::int64_t m_head = 0;
    bool m_older = false;
    bool m_olderNews = false;
    std::int64_t m_olderSinceNs = 0;

    bool m_coreConnected = false;
    std::uint64_t m_coreSession = 0;
    std::int64_t m_coreTerm = -1;
    bool m_haveNoCheckTerm = false;
    std::int64_t m_noCheckTerm = -1;
    bool m_left = false;

    std::uint64_t m_proofs = 0;
    std::uint64_t m_unanswered = 0;
    std::uint64_t m_dropped = 0;
};

}}}

#endif
