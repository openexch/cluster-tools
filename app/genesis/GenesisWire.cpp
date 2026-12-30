#include "genesis/GenesisWire.h"

#include "cluster_tools/domain/CoreNames.h"

#include <cstring>
#include <exception>

#include "cluster_tools/adapters/sbe/EngineConfigCodec.h"

#include "com_openexchange_core_infrastructure_generated/AddMarket.h"
#include "com_openexchange_core_infrastructure_generated/AdminAck.h"
#include "com_openexchange_core_infrastructure_generated/CoreConfig.h"
#include "com_openexchange_core_infrastructure_generated/CoreConfigReport.h"
#include "com_openexchange_core_infrastructure_generated/CoreLimitsSet.h"
#include "com_openexchange_core_infrastructure_generated/Deposit.h"
#include "com_openexchange_core_infrastructure_generated/DepositAck.h"
#include "com_openexchange_core_infrastructure_generated/DepositReject.h"
#include "com_openexchange_core_infrastructure_generated/FeedPositionReport.h"
#include "com_openexchange_core_infrastructure_generated/LedgerPage.h"
#include "com_openexchange_core_infrastructure_generated/LedgerPageEnd.h"
#include "com_openexchange_core_infrastructure_generated/MessageHeader.h"
#include "com_openexchange_core_infrastructure_generated/OrderEntryGate.h"
#include "com_openexchange_core_infrastructure_generated/OrderReject.h"
#include "com_openexchange_core_infrastructure_generated/OrderSnapshotBatch.h"
#include "com_openexchange_core_infrastructure_generated/OrderSnapshotEnd.h"
#include "com_openexchange_core_infrastructure_generated/QueryFeedPosition.h"
#include "com_openexchange_core_infrastructure_generated/RequestCoreConfig.h"
#include "com_openexchange_core_infrastructure_generated/RequestLedgerPage.h"
#include "com_openexchange_core_infrastructure_generated/RequestOrderSnapshot.h"
#include "com_openexchange_core_infrastructure_generated/RiskConfigSet.h"
#include "com_openexchange_core_infrastructure_generated/SetMoneyJournal.h"
#include "com_match_infrastructure_generated/AddMarket.h"
#include "com_match_infrastructure_generated/ClusterHeartbeat.h"
#include "com_match_infrastructure_generated/MessageHeader.h"
#include "com_match_infrastructure_generated/JournalHead.h"
#include "com_match_infrastructure_generated/PrepareMarket.h"
#include "com_match_infrastructure_generated/RequestJournalHead.h"

namespace cluster_tools { namespace app { namespace genesis { namespace wire {

namespace money = com::openexchange::core::infrastructure::generated;
namespace me = com::match::infrastructure::generated;

static_assert(money::CoreConfig::sbeTemplateId() == T_CORE_CONFIG);
static_assert(money::RiskConfigSet::sbeTemplateId() == T_RISK_CONFIG_SET);
static_assert(money::OrderEntryGate::sbeTemplateId() == T_ORDER_ENTRY_GATE);
static_assert(money::CoreLimitsSet::sbeTemplateId() == T_CORE_LIMITS_SET);
static_assert(money::AddMarket::sbeTemplateId() == T_ADD_MARKET);
static_assert(me::AddMarket::sbeTemplateId() == T_ME_ADD_MARKET);
static_assert(me::PrepareMarket::sbeTemplateId() == T_ME_PREPARE_MARKET);
static_assert(money::GateReason::ADMIN == 0 && GATE_REASON_ADMIN_BIT == 1u << 0);
static_assert(money::GateReason::BOOK_PENDING == 12 && GATE_REASON_BOOK_PENDING_BIT == 1u << 12);
static_assert(money::Deposit::sbeTemplateId() == T_DEPOSIT);
static_assert(money::SetMoneyJournal::sbeTemplateId() == T_SET_MONEY_JOURNAL);
static_assert(money::MessageHeader::sbeSchemaId() == 2);
// The ME genesis records the order wire this tool is generated from as its ceiling.
static_assert(me::MessageHeader::sbeSchemaVersion() == ME_MAX_WIRE_VERSION);
// The ceiling the genesis records is the wire this tool speaks: a later schema bump decides the ceiling again.
static_assert(money::MessageHeader::sbeSchemaVersion() == CORE_MAX_WIRE_VERSION);
static_assert(money::CoreConfig::maxWireVersionSinceVersion() == 10);
static_assert(me::MessageHeader::sbeSchemaId() == 1);
static_assert(money::GateState::OPEN == GATE_OPEN && money::GateState::SUSPENDED == GATE_SUSPENDED);
static_assert(money::MessageHeader::encodedLength() == me::MessageHeader::encodedLength());

std::string adminResultName(std::uint8_t result)
{
    switch (result)
    {
        case ADMIN_ACCEPTED: return "ACCEPTED";
        case ADMIN_DUPLICATE: return "DUPLICATE";
        case ADMIN_REJECTED: return "REJECTED";
        case ADMIN_ADOPTED: return "ADOPTED";
        case ADMIN_STALE: return "STALE";
        default: return domain::core_names::unknownCode(result);
    }
}

std::string coreReasonName(std::uint8_t reason)
{
    try
    {
        return money::CoreRejectReason::c_str(money::CoreRejectReason::get(reason));
    }
    catch (const std::exception &)
    {
        return domain::core_names::unknownCode(reason);
    }
}

std::string depositReasonName(std::uint8_t reason)
{
    try
    {
        return money::RejectReason::c_str(money::RejectReason::get(reason));
    }
    catch (const std::exception &)
    {
        return domain::core_names::unknownCode(reason);
    }
}

namespace {

constexpr const char *PAUSED_NOTE = " (the exchange is paused: nothing of this command was recorded)";
constexpr const char *CLOSED_NOTE = " (the exchange is closed for good: it takes no command any more)";

}

bool coreIsPaused(std::uint8_t coreReason)
{
    return money::CoreRejectReason::EXCHANGE_HELD == coreReason || money::CoreRejectReason::EXCHANGE_SEALED == coreReason;
}

std::string pauseNote(std::uint8_t coreReason)
{
    return !coreIsPaused(coreReason) ? "" : money::CoreRejectReason::EXCHANGE_HELD == coreReason ? PAUSED_NOTE : CLOSED_NOTE;
}

std::string depositPauseNote(std::uint8_t reason)
{
    return money::RejectReason::EXCHANGE_HELD == reason ? PAUSED_NOTE :
        money::RejectReason::EXCHANGE_SEALED == reason ? CLOSED_NOTE : "";
}

namespace {

constexpr std::size_t HEADER = money::MessageHeader::encodedLength();

template<typename Message>
Bytes finish(Bytes &buffer, Message &m)
{
    buffer.resize(HEADER + m.encodedLength());
    return buffer;
}

template<typename Message, typename Version>
Message wrapOut(Bytes &buffer, std::size_t capacity, Version version)
{
    buffer.assign(capacity, 0);
    Message m;
    domain::wrapFrame(m, reinterpret_cast<char *>(buffer.data()), buffer.size(), version);
    return m;
}

}

Bytes setMoneyJournal(std::int64_t correlationId, bool enabled, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::SetMoneyJournal>(b, 64, version);
    m.correlationId(correlationId).enabled(enabled ? money::BoolFlag::TRUE : money::BoolFlag::FALSE);
    return finish(b, m);
}

Bytes coreConfig(std::int64_t correlationId, std::uint32_t configVersion, std::uint32_t behaviorVersion,
    const GenesisPlan &plan, domain::MoneyWire version)
{
    return coreConfig(correlationId, configVersion, behaviorVersion, plan.genesisId, CORE_MAX_WIRE_VERSION, plan.markets,
        plan.assets, version);
}

Bytes coreConfig(std::int64_t correlationId, std::uint32_t configVersion, std::uint32_t behaviorVersion,
    std::int64_t genesisId, std::uint16_t maxWireVersion, const std::vector<CoreMarket> &marketRows,
    const std::vector<CoreAsset> &assetRows, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::CoreConfig>(b, 256 + 64 * marketRows.size() + 32 * assetRows.size(), version);
    m.correlationId(correlationId).configVersion(configVersion).behaviorVersion(behaviorVersion).genesisId(genesisId)
        .maxWireVersion(maxWireVersion);
    auto &markets = m.marketsCount(static_cast<std::uint16_t>(marketRows.size()));
    for (const CoreMarket &row : marketRows)
    {
        markets.next()
            .marketId(row.marketId)
            .putSymbol(std::string_view(row.symbol))
            .baseAssetId(row.baseAssetId)
            .quoteAssetId(row.quoteAssetId)
            .tickSize(row.tickSize)
            .minPrice(row.minPrice)
            .maxPrice(row.maxPrice)
            .lotSize(row.lotSize);
    }
    auto &assets = m.assetsCount(static_cast<std::uint16_t>(assetRows.size()));
    for (const CoreAsset &row : assetRows)
    {
        assets.next().assetId(row.assetId).putCode(std::string_view(row.code)).scale(row.scale);
    }
    return finish(b, m);
}

Bytes orderEntryGateOpen(std::int64_t correlationId, std::int32_t marketId, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::OrderEntryGate>(b, 64, version);
    m.correlationId(correlationId).marketId(marketId).state(money::GateState::OPEN).reason(money::GateReason::ADMIN);
    return finish(b, m);
}

Bytes riskConfigSet(std::int64_t correlationId, std::uint32_t configVersion, const RiskRow &r, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::RiskConfigSet>(b, 128, version);
    m.correlationId(correlationId)
        .configVersion(configVersion)
        .marketId(r.marketId)
        .minQuantity(r.minQuantity)
        .maxQuantity(r.maxQuantity)
        .minNotional(r.minNotional)
        .maxNotional(r.maxNotional)
        .priceCollarBps(r.priceCollarBps)
        .maxOrdersPerSec(r.maxOrdersPerSec)
        .maxOrdersPerMin(r.maxOrdersPerMin)
        .maxOpenOrders(r.maxOpenOrders)
        .maxPositionPerMarket(r.maxPositionPerMarket)
        .marketBuySlippageBps(r.marketBuySlippageBps);
    return finish(b, m);
}

Bytes coreLimitsSet(std::int64_t correlationId, const Limits &l, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::CoreLimitsSet>(b, 64, version);
    m.correlationId(correlationId)
        .configVersion(l.configVersion)
        .orderRequestTtlMs(l.orderRequestTtlMs)
        .moneyRequestTtlMs(l.moneyRequestTtlMs)
        .orderEventRingCapacity(l.orderEventRingCapacity)
        .maxRememberedRequests(l.maxRememberedRequests)
        .maxUsers(l.maxUsers)
        .maxOpenOrders(l.maxOpenOrders);
    return finish(b, m);
}

Bytes deposit(std::int64_t correlationId, const Funding &d, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::Deposit>(b, 64, version);
    m.correlationId(correlationId)
        .userId(d.userId)
        .assetId(d.assetId)
        .amount(d.amount)
        .requestIdHigh(d.requestIdHigh)
        .requestIdLow(d.requestIdLow);
    return finish(b, m);
}

Bytes addMarket(std::int64_t correlationId, const MarketListing &l, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::AddMarket>(b, 512, version);
    m.correlationId(correlationId)
        .genesisId(l.genesisId)
        .expectedConfigVersion(l.expectedConfigVersion)
        .marketId(l.market.marketId)
        .putSymbol(std::string_view(l.market.symbol))
        .baseAssetId(l.market.baseAssetId)
        .quoteAssetId(l.market.quoteAssetId)
        .tickSize(l.market.tickSize)
        .minPrice(l.market.minPrice)
        .maxPrice(l.market.maxPrice)
        .lotSize(l.market.lotSize)
        .minQuantity(l.risk.minQuantity)
        .maxQuantity(l.risk.maxQuantity)
        .minNotional(l.risk.minNotional)
        .maxNotional(l.risk.maxNotional)
        .priceCollarBps(l.risk.priceCollarBps)
        .maxOrdersPerSec(l.risk.maxOrdersPerSec)
        .maxOrdersPerMin(l.risk.maxOrdersPerMin)
        .maxOpenOrders(l.risk.maxOpenOrders)
        .maxPositionPerMarket(l.risk.maxPositionPerMarket)
        .marketBuySlippageBps(l.risk.marketBuySlippageBps)
        .examplePrice(l.examplePrice)
        .exampleQuantity(l.exampleQuantity);
    auto &assets = m.newAssetsCount(static_cast<std::uint16_t>(l.newAssets.size()));
    for (const CoreAsset &row : l.newAssets)
    {
        assets.next().assetId(row.assetId).putCode(std::string_view(row.code)).scale(row.scale);
    }
    return finish(b, m);
}

Bytes queryFeedPosition(std::int64_t correlationId, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::QueryFeedPosition>(b, 32, version);
    m.correlationId(correlationId).differingDuplicatesSeen(-1); // -1: states nothing, only a bridge has a source
    return finish(b, m);
}

Bytes requestCoreConfig(std::int64_t correlationId, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::RequestCoreConfig>(b, 32, version);
    m.correlationId(correlationId);
    return finish(b, m);
}

Bytes requestLedgerPage(std::int64_t correlationId, const LedgerRead::Request &request, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::RequestLedgerPage>(b, 64, version);
    m.correlationId(correlationId)
        .changedSince(request.changedSince)
        .afterUserId(request.afterUserId)
        .maxRows(request.maxRows);
    return finish(b, m);
}

Bytes requestOrderSnapshot(std::int64_t correlationId, std::int64_t fromOrderId, domain::MoneyWire version)
{
    Bytes b;
    auto m = wrapOut<money::RequestOrderSnapshot>(b, 64, version);
    m.correlationId(correlationId).userId(0).fromOrderId(fromOrderId);
    return finish(b, m);
}

Bytes engineConfig(const GenesisPlan &plan, domain::OrderWire version, std::string &error)
{
    return engineConfig(plan.me, version, error);
}

Bytes engineConfig(const domain::EngineConfig &config, domain::OrderWire version, std::string &error)
{
    auto encoded = sbe_adapter::encodeEngineConfig(config, version);
    if (!encoded.ok())
    {
        error = encoded.error();
        return {};
    }
    return encoded.value();
}

namespace {

template<typename Message>
Bytes marketCommand(std::int64_t genesisId, std::uint32_t expectedConfigVersion, const domain::MarketDef &row,
    domain::OrderWire version)
{
    Bytes b;
    auto m = wrapOut<Message>(b, 128, version);
    m.genesisId(genesisId)
        .expectedConfigVersion(expectedConfigVersion)
        .marketId(row.marketId)
        .putSymbol(std::string_view(row.symbol))
        .minPrice(row.minPrice)
        .maxPrice(row.maxPrice)
        .tickSize(row.tickSize);
    return finish(b, m);
}

}

Bytes meAddMarket(std::int64_t genesisId, std::uint32_t expectedConfigVersion, const domain::MarketDef &row,
    domain::OrderWire version)
{
    return marketCommand<me::AddMarket>(genesisId, expectedConfigVersion, row, version);
}

Bytes mePrepareMarket(std::int64_t genesisId, std::uint32_t expectedConfigVersion, const domain::MarketDef &row,
    domain::OrderWire version)
{
    return marketCommand<me::PrepareMarket>(genesisId, expectedConfigVersion, row, version);
}

Bytes meRequestJournalHead(std::int64_t checkTerm, std::int64_t checkTimeUs, domain::OrderWire version)
{
    Bytes b;
    auto m = wrapOut<me::RequestJournalHead>(b, 32, version);
    m.checkTerm(checkTerm).checkTimeUs(checkTimeUs);
    return finish(b, m);
}

std::uint16_t templateIdOf(const std::uint8_t *data, std::size_t length) noexcept
{
    if (length < HEADER)
    {
        return 0;
    }
    std::uint16_t id = 0;
    std::memcpy(&id, data + 2, sizeof(id)); // MessageHeader: blockLength, templateId, schemaId, version (LE)
    return id;
}

namespace {

template<typename Message>
Message wrapIn(const std::uint8_t *data, std::size_t length, const money::MessageHeader &h)
{
    Message m;
    m.wrapForDecode(const_cast<char *>(reinterpret_cast<const char *>(data)), HEADER, h.blockLength(), h.version(), length);
    return m;
}

}

CoreFrame decodeCore(const std::uint8_t *data, std::size_t length)
{
    CoreFrame f;
    if (length < HEADER)
    {
        f.kind = CoreFrame::Kind::MALFORMED;
        f.problem = "shorter than a message header";
        return f;
    }
    try
    {
        money::MessageHeader h(const_cast<char *>(reinterpret_cast<const char *>(data)), length);
        f.templateId = h.templateId();
        if (h.schemaId() != money::MessageHeader::sbeSchemaId())
        {
            return f; // OTHER: another schema on this session
        }
        f.version = h.version();
        if (h.version() != money::MessageHeader::sbeSchemaVersion())
        {
            f.kind = CoreFrame::Kind::MALFORMED;
            f.problem = "money schema version " + std::to_string(h.version()) + ", this build reads " +
                std::to_string(money::MessageHeader::sbeSchemaVersion()) + " only";
            return f;
        }
        switch (h.templateId())
        {
            case money::AdminAck::sbeTemplateId():
            {
                auto m = wrapIn<money::AdminAck>(data, length, h);
                f.kind = CoreFrame::Kind::ADMIN_ACK;
                f.correlationId = m.correlationId();
                f.refTemplateId = m.refTemplateId();
                f.result = m.resultRaw();
                f.reason = m.reason();
                f.configVersion = m.configVersion();
                break;
            }
            case money::DepositAck::sbeTemplateId():
            {
                auto m = wrapIn<money::DepositAck>(data, length, h);
                f.kind = CoreFrame::Kind::DEPOSIT_ACK;
                f.correlationId = m.correlationId();
                f.duplicate = money::BoolFlag::TRUE == m.duplicateRaw();
                break;
            }
            case money::DepositReject::sbeTemplateId():
            {
                auto m = wrapIn<money::DepositReject>(data, length, h);
                f.kind = CoreFrame::Kind::DEPOSIT_REJECT;
                f.correlationId = m.correlationId();
                f.reason = m.reasonRaw();
                break;
            }
            case money::OrderReject::sbeTemplateId():
            {
                auto m = wrapIn<money::OrderReject>(data, length, h);
                f.kind = CoreFrame::Kind::ORDER_REJECT;
                f.correlationId = m.correlationId();
                f.refTemplateId = m.refTemplateId();
                f.reason = m.reasonRaw();
                break;
            }
            case money::FeedPositionReport::sbeTemplateId():
            {
                auto m = wrapIn<money::FeedPositionReport>(data, length, h);
                f.kind = CoreFrame::Kind::FEED_POSITION;
                f.correlationId = m.correlationId();
                f.report.lastAppliedTradeId = m.lastAppliedTradeId();
                f.report.journalEnabled = money::BoolFlag::TRUE == m.journalEnabledRaw();
                f.report.feedMeEpoch = m.meEpoch();
                f.report.lastAppliedJournalSeq = m.lastAppliedJournalSeq();
                f.report.feedHalted = money::BoolFlag::FALSE != m.feedHaltedRaw() || money::FeedHaltReason::NONE != m.haltReasonRaw();
                f.report.haltReason = m.haltReasonRaw();
                break;
            }
            case money::CoreConfigReport::sbeTemplateId():
            {
                auto m = wrapIn<money::CoreConfigReport>(data, length, h);
                f.kind = CoreFrame::Kind::CORE_CONFIG_REPORT;
                f.correlationId = m.correlationId();
                CoreObserved &r = f.report;
                r.configVersion = m.configVersion();
                r.behaviorVersion = m.behaviorVersion();
                r.limits = { m.limitsVersion(), m.orderRequestTtlMs(), m.moneyRequestTtlMs(), m.orderEventRingCapacity(),
                    m.maxRememberedRequests(), m.maxUsers(), m.maxOpenOrders() };
                r.gateState = m.gateStateRaw();
                r.gateReasons = m.gateReasons().rawValue();
                r.genesisId = m.genesisId();
                r.maxWireVersion = m.maxWireVersion();
                auto &markets = m.markets();
                while (markets.hasNext())
                {
                    markets.next();
                    r.marketDefs.push_back({ markets.marketId(), markets.getSymbolAsString(), markets.baseAssetId(),
                        markets.quoteAssetId(), markets.tickSize(), markets.minPrice(), markets.maxPrice(), markets.lotSize() });
                    MarketReport row;
                    row.marketId = markets.marketId();
                    row.riskConfigVersion = markets.riskConfigVersion();
                    row.minQuantity = markets.minQuantity();
                    row.maxQuantity = markets.maxQuantity();
                    row.minNotional = markets.minNotional();
                    row.maxNotional = markets.maxNotional();
                    row.haltedBy = markets.haltedByRaw();
                    row.gateState = markets.gateStateRaw();
                    row.gateReasons = markets.gateReasons().rawValue();
                    r.markets.push_back(row);
                }
                auto &assets = m.assets();
                while (assets.hasNext())
                {
                    assets.next();
                    r.assets.push_back({ assets.assetId(), assets.getCodeAsString(), assets.scale() });
                }
                break;
            }
            case money::LedgerPage::sbeTemplateId():
            {
                auto m = wrapIn<money::LedgerPage>(data, length, h);
                f.kind = CoreFrame::Kind::LEDGER_ROWS;
                f.correlationId = m.correlationId();
                auto &users = m.users();
                while (users.hasNext())
                {
                    users.next();
                    f.ledger.users.push_back({ users.userId(), users.balances(), users.holds() });
                }
                auto &balances = m.balances();
                while (balances.hasNext())
                {
                    balances.next();
                    f.ledger.balances.push_back(
                        { balances.userId(), balances.assetId(), balances.available(), balances.locked() });
                }
                auto &holds = m.holds();
                while (holds.hasNext())
                {
                    holds.next();
                    f.ledger.holds.push_back({ holds.orderId(), holds.userId(), holds.assetId(), holds.remaining() });
                }
                break;
            }
            case money::LedgerPageEnd::sbeTemplateId():
            {
                auto m = wrapIn<money::LedgerPageEnd>(data, length, h);
                f.kind = CoreFrame::Kind::LEDGER_END;
                f.correlationId = m.correlationId();
                f.ledgerEnd = { m.users(), m.balances(), m.holds(), m.nextUserId(), m.asOfLogPosition() };
                break;
            }
            case money::OrderSnapshotBatch::sbeTemplateId():
            {
                auto m = wrapIn<money::OrderSnapshotBatch>(data, length, h);
                f.kind = CoreFrame::Kind::ORDER_ROWS;
                f.count = static_cast<std::int64_t>(m.orders().count());
                break;
            }
            case money::OrderSnapshotEnd::sbeTemplateId():
            {
                auto m = wrapIn<money::OrderSnapshotEnd>(data, length, h);
                f.kind = CoreFrame::Kind::ORDER_END;
                f.correlationId = m.correlationId();
                f.count = m.entryCount();
                f.nextOrderId = m.nextOrderId();
                break;
            }
            default:
                break;
        }
    }
    catch (const std::exception &e)
    {
        f.kind = CoreFrame::Kind::MALFORMED;
        f.problem = e.what();
    }
    return f;
}

MeFrame decodeMe(const std::uint8_t *data, std::size_t length)
{
    MeFrame f;
    if (length < HEADER)
    {
        f.kind = MeFrame::Kind::MALFORMED;
        return f;
    }
    try
    {
        me::MessageHeader h(const_cast<char *>(reinterpret_cast<const char *>(data)), length);
        const bool head = h.templateId() == me::JournalHead::sbeTemplateId();
        if (h.schemaId() != me::MessageHeader::sbeSchemaId() ||
            (!head && h.templateId() != me::ClusterHeartbeat::sbeTemplateId()))
        {
            return f;
        }
        if (h.version() != me::MessageHeader::sbeSchemaVersion())
        {
            f.kind = MeFrame::Kind::MALFORMED;
            return f;
        }
        if (head)
        {
            me::JournalHead m;
            m.wrapForDecode(const_cast<char *>(reinterpret_cast<const char *>(data)), HEADER, h.blockLength(), h.version(),
                length);
            f.kind = MeFrame::Kind::JOURNAL_HEAD;
            f.version = h.version();
            f.checkTerm = m.checkTerm();
            f.checkTimeUs = m.checkTimeUs();
            f.journalHead = m.journalHead();
            return f;
        }
        me::ClusterHeartbeat m;
        m.wrapForDecode(const_cast<char *>(reinterpret_cast<const char *>(data)), HEADER, h.blockLength(), h.version(),
            length);
        f.kind = MeFrame::Kind::HEARTBEAT;
        f.version = h.version();
        f.meEpoch = m.meEpoch();
    }
    catch (const std::exception &)
    {
        f.kind = MeFrame::Kind::MALFORMED;
    }
    return f;
}

}}}}
