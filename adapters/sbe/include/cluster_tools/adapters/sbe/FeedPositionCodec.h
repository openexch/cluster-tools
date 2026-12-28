#ifndef CLUSTER_TOOLS_ADAPTERS_SBE_FEED_POSITION_CODEC_H
#define CLUSTER_TOOLS_ADAPTERS_SBE_FEED_POSITION_CODEC_H

#include <cstddef>
#include <cstdint>

#include "cluster_tools/adapters/sbe/ForwarderCodec.h"
#include "cluster_tools/domain/EngineWire.h"

// The forwarder's question for the core's feed cursor: QueryFeedPosition 7 and its answer FeedPositionReport 17. The
// core answers it to any session, registered or not. Only the fields the forwarder compares are read.

namespace cluster_tools { namespace sbe_adapter { namespace forwarder_codec {

inline constexpr std::uint16_t T_QUERY_FEED_POSITION = 7;
inline constexpr std::uint16_t T_FEED_POSITION_REPORT = 17;
inline constexpr std::size_t QUERY_FEED_POSITION_FRAME_LENGTH = 24; // 8 + block 16

// QueryFeedPosition.differingDuplicatesSeen of a sender that states nothing.
inline constexpr std::int64_t DIFFERING_SEEN_STATES_NOTHING = -1;

struct FeedPositionView
{
    std::int64_t correlationId = 0;
    std::int64_t meEpoch = 0;               // 0: the core's feed has not bound to an ME yet
    std::int64_t lastAppliedJournalSeq = 0; // the cursor
};

// The frame length, 0 when it does not fit. differingDuplicatesSeen is DIFFERING_SEEN_STATES_NOTHING: the core reads the
// field as the word of a bridge on its own source, and the forwarder has none.
std::size_t encodeQueryFeedPosition(std::uint8_t *out, std::size_t capacity, std::int64_t correlationId,
    domain::MoneyWire version) noexcept;

// False unless the frame has exactly the schema's shape.
bool decodeFeedPositionReport(const std::uint8_t *frame, std::size_t length, const Header &header, FeedPositionView &out) noexcept;

}}}

#endif
