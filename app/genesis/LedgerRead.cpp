#include "genesis/LedgerRead.h"

#include <algorithm>

#include "genesis/GenesisSeams.h"

namespace cluster_tools { namespace app { namespace genesis {

LedgerRead::Request LedgerRead::request() const noexcept
{
    const std::size_t step = static_cast<std::size_t>(std::max(m_round, 1)) - 1;
    return { m_changedSince, m_afterUserId,
        0 == m_round ? m_pageRows : m_changedRows[std::min(step, m_changedRows.size() - 1)] };
}

void LedgerRead::asked(std::int64_t correlationId)
{
    m_correlationId = correlationId;
    m_received.clear();
    m_end = LedgerPageEnd{};
    m_answered = false;
}

void LedgerRead::onPage(std::int64_t correlationId, const LedgerPageRows &rows)
{
    if (correlationId != m_correlationId || m_answered)
    {
        return;
    }
    for (const LedgerUser &u : rows.users)
    {
        m_received[u.userId] = User{ u, {}, {} };
    }
    // a row whose user is not here belongs to a lost frame: complete() then fails on the counts
    for (const LedgerBalance &b : rows.balances)
    {
        if (const auto it = m_received.find(b.userId); m_received.end() != it)
        {
            it->second.balances.push_back(b);
        }
    }
    for (const LedgerHold &h : rows.holds)
    {
        if (const auto it = m_received.find(h.userId); m_received.end() != it)
        {
            it->second.holds.push_back(h);
        }
    }
}

void LedgerRead::onEnd(std::int64_t correlationId, const LedgerPageEnd &end)
{
    if (correlationId != m_correlationId || m_answered)
    {
        return;
    }
    m_end = end;
    m_answered = true;
}

bool LedgerRead::complete() const
{
    std::int64_t balances = 0;
    std::int64_t holds = 0;
    for (const auto &[id, u] : m_received)
    {
        if (static_cast<std::int64_t>(u.balances.size()) != u.counted.balances ||
            static_cast<std::int64_t>(u.holds.size()) != u.counted.holds)
        {
            return false;
        }
        balances += u.counted.balances;
        holds += u.counted.holds;
    }
    return static_cast<std::int64_t>(m_received.size()) == m_end.users && balances == m_end.balances &&
        holds == m_end.holds;
}

bool LedgerRead::take()
{
    if (m_whole || !m_answered || (!complete() && !seams::disabled(seams::Rule::LEDGER_PAGE_COUNTS)))
    {
        return false;
    }
    m_answered = false; // an answer is taken once
    for (auto &[id, u] : m_received)
    {
        if (u.balances.empty() && u.holds.empty())
        {
            m_ledger.erase(id); // nothing left
        }
        else
        {
            m_ledger[id] = std::move(u);
        }
    }
    m_received.clear();
    m_anyPage = true;
    m_asOfLogPosition = m_end.asOfLogPosition;
    if (0 == m_pages++)
    {
        m_roundStart = m_end.asOfLogPosition;
    }
    m_afterUserId = m_end.nextUserId;
    if (0 == m_end.nextUserId)
    {
        m_whole = 1 == m_pages || seams::disabled(seams::Rule::LEDGER_ONE_MOMENT);
        m_changedSince = m_roundStart;
        m_pages = 0;
        ++m_round;
    }
    return true;
}

std::vector<LedgerBalance> LedgerRead::balances() const
{
    std::vector<LedgerBalance> all;
    for (const auto &[id, u] : m_ledger)
    {
        all.insert(all.end(), u.balances.begin(), u.balances.end());
    }
    return all;
}

std::vector<LedgerHold> LedgerRead::holds() const
{
    std::vector<LedgerHold> all;
    for (const auto &[id, u] : m_ledger)
    {
        all.insert(all.end(), u.holds.begin(), u.holds.end());
    }
    return all;
}

}}}
