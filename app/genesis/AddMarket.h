#ifndef CLUSTER_TOOLS_APP_GENESIS_ADD_MARKET_H
#define CLUSTER_TOOLS_APP_GENESIS_ADD_MARKET_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cluster_tools/domain/EngineConfig.h"
#include "genesis/GenesisPlan.h"
#include "genesis/GenesisState.h"

// ct-genesis add-market: one market for a running core and ME, one step per call, each safe to repeat. Pure: the command
// line, the input file, what the ME members report and the result line. The steps themselves: AddMarketRunner.h.
//
//   add-market prepare <file> --core-build B --match-build B
//   add-market core <file> --core-build B --match-build B
//   add-market match --market-id N --core-build B --match-build B
//   add-market open --market-id N --core-build B --match-build B
//   add-market status --market-id N

namespace cluster_tools { namespace app { namespace genesis {

// The input of `prepare` and `core`: the row, its first risk record, the example order and the new assets. Nothing is filled in.
struct MarketListing
{
    std::int64_t genesisId = 0;
    std::uint32_t expectedConfigVersion = 0; // the core's recorded one, as the reviewer saw it
    CoreMarket market;
    RiskRow risk;                            // marketId = market.marketId
    std::int64_t examplePrice = 0;
    std::int64_t exampleQuantity = 0;
    std::vector<CoreAsset> newAssets;        // ascending assetId
};

struct ListingResult
{
    MarketListing listing;
    std::vector<std::string> errors;
    bool ok() const { return errors.empty(); }
};

// Strict, as the genesis input: every key required, an unknown one refused. The rows themselves are judged by the core.
ListingResult parseListing(const std::string &text);

struct AddMarketCommand
{
    enum class Step : std::uint8_t
    {
        PREPARE,
        CORE,
        MATCH,
        OPEN,
        STATUS,
    };
    Step step = Step::STATUS;
    std::string file;              // PREPARE, CORE
    std::int32_t marketId = 0;     // MATCH, OPEN, STATUS
    // All but STATUS: the build every member of the cluster must name on /health. No member reports that it has the
    // command, so the caller says which builds do.
    std::string coreBuild;
    std::string matchBuild;
};

const char *stepName(AddMarketCommand::Step step) noexcept;

struct AddMarketCommandResult
{
    AddMarketCommand command;
    std::string error; // empty = parsed
};

// The arguments after "add-market".
AddMarketCommandResult parseAddMarket(const std::vector<std::string> &args);

// How a step ended. NOTHING was sent with REFUSED and FAILED, but `match` can end so after a PrepareMarket, which records
// nothing, and never after an AddMarket. STALE and REJECTED from `match` are inferred from the members' counters: run the
// step or status again, never read them as "not recorded". NO_ANSWER: the command was sent and may have been
// applied, or may still be; repeating the step is safe and tells. A process that ends with any exit code not listed
// here (70, a signal) is read as NO_ANSWER.
enum class Outcome : std::uint8_t
{
    ACCEPTED,  // 0   `status`: read
    FAILED,    // 1   a cluster could not be read or reached
    REFUSED,   // 3   by this tool
    DUPLICATE, // 10  the engine already has exactly this market
    STALE,     // 11  the engine's configVersion is not the expected one
    REJECTED,  // 12  by the engine
    NO_ANSWER, // 13
};

const char *outcomeName(Outcome outcome) noexcept;
int exitCode(Outcome outcome) noexcept;

// What one ME member reports on /metrics.
struct MatchMember
{
    std::int32_t memberId = -1;
    std::string build;
    std::string problem;                 // not empty: the rest is not set
    domain::EngineConfig created;        // the recorded creation values, no markets
    std::string configHash;
    std::uint32_t configVersion = 0;     // recorded; of the same scrape as configHash
    // AddMarket decisions of this process, by result
    std::int64_t accepted = 0;
    std::int64_t duplicates = 0;
    std::int64_t stale = 0;
    std::int64_t rejected = 0;
    // Heap of this process: what one more market may take, and what it takes, its book included. Nothing = the gauge is missing; -1 = the member does not know.
    std::optional<std::int64_t> roomBytes;
    std::optional<std::int64_t> costBytes;
    // The market this process has built ahead (0 none, -1 its last build failed), the hash that says for which row and
    // config, and how many builds it has started. One state of the member.
    std::optional<std::int64_t> preparedMarket;
    std::string preparedHash;
    std::optional<std::int64_t> prepareAttempts;
};

// The value of the one unlabelled sample `name`, or nothing when it is absent, repeated or not an integer.
std::optional<std::int64_t> metricValue(const std::string &metrics, const std::string &name);

MatchMember matchMember(const MemberBuild &member);

// The ME rows of a core catalog, ascending market id.
std::vector<domain::MarketDef> matchRows(const std::vector<CoreMarket> &catalog);

// How many of the catalog's rows, from the first, the member has recorded: the config hash covers every value, so it is
// proof. Nothing when the hash is that of no prefix.
std::optional<std::size_t> recordedRows(const MatchMember &member, const std::vector<domain::MarketDef> &catalog);

// Every member of a cluster must name `coreBuild` or `matchBuild`, and every ME member must report the AddMarket
// counters. Empty = holds.
std::string listingBuildRefusal(const std::vector<MemberBuild> &members, const std::string &coreBuild,
    const std::string &matchBuild);

// Every ME member must report the same recorded configVersion and config hash: that version is the one an AddMarket names.
// Empty = holds.
std::string matchConfigRefusal(const std::vector<MatchMember> &members);

// Every ME member must have the heap for `row`. The engine allocates the book when it applies the command, on every member
// at the same log entry and again at each restart, so a row that does not fit stops the whole cluster. Empty = fits.
std::string listingRoomRefusal(const std::vector<MatchMember> &members, const domain::MarketDef &row);

// What match_listing_prepared_hash shows for `row`, prepared for an AddMarket that names `configVersion`.
std::string preparedHash(std::int64_t genesisId, std::uint32_t configVersion, const domain::MarketDef &row);

// The member has built exactly `row` ahead, for the config it has now.
bool hasPrepared(const MatchMember &member, std::int64_t genesisId, const domain::MarketDef &row);

struct AddMarketReport
{
    Outcome outcome = Outcome::FAILED;
    std::string reason;                          // REJECTED by the core: the CoreRejectReason name
    std::optional<std::uint32_t> configVersion;  // the engine's, after its decision
    std::string detail;
    std::string status;                          // `status`: the JSON members "core" and "match", ready to insert
};

// The last line a step prints: one JSON object.
std::string resultLine(AddMarketCommand::Step step, std::int32_t marketId, const AddMarketReport &report);

std::string jsonText(const std::string &s);

}}}

#endif
