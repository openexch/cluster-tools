// SchemaCoverageTest: the drift guard between the pinned engine schemas and what the forwarder and the bridge can place.
// Every message of the pinned money schema (core egress) and order schema (ME egress) is classified for each process
// that holds a session on that cluster: READ (decoded and acted on), IGNORED (on the process's known-ignored list,
// checked to its exact shape), or NOT_RECEIVED with the reason the core / ME never sends it to that session. A template
// the engines add, that this table does not classify, fails here (in CI), not as an F11 halt in production; a classified
// id the schema no longer has fails too, and the IGNORED rows must equal the codec's known-ignored lists exactly.
//
// The routing the NOT_RECEIVED reasons rest on (core CoreEventPublisher): a session's channel mask is CH_ALL (ACKS,
// BALANCES, SETTLEMENTS, SNAPSHOTS) until its RegisterSession sets it; ORIGIN replies go to the requesting session
// whatever its mask; BROADCAST frames go to every session whose mask has the channel. The forwarder registers
// DISPATCH | CONTROL, the bridge ACKS | SETTLEMENTS. ORDERS (102 OrderEvent / 103 OrderEventBatch) is never in either.
#include "doctest/doctest.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "cluster_tools/adapters/sbe/BridgeCodec.h"
#include "cluster_tools/adapters/sbe/ForwarderCodec.h"

namespace fc = cluster_tools::sbe_adapter::forwarder_codec;
namespace bc = cluster_tools::sbe_adapter::bridge_codec;

namespace {

enum class Kind
{
    READ,
    IGNORED,
    READ_OR_IGNORED, // read when it answers this process's own request, known-ignored otherwise
    NOT_RECEIVED,
};

struct Row
{
    std::uint16_t id;
    Kind kind;
    const char *why;
};

std::map<std::uint16_t, std::string> schemaMessages(const char *path)
{
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), "cannot read the pinned schema " << path);
    std::stringstream text;
    text << in.rdbuf();
    const std::string xml = text.str();
    std::map<std::uint16_t, std::string> out;
    const std::regex message("<sbe:message\\b([^>]*)>");
    const std::regex id("\\bid=\"([0-9]+)\"");
    const std::regex name("\\bname=\"([^\"]+)\"");
    for (auto it = std::sregex_iterator(xml.begin(), xml.end(), message); it != std::sregex_iterator(); ++it)
    {
        const std::string attributes = (*it)[1].str();
        std::smatch m;
        REQUIRE_MESSAGE(std::regex_search(attributes, m, id), "a message without an id in " << path);
        const auto templateId = static_cast<std::uint16_t>(std::stoi(m[1].str()));
        std::string label = "?";
        if (std::regex_search(attributes, m, name))
        {
            label = m[1].str();
        }
        REQUIRE_MESSAGE(out.emplace(templateId, label).second, "template id " << templateId << " twice in " << path);
    }
    REQUIRE_MESSAGE(!out.empty(), "no message in " << path);
    return out;
}

template<std::size_t N>
std::set<std::uint16_t> setOf(const std::uint16_t (&ids)[N])
{
    return std::set<std::uint16_t>(ids, ids + N);
}

// Every schema message classified, no stale or doubled row, a reason on every NOT_RECEIVED, and the IGNORED rows equal
// to the codec's list. One line per problem; empty when the side is covered.
std::vector<std::string> problemsOf(const std::string &side, const std::map<std::uint16_t, std::string> &schema,
    const std::vector<Row> &rows, const std::set<std::uint16_t> &codecIgnored)
{
    std::vector<std::string> problems;
    std::map<std::uint16_t, const Row *> table;
    std::set<std::uint16_t> tableIgnored;
    for (const Row &row : rows)
    {
        const std::string id = std::to_string(row.id);
        if (!table.emplace(row.id, &row).second)
        {
            problems.push_back(side + ": template " + id + " classified twice");
        }
        if (schema.count(row.id) == 0)
        {
            problems.push_back(side + ": template " + id + " is classified but the pinned schema has no such message");
        }
        if (Kind::NOT_RECEIVED == row.kind && (nullptr == row.why || row.why[0] == '\0'))
        {
            problems.push_back(side + ": template " + id + " is NOT_RECEIVED without a reason");
        }
        if (Kind::IGNORED == row.kind || Kind::READ_OR_IGNORED == row.kind)
        {
            tableIgnored.insert(row.id);
        }
    }
    for (const auto &[templateId, name] : schema)
    {
        if (table.count(templateId) == 0)
        {
            problems.push_back(side + ": the pinned schema has template " + std::to_string(templateId) + " (" + name +
                ") that is neither read, known-ignored nor listed as not received: classify it before the engines ship "
                "it (a frame of it would stop the process with F11)");
        }
    }
    if (tableIgnored != codecIgnored)
    {
        problems.push_back(side + ": the IGNORED rows differ from the codec's known-ignored list");
    }
    return problems;
}

void requireCovered(const std::vector<std::string> &problems)
{
    for (const std::string &p : problems)
    {
        FAIL_CHECK(p);
    }
    CHECK(problems.empty());
}

// Commands and requests travel INTO the cluster (ingress); the engines never put them on egress.
constexpr const char *INGRESS = "an ingress command or request: never on egress";

}

TEST_CASE("SchemaCoverageTest.everyCoreTemplateIsPlacedByTheForwarder")
{
    const auto schema = schemaMessages(CT_MONEY_SCHEMA_FILE);
    const std::vector<Row> rows = {
        // ingress
        { 1, Kind::NOT_RECEIVED, INGRESS }, { 2, Kind::NOT_RECEIVED, INGRESS }, { 7, Kind::NOT_RECEIVED, INGRESS },
        { 8, Kind::NOT_RECEIVED, INGRESS }, { 9, Kind::NOT_RECEIVED, INGRESS }, { 31, Kind::NOT_RECEIVED, INGRESS },
        { 32, Kind::NOT_RECEIVED, INGRESS }, { 50, Kind::NOT_RECEIVED, INGRESS }, { 51, Kind::NOT_RECEIVED, INGRESS },
        { 52, Kind::NOT_RECEIVED, INGRESS }, { 53, Kind::NOT_RECEIVED, INGRESS }, { 54, Kind::NOT_RECEIVED, INGRESS },
        { 55, Kind::NOT_RECEIVED, INGRESS }, { 56, Kind::NOT_RECEIVED, INGRESS }, { 60, Kind::NOT_RECEIVED, INGRESS },
        { 61, Kind::NOT_RECEIVED, INGRESS }, { 62, Kind::NOT_RECEIVED, INGRESS }, { 63, Kind::NOT_RECEIVED, INGRESS },
        { 64, Kind::NOT_RECEIVED, INGRESS }, { 65, Kind::NOT_RECEIVED, INGRESS }, { 66, Kind::NOT_RECEIVED, INGRESS },
        { 67, Kind::NOT_RECEIVED, INGRESS }, { 68, Kind::NOT_RECEIVED, INGRESS }, { 70, Kind::NOT_RECEIVED, INGRESS },
        { 71, Kind::NOT_RECEIVED, INGRESS }, { 72, Kind::NOT_RECEIVED, INGRESS }, { 73, Kind::NOT_RECEIVED, INGRESS },
        { 74, Kind::NOT_RECEIVED, INGRESS }, { 75, Kind::NOT_RECEIVED, INGRESS }, { 76, Kind::NOT_RECEIVED, INGRESS },
        { 77, Kind::NOT_RECEIVED, INGRESS }, { 80, Kind::NOT_RECEIVED, INGRESS }, { 81, Kind::NOT_RECEIVED, INGRESS },
        { 82, Kind::NOT_RECEIVED, INGRESS }, { 83, Kind::NOT_RECEIVED, INGRESS }, { 84, Kind::NOT_RECEIVED, INGRESS },
        // ORIGIN replies to requests the forwarder never sends
        { 14, Kind::NOT_RECEIVED, "WithdrawReject: ORIGIN reply to a Withdraw" },
        { 15, Kind::NOT_RECEIVED, "DepositAck: ORIGIN reply to a Deposit" },
        { 16, Kind::NOT_RECEIVED, "WithdrawAck: ORIGIN reply to a Withdraw" },
        { 17, Kind::NOT_RECEIVED, "FeedPositionReport: ORIGIN reply to the bridge's QueryFeedPosition / FeedHalt" },
        { 18, Kind::NOT_RECEIVED, "BalanceSnapshotEnd: ORIGIN reply to RequestBalanceSnapshot" },
        { 19, Kind::NOT_RECEIVED, "HoldSnapshotEntry: ORIGIN reply to RequestHoldSnapshot" },
        { 20, Kind::NOT_RECEIVED, "HoldSnapshotEnd: ORIGIN reply to RequestHoldSnapshot" },
        { 25, Kind::NOT_RECEIVED, "HoldSnapshotBatch: the batched 19, ORIGIN" },
        { 100, Kind::NOT_RECEIVED, "OrderAck: ORIGIN reply to an order command" },
        { 106, Kind::NOT_RECEIVED, "OrderSnapshotBatch: ORIGIN reply to RequestOrderSnapshot" },
        { 107, Kind::NOT_RECEIVED, "OrderSnapshotEnd: ORIGIN reply to RequestOrderSnapshot" },
        { 111, Kind::NOT_RECEIVED, "DepositReject: ORIGIN reply to a Deposit" },
        { 114, Kind::NOT_RECEIVED, "SettleRejected: ORIGIN reply to the bridge's trade frame" },
        { 115, Kind::NOT_RECEIVED, "OrderEventsPage: ORIGIN reply to RequestOrderEvents" },
        { 116, Kind::NOT_RECEIVED, "OrderEventsEnd: ORIGIN reply to RequestOrderEvents" },
        { 117, Kind::NOT_RECEIVED, "UserBalances: ORIGIN reply to RequestUserBalances" },
        { 118, Kind::NOT_RECEIVED, "CoreConfigReport: ORIGIN reply to RequestCoreConfig" },
        // the ORDERS channel, never in the default mask nor in DISPATCH | CONTROL
        { 102, Kind::NOT_RECEIVED, "OrderEvent: BROADCAST on ORDERS, a channel the forwarder never holds" },
        { 103, Kind::NOT_RECEIVED, "OrderEventBatch: the batched 102, ORDERS" },
        // read
        { fc::T_ORDER_REJECT, Kind::READ, "" },
        { fc::T_ME_DISPATCH, Kind::READ, "" },
        { fc::T_ME_DISPATCH_BATCH, Kind::READ, "" },
        { fc::T_PENDING_DISPATCH_END, Kind::READ, "" },
        { fc::T_ADMISSION_STATE, Kind::READ, "" },
        { fc::T_ADMIN_ACK, Kind::READ_OR_IGNORED, "" },
        // known-ignored: BALANCES / SETTLEMENTS broadcasts before the RegisterSession mask, CONTROL frames not acted on
        { fc::T_BALANCE_UPDATE, Kind::IGNORED, "" },
        { fc::T_BALANCE_UPDATE_BATCH, Kind::IGNORED, "" },
        { fc::T_SETTLEMENT_APPLIED, Kind::IGNORED, "" },
        { fc::T_SETTLEMENT_APPLIED_BATCH, Kind::IGNORED, "" },
        { fc::T_SETTLE_FAULT, Kind::IGNORED, "" },
        { fc::T_CONFIG_APPLIED, Kind::IGNORED, "" },
        { fc::T_ORDER_FAULT, Kind::IGNORED, "" },
        { fc::T_START_CHECK_STATE, Kind::IGNORED, "" },
        // never sent to a forwarder, ignored all the same
        { fc::T_REFERENCE_PRICE_ACK, Kind::IGNORED, "" },
    };
    requireCovered(problemsOf("ct-forwarder core egress", schema, rows, setOf(fc::IGNORED_CORE_TEMPLATES)));
}

TEST_CASE("SchemaCoverageTest.everyMeTemplateIsPlacedByTheForwarder")
{
    const auto schema = schemaMessages(CT_MATCH_SCHEMA_FILE);
    const std::vector<Row> rows = {
        { 7, Kind::NOT_RECEIVED, INGRESS },
        { 8, Kind::NOT_RECEIVED, INGRESS },
        { fc::T_DURABLE_ORDER_COMMAND, Kind::NOT_RECEIVED, INGRESS },
        { fc::T_RELEASE_COMMAND_IDS, Kind::NOT_RECEIVED, INGRESS },
        { 11, Kind::NOT_RECEIVED, INGRESS },
        { 29, Kind::NOT_RECEIVED, "JournalHead: ORIGIN reply to RequestJournalHead, which the forwarder does not send" },
        { fc::T_CLUSTER_HEARTBEAT, Kind::READ, "" },
        { fc::T_BOOK_SNAPSHOT, Kind::READ, "" },
        { fc::T_BOOK_DELTA, Kind::READ, "" },
        { fc::T_TRADE_EXECUTION_BATCH, Kind::READ, "" },
        { fc::T_TRADES_BATCH, Kind::IGNORED, "" },
        { fc::T_ORDER_STATUS_BATCH, Kind::IGNORED, "" },
        { fc::T_OPEN_ORDERS_SNAPSHOT, Kind::IGNORED, "" },
    };
    requireCovered(problemsOf("ct-forwarder ME egress", schema, rows, setOf(fc::IGNORED_ME_TEMPLATES)));
}

TEST_CASE("SchemaCoverageTest.everyCoreTemplateIsPlacedByTheBridge")
{
    namespace domain = cluster_tools::domain::bridge;
    const auto schema = schemaMessages(CT_MONEY_SCHEMA_FILE);
    const std::vector<Row> rows = {
        // ingress
        { 1, Kind::NOT_RECEIVED, INGRESS }, { 2, Kind::NOT_RECEIVED, INGRESS }, { 7, Kind::NOT_RECEIVED, INGRESS },
        { 8, Kind::NOT_RECEIVED, INGRESS }, { 9, Kind::NOT_RECEIVED, INGRESS }, { 31, Kind::NOT_RECEIVED, INGRESS },
        { 32, Kind::NOT_RECEIVED, INGRESS }, { 50, Kind::NOT_RECEIVED, INGRESS }, { 51, Kind::NOT_RECEIVED, INGRESS },
        { 52, Kind::NOT_RECEIVED, INGRESS }, { 53, Kind::NOT_RECEIVED, INGRESS }, { 54, Kind::NOT_RECEIVED, INGRESS },
        { 55, Kind::NOT_RECEIVED, INGRESS }, { 56, Kind::NOT_RECEIVED, INGRESS }, { 60, Kind::NOT_RECEIVED, INGRESS },
        { 61, Kind::NOT_RECEIVED, INGRESS }, { 62, Kind::NOT_RECEIVED, INGRESS }, { 63, Kind::NOT_RECEIVED, INGRESS },
        { 64, Kind::NOT_RECEIVED, INGRESS }, { 65, Kind::NOT_RECEIVED, INGRESS }, { 66, Kind::NOT_RECEIVED, INGRESS },
        { 67, Kind::NOT_RECEIVED, INGRESS }, { 68, Kind::NOT_RECEIVED, INGRESS }, { 70, Kind::NOT_RECEIVED, INGRESS },
        { 71, Kind::NOT_RECEIVED, INGRESS }, { 72, Kind::NOT_RECEIVED, INGRESS }, { 73, Kind::NOT_RECEIVED, INGRESS },
        { 74, Kind::NOT_RECEIVED, INGRESS }, { 75, Kind::NOT_RECEIVED, INGRESS }, { 76, Kind::NOT_RECEIVED, INGRESS },
        { 77, Kind::NOT_RECEIVED, INGRESS }, { 80, Kind::NOT_RECEIVED, INGRESS }, { 81, Kind::NOT_RECEIVED, INGRESS },
        { 82, Kind::NOT_RECEIVED, INGRESS }, { 83, Kind::NOT_RECEIVED, INGRESS }, { 84, Kind::NOT_RECEIVED, INGRESS },
        // ORIGIN replies to requests the bridge never sends
        { 14, Kind::NOT_RECEIVED, "WithdrawReject: ORIGIN reply to a Withdraw" },
        { 15, Kind::NOT_RECEIVED, "DepositAck: ORIGIN reply to a Deposit" },
        { 16, Kind::NOT_RECEIVED, "WithdrawAck: ORIGIN reply to a Withdraw" },
        { 18, Kind::NOT_RECEIVED, "BalanceSnapshotEnd: ORIGIN reply to RequestBalanceSnapshot" },
        { 19, Kind::NOT_RECEIVED, "HoldSnapshotEntry: ORIGIN reply to RequestHoldSnapshot" },
        { 20, Kind::NOT_RECEIVED, "HoldSnapshotEnd: ORIGIN reply to RequestHoldSnapshot" },
        { 25, Kind::NOT_RECEIVED, "HoldSnapshotBatch: the batched 19, ORIGIN" },
        { 100, Kind::NOT_RECEIVED, "OrderAck: ORIGIN reply to an order command" },
        { 104, Kind::NOT_RECEIVED, "MeDispatch: DISPATCH, a channel the bridge never holds; ORIGIN only to RequestPendingDispatch" },
        { 105, Kind::NOT_RECEIVED, "MeDispatchBatch: the batched 104, DISPATCH" },
        { 106, Kind::NOT_RECEIVED, "OrderSnapshotBatch: ORIGIN reply to RequestOrderSnapshot" },
        { 107, Kind::NOT_RECEIVED, "OrderSnapshotEnd: ORIGIN reply to RequestOrderSnapshot" },
        { 108, Kind::NOT_RECEIVED, "PendingDispatchEnd: ORIGIN reply to RequestPendingDispatch" },
        { 111, Kind::NOT_RECEIVED, "DepositReject: ORIGIN reply to a Deposit" },
        { 112, Kind::NOT_RECEIVED, "ConfigApplied: BROADCAST on CONTROL, a channel the bridge never holds" },
        { 113, Kind::NOT_RECEIVED, "OrderFault: BROADCAST on CONTROL, a channel the bridge never holds" },
        { 115, Kind::NOT_RECEIVED, "OrderEventsPage: ORIGIN reply to RequestOrderEvents" },
        { 116, Kind::NOT_RECEIVED, "OrderEventsEnd: ORIGIN reply to RequestOrderEvents" },
        { 117, Kind::NOT_RECEIVED, "UserBalances: ORIGIN reply to RequestUserBalances" },
        { 118, Kind::NOT_RECEIVED, "CoreConfigReport: ORIGIN reply to RequestCoreConfig" },
        { 102, Kind::NOT_RECEIVED, "OrderEvent: BROADCAST on ORDERS, a channel the bridge never holds" },
        { 103, Kind::NOT_RECEIVED, "OrderEventBatch: the batched 102, ORDERS" },
        // read (the domain: 17 / 110 / 114; the app: 13 / 101)
        { domain::T_FEED_POSITION_REPORT, Kind::READ, "" },
        { domain::T_ADMIN_ACK, Kind::READ, "" },
        { domain::T_SETTLE_REJECTED, Kind::READ, "" },
        { bc::T_SETTLEMENT_APPLIED, Kind::READ, "" },
        { bc::T_ORDER_REJECT, Kind::READ, "" },
        // known-ignored: BALANCES before the mask, SETTLEMENTS broadcasts it does not act on, its registration's 109
        { 12, Kind::IGNORED, "" },
        { 22, Kind::IGNORED, "" },
        { 21, Kind::IGNORED, "" },
        { 24, Kind::IGNORED, "" },
        { 109, Kind::IGNORED, "" },
        // never sent to a bridge (a price receiver's reply; CONTROL), ignored all the same
        { 119, Kind::IGNORED, "" },
        { 120, Kind::IGNORED, "" },
    };
    requireCovered(problemsOf("ct-bridge core egress", schema, rows, setOf(bc::IGNORED_EGRESS_TEMPLATES)));
}

TEST_CASE("SchemaCoverageTest.theGuardReportsEveryDrift")
{
    const std::map<std::uint16_t, std::string> schema = { { 1, "Cmd" }, { 2, "Reply" }, { 3, "Broadcast" } };
    const std::vector<Row> covered = { { 1, Kind::NOT_RECEIVED, INGRESS }, { 2, Kind::READ, "" }, { 3, Kind::IGNORED, "" } };
    CHECK(problemsOf("t", schema, covered, { 3 }).empty());
    // a new engine template without a row
    const std::map<std::uint16_t, std::string> grown = { { 1, "Cmd" }, { 2, "Reply" }, { 3, "Broadcast" }, { 4, "New" } };
    auto p = problemsOf("t", grown, covered, { 3 });
    REQUIRE(p.size() == 1);
    CHECK(p[0].find("template 4 (New) that is neither read, known-ignored nor listed as not received") != std::string::npos);
    // a row the schema dropped, a reasonless NOT_RECEIVED, and an IGNORED row the codec does not list
    const std::vector<Row> drifted = { { 1, Kind::NOT_RECEIVED, "" }, { 2, Kind::READ, "" }, { 3, Kind::IGNORED, "" },
        { 9, Kind::READ, "" } };
    p = problemsOf("t", schema, drifted, {});
    CHECK(p.size() == 3);
}
