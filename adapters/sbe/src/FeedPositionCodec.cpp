#include "cluster_tools/adapters/sbe/FeedPositionCodec.h"
#include "cluster_tools/adapters/sbe/ExactShape.h"

#include <exception>

#include "com_openexchange_core_infrastructure_generated/FeedPositionReport.h"
#include "com_openexchange_core_infrastructure_generated/MessageHeader.h"
#include "com_openexchange_core_infrastructure_generated/QueryFeedPosition.h"

namespace cluster_tools { namespace sbe_adapter { namespace forwarder_codec {

namespace money = com::openexchange::core::infrastructure::generated;

static_assert(money::QueryFeedPosition::sbeTemplateId() == T_QUERY_FEED_POSITION);
static_assert(money::FeedPositionReport::sbeTemplateId() == T_FEED_POSITION_REPORT);
static_assert(MESSAGE_HEADER_LENGTH + money::QueryFeedPosition::sbeBlockLength() == QUERY_FEED_POSITION_FRAME_LENGTH);

std::size_t encodeQueryFeedPosition(std::uint8_t *out, std::size_t capacity, std::int64_t correlationId,
    domain::MoneyWire version) noexcept
{
    if (nullptr == out || capacity < QUERY_FEED_POSITION_FRAME_LENGTH)
    {
        return 0;
    }
    try
    {
        money::QueryFeedPosition e;
        domain::wrapFrame(e, reinterpret_cast<char *>(out), capacity, version)
            .correlationId(correlationId)
            .differingDuplicatesSeen(DIFFERING_SEEN_STATES_NOTHING);
        return MESSAGE_HEADER_LENGTH + e.encodedLength();
    }
    catch (const std::exception &)
    {
        return 0;
    }
}

bool decodeFeedPositionReport(const std::uint8_t *frame, std::size_t length, const Header &header, FeedPositionView &out) noexcept
{
    constexpr ExactLayout LAYOUT{ T_FEED_POSITION_REPORT, money::FeedPositionReport::sbeBlockLength(), 0, { 0, 0 } };
    if (T_FEED_POSITION_REPORT != header.templateId || !exactShape(frame, length, LAYOUT))
    {
        return false;
    }
    try
    {
        money::FeedPositionReport d;
        d.wrapForDecode(reinterpret_cast<char *>(const_cast<std::uint8_t *>(frame)), MESSAGE_HEADER_LENGTH,
            money::FeedPositionReport::sbeBlockLength(), header.version, length);
        out.correlationId = d.correlationId();
        out.meEpoch = d.meEpoch();
        out.lastAppliedJournalSeq = d.lastAppliedJournalSeq();
        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}

}}}
