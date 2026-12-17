#ifndef CLUSTER_TOOLS_DOMAIN_FORWARDER_DISPATCH_ROUTES_H
#define CLUSTER_TOOLS_DOMAIN_FORWARDER_DISPATCH_ROUTES_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

#include "cluster_tools/domain/forwarder/Dispatch.h"
#include "cluster_tools/domain/forwarder/MarketData.h"

namespace cluster_tools { namespace domain { namespace forwarder {

// A decoded dispatch with its destination. Kept separate from the single-ME
// Dispatch so a legacy decoder can never manufacture a routed message.
struct RoutedDispatch
{
    Dispatch dispatch;
    std::int64_t meEpoch = 0;
};

// The immutable ownership table of a genesis. The caller supplies the epoch of
// this forwarder's ME and one owner per dense market ID, starting at market 1.
// Every forwarder must have the whole table to validate even the rows it skips.
class DispatchRoutes
{
public:
    DispatchRoutes(std::int64_t sourceEpoch, std::span<const std::int64_t> owners) :
        m_sourceEpoch(sourceEpoch), m_size(owners.size())
    {
        if (sourceEpoch <= 0 || owners.empty() || owners.size() > m_owners.size() ||
            std::any_of(owners.begin(), owners.end(), [](std::int64_t e) { return e <= 0; }) ||
            std::find(owners.begin(), owners.end(), sourceEpoch) == owners.end())
        {
            throw std::invalid_argument("each market needs a positive ME epoch and the source must own a market");
        }
        std::copy(owners.begin(), owners.end(), m_owners.begin());
    }

    std::int64_t sourceEpoch() const noexcept { return m_sourceEpoch; }
    bool valid(const RoutedDispatch &row) const noexcept
    {
        const std::int32_t id = row.dispatch.marketId;
        return id >= 1 && static_cast<std::size_t>(id) <= m_size && row.meEpoch == m_owners[id - 1];
    }

private:
    std::int64_t m_sourceEpoch;
    std::size_t m_size;
    std::array<std::int64_t, MAX_TICK_MARKETS> m_owners{};
};

}}}

#endif
