#ifndef CLUSTER_TOOLS_APP_GENESIS_GENESIS_STATE_H
#define CLUSTER_TOOLS_APP_GENESIS_GENESIS_STATE_H

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "genesis/GenesisPlan.h"

// What the genesis tool reads back from the two clusters, and the judgement made from it. Pure: no wire, no I/O.
//
// Every decision is taken on REPLICATED state (never on a log position: an idle core appends from
// its drain timer): the ME's recorded genesis identity (ClusterHeartbeat.meEpoch), and on the core the feed position
// report (money journal armed, the bound ME epoch, the applied cursors), the core config report (config and behaviour
// version, the genesisId, the limits record, the global gate, the per-market risk rows), the balance, hold and order
// snapshots. A catalog also checks every core member's digest of the complete replicated risk rows, including the
// limits absent from the report. The activation record is the tool's own output file, read back by status and verify.
//
// Phases, in the cut's genesis order (the harness steps snapshot_genesis and start_tap_witness are not tool phases):
//   me_genesis         ME EngineConfig FRESH; done when the ME epoch equals the plan's genesisId
//   arm_money_journal  ADMIN SetMoneyJournal on; done when the feed report says journalEnabled
//   core_genesis       CoreConfig 1 at the selected behaviour on the virgin ledger, then CoreLimitsSet (the core takes no
//                      deposit and no OPEN before it), then, with the plan's gate
//                      OPEN_AT_GENESIS, the ADMIN OPEN of the global gate (retried until the bridge's bind of the ME
//                      epoch is in the log); done at config 1, the selected behaviour, the plan's genesisId, the planned
//                      limits record and the gate OPEN. With
//                      HELD_FOR_GO_LIVE nothing opens the gate: done at the same record with the gate held (SUSPENDED
//                      with exactly the GENESIS reason) or OPEN (opened later by open_gate); any other gate is foreign
//   configure_risk     a RiskConfigSet per plan row; done when every row reads back equal to the plan
//   fund               the TOOL deposits; done when the balances equal the funding table exactly and nothing is held
//   verify_funded      a check, not a state: the funded balances, no hold, no order, the journal armed, the gate OPEN
//                      (held or OPEN with HELD_FOR_GO_LIVE)
//   activate           sends nothing: checks the genesis record and the funded state, then writes the activation record;
//                      done when the core reads the genesis record and the record names this genesisId
// A cluster is EMPTY when nothing above has happened and no money, order or feed fact exists. A verb runs only on the
// exact prefix its phase expects (the prefix rule); a partial or foreign state is refused, and its recovery is wipe and
// redo.

namespace cluster_tools { namespace app { namespace genesis {

inline constexpr const char *NOT_EMPTY_REFUSAL = "cluster is not empty: genesis refused";
inline constexpr const char *NOT_A_PREFIX_REFUSAL = "genesis state is not a prefix of the plan";
inline constexpr const char *MIXED_BUILD_REFUSAL = "the members do not run one build: genesis refused";

enum class Phase : std::uint8_t
{
    ME_GENESIS,
    ARM_MONEY_JOURNAL,
    CORE_GENESIS,
    CONFIGURE_RISK,
    FUND,
    VERIFY_FUNDED,
    ACTIVATE,
};

inline constexpr std::array<Phase, 7> ALL_PHASES = { Phase::ME_GENESIS, Phase::ARM_MONEY_JOURNAL, Phase::CORE_GENESIS,
    Phase::CONFIGURE_RISK, Phase::FUND, Phase::VERIFY_FUNDED, Phase::ACTIVATE };

const char *phaseName(Phase phase) noexcept;
std::optional<Phase> phaseByName(const std::string &name);

// GateState / GateReasons of the money schema (bit = GateReason value).
inline constexpr std::uint8_t GATE_OPEN = 0;
inline constexpr std::uint8_t GATE_SUSPENDED = 1;
inline constexpr std::uint32_t GATE_REASON_ADMIN_BIT = 1u << 0;
inline constexpr std::uint32_t GATE_REASON_GENESIS_BIT = 1u << 5;
// The core has no forwarder or no bridge registered, 5 s after the genesis or after it lost one. It clears this reason
// by itself once both are registered; an ADMIN OPEN meanwhile is refused with the reject reason below.
inline constexpr std::uint32_t GATE_REASON_NO_MATCHING_BIT = 1u << 13;
inline constexpr std::uint8_t REJECT_ME_LANE_INACTIVE = 41; // no bridge has bound the ME epoch in the core's log yet
inline constexpr std::uint8_t REJECT_NO_MATCHING = 50;
inline constexpr std::uint32_t GATE_REASON_BOOK_PENDING_BIT = 1u << 12; // a market whose book the ME has not reported yet

struct MarketReport
{
    std::int32_t marketId = 0;
    std::uint32_t riskConfigVersion = 0;
    std::int64_t minQuantity = 0;
    std::int64_t maxQuantity = 0;
    std::int64_t minNotional = 0;
    std::int64_t maxNotional = 0;
    std::uint8_t haltedBy = 0; // raw HaltedBy, 0 = not halted
    std::uint8_t gateState = GATE_SUSPENDED;
    std::uint32_t gateReasons = 0;
};

struct CoreObserved
{
    // FeedPositionReport (QueryFeedPosition)
    bool journalEnabled = false;
    std::int64_t lastAppliedTradeId = 0;
    std::int64_t feedMeEpoch = 0;
    std::int64_t lastAppliedJournalSeq = 0;
    bool feedHalted = false;
    std::uint8_t haltReason = 0;
    // CoreConfigReport (RequestCoreConfig)
    std::uint32_t configVersion = 0;
    std::uint32_t behaviorVersion = 0;
    std::int64_t genesisId = 0;
    Limits limits;
    std::uint8_t gateState = GATE_SUSPENDED;
    std::uint32_t gateReasons = 0;
    std::vector<MarketReport> markets;
    std::string riskDigest; // riskSha256 from every core member's /health, never inferred from the CoreConfigReport subset
    std::uint16_t maxWireVersion = 0;
    std::vector<CoreMarket> marketDefs;
    std::vector<CoreAsset> assets;
    // snapshots
    std::map<std::pair<std::int64_t, std::int32_t>, std::pair<std::int64_t, std::int64_t>> balances; // (user, asset) -> (available, locked)
    std::size_t holds = 0;
    std::size_t orders = 0;
};

struct ActivationSeen
{
    bool present = false;
    std::int64_t genesisId = 0;
    // The record's top-level "gate": the mode the genesis ran with. Empty for a record written before the key existed:
    // that tool always opened the gate at the genesis (read as OPEN_AT_GENESIS).
    std::string gateMode;
    std::string problem; // a record that exists but cannot be read
};

// The config one ME member has recorded, from its /metrics. Read once the genesis is activated.
struct MatchObserved
{
    std::int32_t memberId = -1;
    std::string configHash;
    std::int64_t configVersion = 0;
    std::string problem; // not empty: not read, and judges nothing
};

struct Observed
{
    std::int64_t meEpoch = 0;
    CoreObserved core;
    ActivationSeen activation;
    std::vector<MatchObserved> match;
};

enum class PhaseStatus : std::uint8_t
{
    NOT_STARTED,
    PARTIAL,      // started, not complete: not a prefix
    DONE,
    FOREIGN,      // a fact of another genesis or of trading: not a prefix
    CHECK_PASSES, // verify_funded only
    CHECK_FAILS,  // verify_funded only
};

const char *statusName(PhaseStatus status) noexcept;

struct PhaseLine
{
    Phase phase = Phase::ME_GENESIS;
    PhaseStatus status = PhaseStatus::NOT_STARTED;
    std::string detail;
};

enum class Overall : std::uint8_t
{
    EMPTY,         // nothing of a genesis, nothing of trading
    PREFIX,        // an exact prefix: the next phase can run
    COMPLETE,      // every phase done and the activation record written
    NOT_A_PREFIX,  // started, not done, and not continuable: wipe and redo
};

const char *overallName(Overall overall) noexcept;

struct Assessment
{
    std::vector<PhaseLine> lines;            // one per phase, in order
    Overall overall = Overall::EMPTY;
    std::optional<Phase> lastComplete;       // the last DONE phase of the exact prefix (verify_funded is a check and
                                             // is named only when activate resumes after it)
    std::optional<Phase> next;               // the phase to run next (PREFIX only)
    std::string detail;                      // why NOT_A_PREFIX, or why not EMPTY
    std::vector<std::string> emptinessFacts; // every non-empty fact (empty list = EMPTY)
};

Assessment assess(const GenesisPlan &plan, const Observed &observed);

// SHA-256 of every field of each versioned RiskConfigSet, in market id order, bound to this genesis.
std::string catalogRiskDigest(const GenesisPlan &plan);

// Compare the recorded catalog to the exact, normalized input. Empty means agreement. For the phases up to activate.
std::string catalogMismatch(const GenesisPlan &plan, const CoreObserved &core);

// A running exchange grows: a listing appends one market with its assets, and a CoreConfig or EngineConfig can raise the
// versions. So after the activation the plan's rows must be the first ones, unchanged; what follows them are listed
// markets with the next dense ids; the config version is at least the genesis one plus one per listed market; and the
// behaviour and the wire ceiling are at least the genesis ones. Empty = holds.
std::string coreGrowthIssue(const GenesisPlan &plan, const CoreObserved &core);

// The same for every ME member that was read: its config hash is that of the plan's rows and the first of the core's
// listed ones, at a config version that fits. A listed market the ME does not hold yet is one the core still reports as
// BOOK_PENDING. Empty = holds.
std::string matchGrowthIssue(const GenesisPlan &plan, const Observed &observed);

// What was changed after the genesis ("markets were added after the genesis: 3 X2-USD"). Empty = the core holds exactly
// the genesis record. For the verbs that judge or finish only a genesis.
std::string changedAfterGenesis(const GenesisPlan &plan, const CoreObserved &core);

// The activation record is of this genesis, and both clusters hold it.
bool activatedGenesis(const GenesisPlan &plan, const Observed &observed);

// The exchange was opened, so its risk rows and limits may be newer than the plan's. The core lists no market before
// the first OPEN, so a listed market proves it while the gate is suspended.
bool openedBefore(const GenesisPlan &plan, const CoreObserved &core);

// The markets after the plan's as a JSON array: [{"marketId":3,"symbol":"X2-USD","state":"pending"}]. pending: the core
// waits for the ME's book; open: orders pass the market's own gate; closed: any other reason holds it.
std::string listedMarketsJson(const GenesisPlan &plan, const CoreObserved &core);

// The precondition of a verb. Empty = may run. Otherwise the refusal line (it starts with NOT_EMPTY_REFUSAL or
// NOT_A_PREFIX_REFUSAL) and the recovery line.
struct Refusal
{
    std::string line;
    std::string recovery;
    bool refused() const { return !line.empty(); }
};

// `prefixCheck` / `emptinessCheck` false only in a seamed test build (the negative controls).
Refusal admit(Phase phase, const Assessment &assessment, bool emptinessCheck = true, bool prefixCheck = true);

// One member's build as its node endpoint reports it (cluster-kit NodeEndpoint: the /health body ends with
// "version=<v> build=<sha>"). `problem` is set when the member could not be read (no answer, no 200, no build token).
struct MemberBuild
{
    std::string cluster;      // "core" or "ME"
    std::int32_t memberId = -1;
    std::string endpoint;     // host:port of the member's node endpoint
    std::string build;        // the build= token, "unknown" when the member's jar carries no Build-Sha
    std::string problem;
    std::string health{};         // capability tokens, read from /health
    std::string meConfigHash{};   // unsigned decimal from the ME's /metrics for a catalog plan
    std::string metrics{};        // the ME's /metrics body, read with meConfigHash
};

// The two services without which the core keeps its order entry closed (NO_MATCHING), as every core member's session
// table shows them.
struct Services
{
    bool forwarder = false;
    bool bridge = false;
    std::string problem; // a member that could not be read: neither service counts as registered
    bool both() const { return forwarder && bridge && problem.empty(); }
};

// What is missing: "FORWARDER", "BRIDGE", "FORWARDER and BRIDGE"; empty when both are registered.
std::string missingServices(const Services &services);

// The value of the build= token of a node endpoint body; empty when the body has none.
std::string buildToken(const std::string &body);

// A genesis is run by members of a single build: within each cluster every listed member answered and names the same
// known build (not "unknown"). Empty = holds. Otherwise the reason, naming every member and its build or problem.
std::string buildRefusal(const std::vector<MemberBuild> &members);

// The global gate as status prints it: "OPEN (reasons 0x0)", "SUSPENDED (reasons 0x20)".
std::string gateText(const CoreObserved &core);
// The same with the reasons by name, for a refusal: "SUSPENDED (reasons 0x24: BRIDGE_HALT, GENESIS)".
std::string gateNamed(const CoreObserved &core);
// The gate a HELD_FOR_GO_LIVE genesis leaves: SUSPENDED with the GENESIS reason (0x20). NO_MATCHING beside it is no other
// state: it comes and goes with the forwarder and the bridge.
bool heldGate(const CoreObserved &core);
// The core closed the gate, or keeps it closed, because a forwarder or a bridge is missing.
bool noMatching(const CoreObserved &core);
// The gate was opened: OPEN, or closed by the core for NO_MATCHING alone (it opens again without a command).
bool openedGate(const CoreObserved &core);
// The gate rule of the plan's mode once core_genesis is done: opened (openedGate); with HELD_FOR_GO_LIVE also held. A
// verb that needs both services asks noMatching beside it. Empty = holds,
// otherwise the reason.
std::string gateRule(const GenesisPlan &plan, const CoreObserved &core);

// The activation record's gate mode against the input's: empty = the same (or no record); otherwise the reason. A
// genesis is judged with the mode it ran with, so a recomposed input can never re-judge a held genesis as an open one.
std::string activationModeRule(const GenesisPlan &plan, const ActivationSeen &activation);

// "version 1 orderRequestTtlMs 60000 ... maxOpenOrders 20000": every value of a limits record, in the core's order.
std::string limitsText(const Limits &limits);

// Every field in which the core's record is not the planned one, with both values (empty = equal).
std::string limitsDifference(const Limits &recorded, const Limits &planned);

// May a genesis of the plan go on over the core's record? Empty for the planned one, and for a later version that only
// raises bounds, which is all the core takes before the first opening, while its open orders still fit the plan's ME
// (openOrdersRule); otherwise the reason.
std::string limitsRule(const Limits &recorded, const GenesisPlan &plan);

// The check of verify_funded on the observed state (empty = passes).
std::string fundedCheck(const GenesisPlan &plan, const Observed &observed);

// Expected balances of the funding table: (user, asset) -> total.
std::map<std::pair<std::int64_t, std::int32_t>, std::int64_t> expectedBalances(const GenesisPlan &plan);

}}}

#endif
