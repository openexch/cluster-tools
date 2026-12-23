#ifndef CLUSTER_TOOLS_ADAPTERS_SBE_FORWARDER_CODEC_H
#define CLUSTER_TOOLS_ADAPTERS_SBE_FORWARDER_CODEC_H

#include <cstddef>
#include <cstdint>

#include "cluster_tools/domain/EngineWire.h"
#include "cluster_tools/domain/forwarder/Dispatch.h"
#include "cluster_tools/domain/forwarder/MarketData.h"
#include "cluster_tools/domain/forwarder/ResyncMachine.h"
#include "cluster_tools/domain/forwarder/StartCheck.h"

// ForwarderCodec - the forwarder's wire. The only forwarder translation unit
// that includes generated SBE headers; this header pulls in none.
//
// Core side (money-schema id 2, header version exactly 12): decode 104 MeDispatch, 105 MeDispatchBatch,
// 108 PendingDispatchEnd, 109 AdmissionState, 101 OrderReject; encode 65 RequestPendingDispatch.
// ME side (order-schema id 1, header version exactly 13): encode 9 DurableOrderCommand and 10
// ReleaseCommandIds; decode 21 ClusterHeartbeat (meEpoch).
// Decode 22 BookSnapshot, 25 BookDelta and 26 TradeExecutionBatch (the book egress) by raw
// little-endian reads at static_assert-ed offsets, with the malformed rules (the rule itself lives
// in domain/forwarder MarketData.cpp); encode money 60 MarketTick.
//
// Every enum field is read RAW (no generated enum getter, which throws on an unknown value: a kind 4 or a
// releaseScope 2 must reach the classifier). Frames are checked before any field is read, by the exact rule of
// ExactShape.h: the header names the schema's block for the exact version (a block one byte larger is refused), every
// group states the schema's entry block, and the frame ends right after its last group (a trailing byte is refused).
// A frame that breaks it is malformed (false, nothing delivered). Nothing here throws, allocates or keeps state.
//
// Known and ignored (IGNORED_CORE_TEMPLATES, IGNORED_ME_TEMPLATES): frames the forwarder legitimately receives and has
// no use for, each named by id and checked to the same exact shape (ignoredCoreFrameExact / ignoredMeFrameExact).
// Every other template on either egress is unknown: the agent halts on it, naming where it arrived.

namespace cluster_tools { namespace sbe_adapter { namespace forwarder_codec {

using domain::forwarder::BookFrame;
using domain::forwarder::Dispatch;
using domain::forwarder::DurableCommand;
using domain::forwarder::MarketTick;
using domain::forwarder::TradeFrame;
using domain::forwarder::PendingRequest;
using domain::forwarder::ReleaseEntry;

inline constexpr std::uint16_t MONEY_SCHEMA_ID = 2;
inline constexpr std::uint16_t MONEY_VERSION = 14;
inline constexpr std::uint16_t MATCH_SCHEMA_ID = 1;
inline constexpr std::uint16_t MATCH_VERSION = 14;

inline constexpr std::uint16_t T_BALANCE_UPDATE = 12;            // known-ignored (a broadcast before the mask applies)
inline constexpr std::uint16_t T_SETTLEMENT_APPLIED = 13;        // known-ignored (idem)
inline constexpr std::uint16_t T_SETTLE_FAULT = 21;              // known-ignored (idem)
inline constexpr std::uint16_t T_BALANCE_UPDATE_BATCH = 22;      // known-ignored (idem)
inline constexpr std::uint16_t T_SETTLEMENT_APPLIED_BATCH = 24;  // known-ignored (idem)
inline constexpr std::uint16_t T_REQUEST_PENDING_DISPATCH = 65;
inline constexpr std::uint16_t T_REGISTER_SESSION = 80;
inline constexpr std::uint16_t T_ORDER_REJECT = 101;
inline constexpr std::uint16_t T_ME_DISPATCH = 104;
inline constexpr std::uint16_t T_ME_DISPATCH_BATCH = 105;
inline constexpr std::uint16_t T_PENDING_DISPATCH_END = 108;
inline constexpr std::uint16_t T_MARKET_TICK = 60;
inline constexpr std::uint16_t T_ADMISSION_STATE = 109;
inline constexpr std::uint16_t T_ADMIN_ACK = 110;
inline constexpr std::uint16_t T_CONFIG_APPLIED = 112;
inline constexpr std::uint16_t T_ORDER_FAULT = 113;
inline constexpr std::uint16_t T_REFERENCE_PRICE_ACK = 119;      // known-ignored
inline constexpr std::uint16_t T_START_CHECK_STATE = 120;
inline constexpr std::uint16_t T_START_CHECK_REPORT = 83;

inline constexpr std::uint16_t T_DURABLE_ORDER_COMMAND = 9;
inline constexpr std::uint16_t T_RELEASE_COMMAND_IDS = 10;
inline constexpr std::uint16_t T_REQUEST_JOURNAL_HEAD = 11;
inline constexpr std::uint16_t T_CLUSTER_HEARTBEAT = 21;
inline constexpr std::uint16_t T_JOURNAL_HEAD = 29;
inline constexpr std::uint16_t T_BOOK_SNAPSHOT = 22;
inline constexpr std::uint16_t T_TRADES_BATCH = 23;          // known-ignored by the forwarder
inline constexpr std::uint16_t T_ORDER_STATUS_BATCH = 24;    // known-ignored
inline constexpr std::uint16_t T_BOOK_DELTA = 25;
inline constexpr std::uint16_t T_OPEN_ORDERS_SNAPSHOT = 27;  // known-ignored
inline constexpr std::uint16_t T_TRADE_EXECUTION_BATCH = 26;

// The core egress templates the forwarder receives and does not act on. 12 / 22 / 13 / 24 / 21: the BALANCES and
// SETTLEMENTS broadcasts reach every session until its RegisterSession sets the channel mask (the core's default mask
// holds ACKS, BALANCES, SETTLEMENTS and SNAPSHOTS); 112 ConfigApplied and 113 OrderFault: CONTROL broadcasts; 110
// AdminAck: an ack the registrar did not take (not one for our RegisterSession); 119 ReferencePriceAck goes to a price
// receiver only, and is listed so that one frame of it cannot stop the process.
inline constexpr std::uint16_t IGNORED_CORE_TEMPLATES[] = { 12, 22, 13, 24, 21, 112, 113, 110, 119 };
// The ME egress templates the forwarder receives and does not act on: 23 TradesBatch, 24 OrderStatusBatch, 27
// OpenOrdersSnapshot (the book egress shares the session with them).
inline constexpr std::uint16_t IGNORED_ME_TEMPLATES[] = { 23, 24, 27 };

inline constexpr std::size_t MESSAGE_HEADER_LENGTH = 8;
inline constexpr std::size_t DISPATCH_BLOCK_V7 = 89;
inline constexpr std::size_t DURABLE_COMMAND_FRAME_LENGTH = 88;      // 8 + block 80
inline constexpr std::size_t REQUEST_PENDING_FRAME_LENGTH = 28;      // 8 + block 20
inline constexpr std::size_t RELEASE_ENTRY_LENGTH = 17;
inline constexpr std::size_t MARKET_TICK_FRAME_LENGTH = 60;          // 8 + block 52
inline constexpr std::size_t REQUEST_JOURNAL_HEAD_FRAME_LENGTH = 24; // 8 + block 16
inline constexpr std::size_t START_CHECK_REPORT_FRAME_LENGTH = 45;   // 8 + block 9 + group header 4 + one entry of 24
inline constexpr std::uint32_t RELEASE_FRAME_MAX_ENTRIES = 48;
inline constexpr std::size_t releaseFrameLength(std::uint32_t entries) { return 20 + RELEASE_ENTRY_LENGTH * entries; }
inline constexpr std::size_t RELEASE_FRAME_MAX_LENGTH = 20 + RELEASE_ENTRY_LENGTH * RELEASE_FRAME_MAX_ENTRIES; // 836

// The 32 B session header + this frame must fit one unfragmented message at the 1408 B MTU (5.1).
static_assert(RELEASE_FRAME_MAX_LENGTH + 32 <= 1408 - 32, "a full release frame stays one message at MTU 1408");

struct Header
{
    std::uint16_t blockLength = 0;
    std::uint16_t templateId = 0;
    std::uint16_t schemaId = 0;
    std::uint16_t version = 0;
};

// False if the frame is shorter than a message header.
bool readHeader(const std::uint8_t *frame, std::size_t length, Header &header) noexcept;

// Known-and-ignored: true when the template is in the list (core: money schema v14; ME: order schema v14).
bool isIgnoredCoreTemplate(std::uint16_t templateId) noexcept;
bool isIgnoredMeTemplate(std::uint16_t templateId) noexcept;
// True when the frame is an ignored template with exactly the schema's shape (the caller checked schema and version).
bool ignoredCoreFrameExact(const std::uint8_t *frame, std::size_t length) noexcept;
bool ignoredMeFrameExact(const std::uint8_t *frame, std::size_t length) noexcept;
// 110 AdminAck at exactly the schema's shape (checked before the registrar reads one).
bool adminAckExact(const std::uint8_t *frame, std::size_t length) noexcept;

// ---- core frames (the caller already checked schemaId 2 and the version)
// A dispatchSeq below 1 makes the frame malformed (the core mints from 1, so only a corrupt core can send
// one; it cannot be ordered, so nothing of the frame is delivered). *seqBelowOne (optional) says that was the reason.
bool decodeDispatch(const std::uint8_t *frame, std::size_t length, const Header &header, Dispatch &out,
    bool *seqBelowOne = nullptr) noexcept;

using DispatchSink = void (*)(void *context, const Dispatch &dispatch);
// Validates the whole 105 first (bounds, and every entry's dispatchSeq >= 1); only then calls sink once per entry, in group order. False = malformed.
bool decodeDispatchBatch(const std::uint8_t *frame, std::size_t length, const Header &header, DispatchSink sink,
    void *context, bool *seqBelowOne = nullptr) noexcept;

struct PendingEnd
{
    std::int64_t correlationId = 0;
    std::int32_t count = 0;
    std::int64_t headDispatchSeq = 0;
};
bool decodePendingEnd(const std::uint8_t *frame, std::size_t length, const Header &header, PendingEnd &out) noexcept;

struct Admission
{
    std::int32_t marketId = 0;
    std::uint8_t gateState = 0;     // raw
    std::uint32_t gateReasons = 0;  // raw bit set
    std::uint8_t haltedBy = 0;      // raw HaltedBy: who halted this market
};
bool decodeAdmission(const std::uint8_t *frame, std::size_t length, const Header &header, Admission &out) noexcept;

struct OrderRejectView
{
    std::int64_t correlationId = 0;
    std::uint16_t refTemplateId = 0;
    std::uint8_t reason = 0; // CoreRejectReason raw
};
inline constexpr std::uint8_t REJECT_INVALID = 15;
inline constexpr std::uint8_t REJECT_UNAUTHORIZED_CLASS = 20;
inline constexpr std::uint8_t REJECT_UNREGISTERED_SESSION = 35;
bool decodeOrderReject(const std::uint8_t *frame, std::size_t length, const Header &header, OrderRejectView &out) noexcept;

// 120: the newest open check (the last entry) and what the log line names. checks == 0: no check is open.
struct StartCheckView
{
    std::uint32_t checks = 0;
    domain::forwarder::CheckName newest; // {0, 0} without a check
    std::uint8_t openParts = 0;          // raw StartCheckParts: bit 0 match, bit 1 money
    std::uint8_t olderParts = 0;         // raw, those of them whose latest answer is older than the core
    bool checksDropped = false;          // too many checks at once: only an operator can pass
};
inline constexpr std::uint8_t START_CHECK_PART_MATCH = 1u << 0;
inline constexpr std::uint8_t START_CHECK_PART_MONEY = 1u << 1;
bool decodeStartCheckState(const std::uint8_t *frame, std::size_t length, const Header &header, StartCheckView &out) noexcept;
// 83, part MATCH with exactly one entry: returns the frame length (45), 0 if out is too small.
std::size_t encodeStartCheckReport(std::uint8_t *out, std::size_t capacity, std::int64_t correlationId,
    const domain::forwarder::CheckName &check, std::int64_t journalHead,
    domain::MoneyWire version) noexcept;

// 65: returns the frame length, 0 if out is too small.
std::size_t encodeRequestPendingDispatch(std::uint8_t *out, std::size_t capacity, const PendingRequest &request,
    domain::MoneyWire version) noexcept;

// ---- ME frames
// 21: false if not a heartbeat or not exactly the schema's block (version already checked = 13).
bool decodeHeartbeatEpoch(const std::uint8_t *frame, std::size_t length, const Header &header, std::int64_t &meEpoch) noexcept;
// 11: returns the frame length (24), 0 if out is too small.
std::size_t encodeRequestJournalHead(std::uint8_t *out, std::size_t capacity, const domain::forwarder::CheckName &check,
    domain::OrderWire version) noexcept;
struct JournalHeadView
{
    domain::forwarder::CheckName check; // echoed from the 11
    std::int64_t journalHead = 0;
};
// 29: false if not a JournalHead or not exactly the schema's block.
bool decodeJournalHead(const std::uint8_t *frame, std::size_t length, const Header &header, JournalHeadView &out) noexcept;
// 9 (block 80): returns the frame length (88), 0 if out is too small.
std::size_t encodeDurableCommand(std::uint8_t *out, std::size_t capacity, const DurableCommand &command,
    domain::OrderWire version) noexcept;
// 10: root releaseSeq, group of n entries; 0 if out is too small or n == 0.
std::size_t encodeReleaseCommandIds(std::uint8_t *out, std::size_t capacity, std::int64_t releaseSeq,
    const ReleaseEntry *entries, std::uint32_t n,
    domain::OrderWire version) noexcept;

// ---- the ME book egress (order schema, header version exactly 13 already checked by the caller)
// 22 / 25 / 26 by raw reads. Return true = well formed (out.malformed == NONE). False = malformed (out.malformed names
// the first rule broken) or the frame is not that template (Malformed::TEMPLATE); out.marketReadable /
// out.marketId say whether the market could still be read (a malformed 22 / 25 of a configured market breaks that ladder).
// A header block or a group entry block other than the schema's, or a byte after the last group, is malformed (the
// exact rule: no extension skipping). Nothing throws, allocates or keeps state; `out` is fully reset first.
bool decodeBookSnapshot(const std::uint8_t *frame, std::size_t length, const Header &header, BookFrame &out) noexcept;
bool decodeBookDelta(const std::uint8_t *frame, std::size_t length, const Header &header, BookFrame &out) noexcept;
// 26: the highest tradeId with its price; a malformed batch is dropped whole (nothing of it is used).
bool decodeTradeBatch(const std::uint8_t *frame, std::size_t length, const Header &header, TradeFrame &out) noexcept;

// ---- money 60 MarketTick. Returns the frame length (60), 0 if out is too small.
std::size_t encodeMarketTick(std::uint8_t *out, std::size_t capacity, const MarketTick &tick,
    domain::MoneyWire version) noexcept;

}}}

#endif
