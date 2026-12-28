#ifndef CLUSTER_TOOLS_APP_GENESIS_LEDGER_READ_H
#define CLUSTER_TOOLS_APP_GENESIS_LEDGER_READ_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

// Every balance and hold of the core as they were at ONE log position, read in pages while money may move. No I/O and
// no codec here: the caller sends the request this object describes and hands over what the core answers.
//
// The first round reads every user, a small page at a time. Each page is exact at its own position, the pages together
// are not. The next round asks for the users that changed after the first page of the round before, with all they have
// now, and puts them in place of what was read. When such a round is ONE answer, everything read is the ledger at the
// position of that answer: a user it does not name has not changed since a page that was read after it. When it takes
// more than one, the next round has fewer users to ask for, and may take more rows in one answer.
//
// A page counts only when every row the core counted for it is here. One that does not come, or comes with rows missing
// (a leader change loses what the old leader had not sent), is asked for again under a new correlation id: a page
// changes nothing in the core, and what an earlier request still brings is not counted.

namespace cluster_tools { namespace app { namespace genesis {

struct LedgerUser
{
    std::int64_t userId = 0;
    std::int32_t balances = 0; // the rows of this user in the page
    std::int32_t holds = 0;
};

struct LedgerBalance
{
    std::int64_t userId = 0;
    std::int32_t assetId = 0;
    std::int64_t available = 0;
    std::int64_t locked = 0;

    bool operator==(const LedgerBalance &) const = default;
};

struct LedgerHold
{
    std::int64_t orderId = 0;
    std::int64_t userId = 0;
    std::int32_t assetId = 0;
    std::int64_t remaining = 0;

    bool operator==(const LedgerHold &) const = default;
};

// One LedgerPage frame; a page can be several.
struct LedgerPageRows
{
    std::vector<LedgerUser> users;
    std::vector<LedgerBalance> balances;
    std::vector<LedgerHold> holds;
};

// LedgerPageEnd: what the core counted, and the position the page is exact at.
struct LedgerPageEnd
{
    std::int32_t users = 0;
    std::int32_t balances = 0;
    std::int32_t holds = 0;
    std::int64_t nextUserId = 0; // 0: the last page of the round
    std::int64_t asOfLogPosition = 0;
};

class LedgerRead
{
public:
    static constexpr std::int32_t PAGE_ROWS = 4'096;
    // the rows of an answer of the second round, the third, and so on; the last is the most the core gives
    static constexpr std::array<std::int32_t, 4> CHANGED_ROWS = { 65'536, 65'536, 131'072, 262'144 };

    LedgerRead() = default;
    LedgerRead(std::int32_t pageRows, std::array<std::int32_t, 4> changedRows)
        : m_pageRows(pageRows), m_changedRows(changedRows)
    {
    }

    struct Request
    {
        std::int64_t changedSince = 0;
        std::int64_t afterUserId = 0;
        std::int32_t maxRows = 0;
    };
    // What to ask the core next (or again). Meaningless once whole().
    Request request() const noexcept;

    // The request goes out under this correlation id: what an earlier one still brings no longer counts.
    void asked(std::int64_t correlationId);
    void onPage(std::int64_t correlationId, const LedgerPageRows &rows);
    void onEnd(std::int64_t correlationId, const LedgerPageEnd &end);
    bool answered() const noexcept { return m_answered; }

    // Takes the answer in when all its rows are here. False: the same page must be asked for again.
    bool take();

    // Everything read is the ledger at asOfLogPosition().
    bool whole() const noexcept { return m_whole; }
    std::int64_t asOfLogPosition() const noexcept { return m_asOfLogPosition; }
    // One page at least was taken: money moves faster than it is read, as against a core that does not answer.
    bool anyPage() const noexcept { return m_anyPage; }
    int round() const noexcept { return m_round; }

    // Ascending by user. Only for a whole() ledger.
    std::vector<LedgerBalance> balances() const;
    std::vector<LedgerHold> holds() const;

private:
    struct User
    {
        LedgerUser counted;
        std::vector<LedgerBalance> balances;
        std::vector<LedgerHold> holds;
    };

    bool complete() const;

    std::int32_t m_pageRows = PAGE_ROWS;
    std::array<std::int32_t, 4> m_changedRows = CHANGED_ROWS;
    std::map<std::int64_t, User> m_ledger;

    std::int64_t m_correlationId = 0;
    std::map<std::int64_t, User> m_received;
    LedgerPageEnd m_end;
    bool m_answered = false;

    int m_round = 0;
    int m_pages = 0; // of this round
    std::int64_t m_changedSince = 0;
    std::int64_t m_afterUserId = 0;
    std::int64_t m_roundStart = 0;
    std::int64_t m_asOfLogPosition = 0;
    bool m_anyPage = false;
    bool m_whole = false;
};

}}}

#endif
