#include "genesis/GenesisState.h"

#include "cluster_tools/domain/CoreNames.h"

#include <algorithm>
#include <cstdio>
#include <set>

#include "common/Sha256.h"
#include "genesis/AddMarket.h"
#include "genesis/GenesisSeams.h"
#include "genesis/MemberHealth.h"

namespace cluster_tools { namespace app { namespace genesis {

std::string catalogRiskDigest(const GenesisPlan &plan)
{
    // Core ConfigStatus.riskDigest: ASCII decimal. The parser has already sorted the rows.
    std::string text = "core-risk-v1|genesisId=" + std::to_string(plan.genesisId) +
        "|markets=" + std::to_string(plan.risk.size());
    for (const auto &r : plan.risk)
    {
        text += "|" + std::to_string(r.marketId) + "," + std::to_string(plan.riskConfigVersion) +
            "," + std::to_string(r.minQuantity) + "," + std::to_string(r.maxQuantity) +
            "," + std::to_string(r.minNotional) + "," + std::to_string(r.maxNotional) +
            "," + std::to_string(r.priceCollarBps) + "," + std::to_string(r.maxOrdersPerSec) +
            "," + std::to_string(r.maxOrdersPerMin) + "," + std::to_string(r.maxOpenOrders) +
            "," + std::to_string(r.maxPositionPerMarket) + "," + std::to_string(r.marketBuySlippageBps);
    }
    return common::Sha256::hex(reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
}

const char *phaseName(Phase phase) noexcept
{
    switch (phase)
    {
        case Phase::ME_GENESIS: return "me_genesis";
        case Phase::ARM_MONEY_JOURNAL: return "arm_money_journal";
        case Phase::CORE_GENESIS: return "core_genesis";
        case Phase::CONFIGURE_RISK: return "configure_risk";
        case Phase::FUND: return "fund";
        case Phase::VERIFY_FUNDED: return "verify_funded";
        case Phase::ACTIVATE: return "activate";
    }
    return "?";
}

std::optional<Phase> phaseByName(const std::string &name)
{
    for (Phase p : ALL_PHASES)
    {
        if (name == phaseName(p))
        {
            return p;
        }
    }
    return std::nullopt;
}

const char *statusName(PhaseStatus status) noexcept
{
    switch (status)
    {
        case PhaseStatus::NOT_STARTED: return "NOT_STARTED";
        case PhaseStatus::PARTIAL: return "PARTIAL";
        case PhaseStatus::DONE: return "DONE";
        case PhaseStatus::FOREIGN: return "FOREIGN";
        case PhaseStatus::CHECK_PASSES: return "CHECK_PASSES";
        case PhaseStatus::CHECK_FAILS: return "CHECK_FAILS";
    }
    return "?";
}

const char *overallName(Overall overall) noexcept
{
    switch (overall)
    {
        case Overall::EMPTY: return "EMPTY";
        case Overall::PREFIX: return "PREFIX";
        case Overall::COMPLETE: return "COMPLETE";
        case Overall::NOT_A_PREFIX: return "NOT_A_PREFIX";
    }
    return "?";
}

std::string gateText(const CoreObserved &c)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%x", c.gateReasons);
    return domain::core_names::gateState(c.gateState) + " (reasons 0x" + buf + ")";
}

std::string gateNamed(const CoreObserved &c)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%x", c.gateReasons);
    return domain::core_names::gateState(c.gateState) + " (reasons 0x" + buf + ": " + domain::core_names::gateReasons(c.gateReasons) + ")";
}

std::string activationModeRule(const GenesisPlan &plan, const ActivationSeen &activation)
{
    if (!activation.present || activation.genesisId != plan.genesisId)
    {
        return {};
    }
    const std::string ran = activation.gateMode.empty() ? std::string("OPEN_AT_GENESIS") : activation.gateMode;
    if (ran == gateModeName(plan.gate))
    {
        return {};
    }
    return "the activation record of genesis " + std::to_string(plan.genesisId) + " names gate mode " + ran +
        ", the input names " + gateModeName(plan.gate) + ": judge the genesis with the input it ran with";
}

std::string catalogMismatch(const GenesisPlan &plan, const CoreObserved &core)
{
    if (coreGrowthIssue(plan, core).empty())
    {
        return changedAfterGenesis(plan, core);
    }
    if (core.maxWireVersion != plan.versions.coreMaxWire)
    {
        return "the recorded CoreConfig wire ceiling differs from the plan";
    }
    if (core.marketDefs != plan.markets)
    {
        return "the recorded CoreConfig market definitions differ from the plan";
    }
    if (core.assets != plan.assets)
    {
        return "the recorded CoreConfig assets differ from the plan";
    }
    return {};
}

namespace {

template <typename Row>
bool startsWith(const std::vector<Row> &rows, const std::vector<Row> &first)
{
    return seams::disabled(seams::Rule::GENESIS_ROWS) ? rows.size() >= first.size() :
        rows.size() >= first.size() && std::equal(first.begin(), first.end(), rows.begin());
}

std::string marketName(const CoreMarket &m)
{
    return std::to_string(m.marketId) + " " + m.symbol;
}

// "3 X2-USD, 4 X3-USD": `count` rows from the first one after the plan's
std::string listedNames(const GenesisPlan &plan, const CoreObserved &core, std::size_t count)
{
    std::string names;
    for (std::size_t i = 0; i < count; ++i)
    {
        names += (names.empty() ? "" : ", ") + marketName(core.marketDefs[plan.markets.size() + i]);
    }
    return names;
}

}

std::string coreGrowthIssue(const GenesisPlan &plan, const CoreObserved &core)
{
    if (core.behaviorVersion < plan.versions.coreBehavior)
    {
        return "the core records behaviour " + std::to_string(core.behaviorVersion) + ", below the genesis one, " +
            std::to_string(plan.versions.coreBehavior);
    }
    if (core.maxWireVersion < plan.versions.coreMaxWire)
    {
        return "the recorded CoreConfig wire ceiling " + std::to_string(core.maxWireVersion) +
            " is below the genesis one, " + std::to_string(plan.versions.coreMaxWire);
    }
    if (!startsWith(core.marketDefs, plan.markets))
    {
        return "the recorded CoreConfig market definitions differ from the plan: its markets are not the first ones, "
               "unchanged";
    }
    if (!startsWith(core.assets, plan.assets))
    {
        return "the recorded CoreConfig assets differ from the plan: its assets are not the first ones, unchanged";
    }
    std::set<std::int32_t> traded;
    for (std::size_t i = plan.markets.size(); i < core.marketDefs.size(); ++i)
    {
        const CoreMarket &m = core.marketDefs[i];
        if (m.marketId != static_cast<std::int32_t>(i) + 1)
        {
            return "listed market " + marketName(m) + " does not have the next market id, " + std::to_string(i + 1);
        }
        traded.insert({ m.baseAssetId, m.quoteAssetId });
    }
    for (std::size_t i = plan.assets.size(); i < core.assets.size(); ++i)
    {
        const CoreAsset &a = core.assets[i];
        if (a.assetId != static_cast<std::int32_t>(i))
        {
            return "new asset " + std::to_string(a.assetId) + " " + a.code + " does not have the next asset id, " +
                std::to_string(i);
        }
        if (0 == traded.count(a.assetId))
        {
            return "new asset " + std::to_string(a.assetId) + " " + a.code + " belongs to no listed market";
        }
    }
    const std::size_t listed = core.marketDefs.size() - plan.markets.size();
    if (core.configVersion < CORE_GENESIS_CONFIG_VERSION + listed)
    {
        return "the core records config version " + std::to_string(core.configVersion) + ", below " +
            std::to_string(CORE_GENESIS_CONFIG_VERSION + listed) + ": the genesis one and one for each of " +
            std::to_string(listed) + " listed market(s)";
    }
    return {};
}

std::string changedAfterGenesis(const GenesisPlan &plan, const CoreObserved &core)
{
    if (core.marketDefs.size() > plan.markets.size())
    {
        return "markets were added after the genesis: " +
            listedNames(plan, core, core.marketDefs.size() - plan.markets.size());
    }
    if (core.configVersion != CORE_GENESIS_CONFIG_VERSION || core.behaviorVersion != plan.versions.coreBehavior ||
        core.maxWireVersion != plan.versions.coreMaxWire)
    {
        return "the core's config was raised after the genesis: CoreConfig " + std::to_string(core.configVersion) +
            " at behaviour " + std::to_string(core.behaviorVersion) + ", wire ceiling " +
            std::to_string(core.maxWireVersion);
    }
    return {};
}

std::string matchGrowthIssue(const GenesisPlan &plan, const Observed &o)
{
    const std::vector<CoreMarket> &rows = o.core.marketDefs;
    if (rows.size() < plan.markets.size())
    {
        return {}; // coreGrowthIssue names it
    }
    const std::size_t listed = rows.size() - plan.markets.size();
    // hashes[n]: the genesis rows and the core's first n listed ones
    std::vector<std::string> hashes;
    domain::EngineConfig config = plan.me;
    hashes.push_back(engineConfigHash(config, plan.versions.meImpl));
    for (std::size_t i = plan.markets.size(); i < rows.size(); ++i)
    {
        config.markets.push_back({ rows[i].marketId, rows[i].symbol, rows[i].minPrice, rows[i].maxPrice, rows[i].tickSize });
        hashes.push_back(engineConfigHash(config, plan.versions.meImpl));
    }
    const std::int64_t genesis = plan.me.configVersion;
    bool allRead = !o.match.empty();
    std::size_t mostHeld = 0;
    for (const MatchObserved &m : o.match)
    {
        if (!m.problem.empty())
        {
            allRead = false;
            continue;
        }
        const std::string who = "ME member " + std::to_string(m.memberId);
        const auto at = std::find(hashes.begin(), hashes.end(), m.configHash);
        if (hashes.end() != at)
        {
            const std::size_t held = static_cast<std::size_t>(at - hashes.begin());
            mostHeld = std::max(mostHeld, held);
            if (m.configVersion < genesis + static_cast<std::int64_t>(held))
            {
                return who + " records config version " + std::to_string(m.configVersion) + ", below " +
                    std::to_string(genesis + static_cast<std::int64_t>(held)) + ": the genesis one and one for each of " +
                    std::to_string(held) + " listed market(s)";
            }
            continue;
        }
        // The hash says that a row differs, not which one: the version says how many rows can have come after the genesis.
        const std::int64_t raised = m.configVersion - genesis;
        if (raised <= 0)
        {
            return who + " does not hold the genesis rows (config version " + std::to_string(m.configVersion) +
                ", config hash " + m.configHash + ")";
        }
        const std::string unknown = "market " + std::to_string(rows.size() + 1) + ", which the core does not have";
        const std::size_t both = std::min(listed, static_cast<std::size_t>(raised));
        std::string why = 0 == both ? " holds " + unknown :
            " and the core hold different values for market " + listedNames(plan, o.core, both);
        if (0 != both && raised > static_cast<std::int64_t>(listed))
        {
            why += ", or the ME holds " + unknown;
        }
        return who + why + ", or its genesis rows changed (config version " + std::to_string(m.configVersion) +
            ", config hash " + m.configHash + ")";
    }
    for (std::size_t i = mostHeld; allRead && i < listed; ++i)
    {
        const CoreMarket &row = rows[plan.markets.size() + i];
        for (const MarketReport &m : o.core.markets)
        {
            if (m.marketId == row.marketId && 0 == (m.gateReasons & GATE_REASON_BOOK_PENDING_BIT))
            {
                return "the core has the book of market " + marketName(row) + " and no ME member holds the market";
            }
        }
    }
    return {};
}

bool activatedGenesis(const GenesisPlan &plan, const Observed &o)
{
    return o.core.configVersion >= CORE_GENESIS_CONFIG_VERSION && o.core.behaviorVersion >= plan.versions.coreBehavior &&
        o.core.genesisId == plan.genesisId && o.activation.present && o.activation.genesisId == plan.genesisId &&
        o.meEpoch == plan.genesisId;
}

bool openedBefore(const GenesisPlan &plan, const CoreObserved &core)
{
    return openedGate(core) || core.marketDefs.size() > plan.markets.size();
}

std::string listedMarketsJson(const GenesisPlan &plan, const CoreObserved &core)
{
    std::string out = "[";
    if (startsWith(core.marketDefs, plan.markets))
    {
        for (std::size_t i = plan.markets.size(); i < core.marketDefs.size(); ++i)
        {
            const CoreMarket &row = core.marketDefs[i];
            const char *state = "closed";
            for (const MarketReport &m : core.markets)
            {
                if (m.marketId == row.marketId)
                {
                    state = 0 != (m.gateReasons & GATE_REASON_BOOK_PENDING_BIT) ? "pending" :
                        GATE_OPEN == m.gateState && 0 == m.gateReasons && 0 == m.haltedBy ? "open" : "closed";
                }
            }
            out += std::string(1 == out.size() ? "" : ",") + "{\"marketId\":" + std::to_string(row.marketId) +
                ",\"symbol\":" + jsonText(row.symbol) + ",\"state\":\"" + state + "\"}";
        }
    }
    return out + "]";
}

bool heldGate(const CoreObserved &c)
{
    return GATE_SUSPENDED == c.gateState && GATE_REASON_GENESIS_BIT == (c.gateReasons & ~GATE_REASON_NO_MATCHING_BIT);
}

bool noMatching(const CoreObserved &c)
{
    return 0 != (c.gateReasons & GATE_REASON_NO_MATCHING_BIT);
}

bool openedGate(const CoreObserved &c)
{
    return GATE_OPEN == c.gateState || (GATE_SUSPENDED == c.gateState && GATE_REASON_NO_MATCHING_BIT == c.gateReasons);
}

std::string missingServices(const Services &s)
{
    if (s.both()) return {};
    if (!s.problem.empty() || (!s.forwarder && !s.bridge)) return "FORWARDER and BRIDGE";
    return s.forwarder ? "BRIDGE" : "FORWARDER";
}

std::string gateRule(const GenesisPlan &plan, const CoreObserved &c)
{
    if (openedGate(c))
    {
        return {};
    }
    if (GateMode::HELD_FOR_GO_LIVE == plan.gate)
    {
        return heldGate(c) ? std::string() :
            "the global gate is " + gateNamed(c) + ", a held genesis expects SUSPENDED/GENESIS (0x20) or OPEN";
    }
    return "the global gate is " + gateNamed(c);
}

std::map<std::pair<std::int64_t, std::int32_t>, std::int64_t> expectedBalances(const GenesisPlan &plan)
{
    std::map<std::pair<std::int64_t, std::int32_t>, std::int64_t> want;
    for (const Funding &d : plan.funding)
    {
        want[{ d.userId, d.assetId }] += d.amount;
    }
    return want;
}

namespace {

std::string str(std::int64_t v)
{
    return std::to_string(v);
}

bool genesisGate(const CoreObserved &c)
{
    return GATE_SUSPENDED == c.gateState && 0 != (c.gateReasons & GATE_REASON_GENESIS_BIT);
}

const MarketReport *reportOf(const CoreObserved &c, std::int32_t marketId)
{
    for (const MarketReport &m : c.markets)
    {
        if (m.marketId == marketId)
        {
            return &m;
        }
    }
    return nullptr;
}

std::vector<std::string> emptinessFacts(const Observed &o)
{
    const CoreObserved &c = o.core;
    std::vector<std::string> facts;
    if (0 != o.meEpoch) facts.push_back("the ME holds genesis " + str(o.meEpoch));
    if (c.journalEnabled) facts.push_back("the money journal is armed");
    if (0 != c.configVersion) facts.push_back("the core records config version " + str(c.configVersion));
    if (0 != c.genesisId) facts.push_back("the core records genesisId " + str(c.genesisId));
    if (!genesisGate(c)) facts.push_back("the global gate is " + gateNamed(c) + ", not SUSPENDED/GENESIS");
    if (0 != c.limits.configVersion) facts.push_back("the core records limits version " + str(c.limits.configVersion));
    for (const MarketReport &m : c.markets)
    {
        if (0 != m.riskConfigVersion)
        {
            facts.push_back("market " + str(m.marketId) + " has risk version " + str(m.riskConfigVersion));
        }
    }
    if (!c.balances.empty()) facts.push_back(str(static_cast<std::int64_t>(c.balances.size())) + " balance line(s)");
    if (0 != c.holds) facts.push_back(str(static_cast<std::int64_t>(c.holds)) + " hold(s)");
    if (0 != c.orders) facts.push_back(str(static_cast<std::int64_t>(c.orders)) + " order(s)");
    if (0 != c.lastAppliedTradeId) facts.push_back("last applied trade " + str(c.lastAppliedTradeId));
    if (0 != c.feedMeEpoch) facts.push_back("the core feed is bound to ME epoch " + str(c.feedMeEpoch));
    if (0 != c.lastAppliedJournalSeq) facts.push_back("the core applied ME journal record " + str(c.lastAppliedJournalSeq));
    if (c.feedHalted) facts.push_back("the core feed is halted (reason " + str(c.haltReason) + " " + domain::core_names::feedHaltReason(c.haltReason) + ")");
    return facts;
}

// Facts that no genesis prefix can hold (trading, a halt, another genesis): any of them makes a not-activated
// state NOT_A_PREFIX.
std::string foreignFact(const GenesisPlan &plan, const Observed &o)
{
    const CoreObserved &c = o.core;
    if (0 != c.lastAppliedTradeId) return "the core applied trade " + str(c.lastAppliedTradeId) + " during a genesis";
    if (0 != c.orders) return "the core holds " + str(static_cast<std::int64_t>(c.orders)) + " order(s) during a genesis";
    if (c.feedHalted) return "the core feed is halted (reason " + str(c.haltReason) + " " + domain::core_names::feedHaltReason(c.haltReason) + ")";
    if (0 != c.feedMeEpoch && plan.genesisId != c.feedMeEpoch)
        return "the core feed is bound to ME epoch " + str(c.feedMeEpoch) + ", the plan names " + str(plan.genesisId);
    if (c.lastAppliedJournalSeq > 1)
        return "the core applied ME journal record " + str(c.lastAppliedJournalSeq) + " (a genesis has only record 1)";
    return {};
}

PhaseLine meLine(const GenesisPlan &plan, const Observed &o, bool activated)
{
    PhaseLine l{ Phase::ME_GENESIS, PhaseStatus::NOT_STARTED, "ME epoch 0" };
    if (o.meEpoch == plan.genesisId)
    {
        if (const std::string why = activated ? matchGrowthIssue(plan, o) : std::string(); !why.empty())
        {
            return { Phase::ME_GENESIS, PhaseStatus::FOREIGN, why };
        }
        l.status = PhaseStatus::DONE;
        l.detail = "ME epoch " + str(o.meEpoch);
    }
    else if (0 != o.meEpoch)
    {
        l.status = PhaseStatus::FOREIGN;
        l.detail = "the ME holds genesis " + str(o.meEpoch) + ", the plan names " + str(plan.genesisId);
    }
    return l;
}

PhaseLine armLine(const Observed &o)
{
    return o.core.journalEnabled ? PhaseLine{ Phase::ARM_MONEY_JOURNAL, PhaseStatus::DONE, "journalEnabled" } :
        PhaseLine{ Phase::ARM_MONEY_JOURNAL, PhaseStatus::NOT_STARTED, "journal not armed" };
}

PhaseLine coreLine(const GenesisPlan &plan, const Observed &o, bool activated)
{
    const CoreObserved &c = o.core;
    PhaseLine l{ Phase::CORE_GENESIS, PhaseStatus::NOT_STARTED, "" };
    if (0 == c.configVersion)
    {
        if (genesisGate(c))
        {
            l.detail = "no CoreConfig recorded, gate SUSPENDED/GENESIS";
        }
        else
        {
            l.status = PhaseStatus::FOREIGN;
            l.detail = "no CoreConfig recorded but the global gate is " + gateText(c);
        }
        return l;
    }
    if (c.genesisId != plan.genesisId)
    {
        l.status = PhaseStatus::FOREIGN;
        l.detail = "the core records genesisId " + str(c.genesisId) + ", the plan names " + str(plan.genesisId);
        return l;
    }
    if (activated)
    {
        if (const std::string why = coreGrowthIssue(plan, c); !why.empty())
        {
            return { Phase::CORE_GENESIS, PhaseStatus::FOREIGN, why };
        }
        // Before the opening the core holds the planned limits or a raise of them; once open an operator may set others.
        const bool laterLimits = openedBefore(plan, c) && c.limits.configVersion > plan.limits.configVersion;
        if (const std::string limits = limitsRule(c.limits, plan); !laterLimits && !limits.empty())
        {
            return { Phase::CORE_GENESIS, PhaseStatus::FOREIGN, limits };
        }
        return { Phase::CORE_GENESIS, PhaseStatus::DONE, "CoreConfig " + str(c.configVersion) + ", gate " + gateText(c) };
    }
    if (c.marketDefs.size() > plan.markets.size() && coreGrowthIssue(plan, c).empty())
    {
        return { Phase::CORE_GENESIS, PhaseStatus::FOREIGN, changedAfterGenesis(plan, c) };
    }
    if (c.configVersion != CORE_GENESIS_CONFIG_VERSION || c.behaviorVersion != plan.versions.coreBehavior)
    {
        // a genesis records exactly one CoreConfig; anything else is a later config or another tool's
        l.status = PhaseStatus::FOREIGN;
        l.detail = "the core records CoreConfig " + str(c.configVersion) + " at behaviour " + str(c.behaviorVersion) +
            ", the genesis record is CoreConfig " + str(CORE_GENESIS_CONFIG_VERSION) + " at behaviour " +
            str(plan.versions.coreBehavior);
        return l;
    }
    if (const std::string why = catalogMismatch(plan, c); !why.empty())
    {
        return { Phase::CORE_GENESIS, PhaseStatus::FOREIGN, why };
    }
    const std::string limits = limitsRule(c.limits, plan);
    if (0 == c.limits.configVersion && !limits.empty())
    {
        l.status = PhaseStatus::PARTIAL;
        l.detail = "CoreConfig " + str(c.configVersion) + " recorded, the global gate is " + gateText(c) +
            ", no limits record";
        return l;
    }
    if (!limits.empty())
    {
        return { Phase::CORE_GENESIS, PhaseStatus::FOREIGN, limits };
    }
    // A held catalog may open only after its activation was recorded.
    if (GateMode::HELD_FOR_GO_LIVE != plan.gate && openedGate(c))
    {
        l.status = PhaseStatus::DONE;
        l.detail = "CoreConfig " + str(c.configVersion) + ", gate " + gateText(c);
        return l;
    }
    if (GateMode::HELD_FOR_GO_LIVE == plan.gate)
    {
        if (heldGate(c))
        {
            l.status = PhaseStatus::DONE;
            l.detail = "CoreConfig " + str(c.configVersion) + ", gate " + gateText(c) + " held for the go-live";
            return l;
        }
        l.status = PhaseStatus::FOREIGN;
        l.detail = "the global gate is " + gateNamed(c) + ", a held genesis expects SUSPENDED/GENESIS (0x20)";
        return l;
    }
    l.status = PhaseStatus::PARTIAL;
    l.detail = "CoreConfig " + str(c.configVersion) + " recorded, the global gate is " + gateText(c);
    return l;
}

PhaseLine riskLine(const GenesisPlan &plan, const Observed &o, bool activated)
{
    const CoreObserved &c = o.core;
    // A held catalog must still have exactly the planned risk rows when it goes live.
    const bool allowNewer = activated && openedBefore(plan, c);
    PhaseLine l{ Phase::CONFIGURE_RISK, PhaseStatus::NOT_STARTED, "" };
    std::size_t touched = 0;
    std::size_t matching = 0;
    std::string firstMismatch;
    for (const RiskRow &r : plan.risk)
    {
        const MarketReport *m = reportOf(c, r.marketId);
        const std::uint32_t version = nullptr == m ? 0 : m->riskConfigVersion;
        if (0 != version)
        {
            touched++;
        }
        const bool equal = nullptr != m && (allowNewer ? m->riskConfigVersion >= plan.riskConfigVersion :
            (m->riskConfigVersion == plan.riskConfigVersion && m->minQuantity == r.minQuantity &&
                m->maxQuantity == r.maxQuantity && m->minNotional == r.minNotional && m->maxNotional == r.maxNotional));
        if (equal)
        {
            matching++;
        }
        else if (firstMismatch.empty())
        {
            firstMismatch = "market " + str(r.marketId) + " risk version " + str(version) + " (plan " +
                str(plan.riskConfigVersion) + ")";
        }
    }
    if (0 == touched)
    {
        l.detail = "no risk row";
        return l;
    }
    if (matching == plan.risk.size())
    {
        if (!allowNewer && c.riskDigest != catalogRiskDigest(plan))
        {
            l.status = PhaseStatus::FOREIGN;
            l.detail = "the full replicated risk table differs from the plan (riskSha256)";
            return l;
        }
        l.status = PhaseStatus::DONE;
        l.detail = str(static_cast<std::int64_t>(matching)) + " risk row(s)";
        return l;
    }
    l.status = PhaseStatus::PARTIAL;
    l.detail = str(static_cast<std::int64_t>(matching)) + " of " + str(static_cast<std::int64_t>(plan.risk.size())) +
        " risk row(s) as planned" + (firstMismatch.empty() ? "" : " (" + firstMismatch + ")");
    return l;
}

PhaseLine fundLine(const GenesisPlan &plan, const Observed &o, bool activated)
{
    const CoreObserved &c = o.core;
    if (activated)
    {
        return { Phase::FUND, PhaseStatus::DONE, "activated: balances are not judged after the activation" };
    }
    const auto want = expectedBalances(plan);
    if (c.balances.empty() && 0 == c.holds)
    {
        // A catalog can deliberately start unfunded. No deposit marks this phase, so the replicated
        // risk rows must be complete before an empty balance snapshot can count.
        if (want.empty() && PhaseStatus::DONE == riskLine(plan, o, false).status)
        {
            return { Phase::FUND, PhaseStatus::DONE, "no deposits planned, no balances or holds" };
        }
        return { Phase::FUND, PhaseStatus::NOT_STARTED,
            "no balance (" + str(static_cast<std::int64_t>(plan.funding.size())) + " deposit(s) planned)" };
    }
    std::size_t matching = 0;
    std::string mismatch;
    for (const auto &[key, amount] : want)
    {
        const auto it = c.balances.find(key);
        if (c.balances.end() != it && it->second.first == amount && 0 == it->second.second)
        {
            matching++;
        }
        else if (mismatch.empty())
        {
            mismatch = "user " + str(key.first) + " asset " + str(key.second) + " holds " +
                (c.balances.end() == it ? std::string("nothing") :
                    str(it->second.first) + " available + " + str(it->second.second) + " locked") +
                ", the plan funds " + str(amount);
        }
    }
    std::size_t extra = 0;
    for (const auto &[key, value] : c.balances)
    {
        if (0 == want.count(key) && (0 != value.first || 0 != value.second))
        {
            extra++;
            if (mismatch.empty())
            {
                mismatch = "user " + str(key.first) + " asset " + str(key.second) + " is not in the funding table";
            }
        }
    }
    if (matching == want.size() && 0 == extra && 0 == c.holds)
    {
        return { Phase::FUND, PhaseStatus::DONE, str(static_cast<std::int64_t>(matching)) + " balance line(s) as planned" };
    }
    return { Phase::FUND, PhaseStatus::PARTIAL,
        str(static_cast<std::int64_t>(matching)) + " of " + str(static_cast<std::int64_t>(want.size())) +
            " balance line(s) as planned" + (mismatch.empty() ? "" : ": " + mismatch) +
            (0 == c.holds ? "" : "; " + str(static_cast<std::int64_t>(c.holds)) + " hold(s)") };
}

PhaseLine activateLine(const GenesisPlan &plan, const Observed &o, bool activated)
{
    const CoreObserved &c = o.core;
    const ActivationSeen &a = o.activation;
    if (activated)
    {
        return { Phase::ACTIVATE, PhaseStatus::DONE, "behaviour " + str(c.behaviorVersion) + ", activation record of genesis " + str(a.genesisId) };
    }
    if (a.present && a.genesisId == plan.genesisId)
    {
        return { Phase::ACTIVATE, PhaseStatus::FOREIGN, "an activation record of genesis " + str(a.genesisId) +
            " exists but the clusters do not hold its genesis record (core config " + str(c.configVersion) +
            " behaviour " + str(c.behaviorVersion) + ", ME epoch " + str(o.meEpoch) + ")" };
    }
    // an unreadable record or one of another genesis is a leftover: activate overwrites it (the record is written from
    // replicated state only), so it judges nothing
    return { Phase::ACTIVATE, PhaseStatus::NOT_STARTED, !a.problem.empty() ?
        "the activation record is unreadable (activate rewrites it): " + a.problem :
        a.present ? "the activation record names genesis " + str(a.genesisId) + " (activate rewrites it)" :
                    std::string("no activation record") };
}

std::size_t indexOf(Phase p)
{
    return static_cast<std::size_t>(p);
}

}

std::string limitsText(const Limits &l)
{
    return "version " + str(l.configVersion) + " orderRequestTtlMs " + str(l.orderRequestTtlMs) + " moneyRequestTtlMs " +
        str(l.moneyRequestTtlMs) + " orderEventRingCapacity " + str(l.orderEventRingCapacity) + " maxRememberedRequests " +
        str(l.maxRememberedRequests) + " maxUsers " + str(l.maxUsers) + " maxOpenOrders " + str(l.maxOpenOrders);
}

std::string limitsDifference(const Limits &recorded, const Limits &planned)
{
    std::string text;
    const auto compare = [&](const char *name, std::int64_t core, std::int64_t plan) {
        if (core != plan)
        {
            text += (text.empty() ? "" : ", ") + std::string(name) + " " + str(core) + " (plan " + str(plan) + ")";
        }
    };
    compare("version", recorded.configVersion, planned.configVersion);
    compare("orderRequestTtlMs", recorded.orderRequestTtlMs, planned.orderRequestTtlMs);
    compare("moneyRequestTtlMs", recorded.moneyRequestTtlMs, planned.moneyRequestTtlMs);
    compare("orderEventRingCapacity", recorded.orderEventRingCapacity, planned.orderEventRingCapacity);
    compare("maxRememberedRequests", recorded.maxRememberedRequests, planned.maxRememberedRequests);
    compare("maxUsers", recorded.maxUsers, planned.maxUsers);
    compare("maxOpenOrders", recorded.maxOpenOrders, planned.maxOpenOrders);
    return text;
}

std::string limitsRule(const Limits &recorded, const GenesisPlan &plan)
{
    const Limits &planned = plan.limits;
    const bool raised = recorded.configVersion > planned.configVersion &&
        recorded.orderRequestTtlMs == planned.orderRequestTtlMs && recorded.moneyRequestTtlMs == planned.moneyRequestTtlMs &&
        recorded.orderEventRingCapacity == planned.orderEventRingCapacity &&
        recorded.maxRememberedRequests >= planned.maxRememberedRequests && recorded.maxUsers >= planned.maxUsers &&
        recorded.maxOpenOrders >= planned.maxOpenOrders;
    if (!raised)
    {
        const std::string difference = limitsDifference(recorded, planned);
        return difference.empty() ? difference : "the core's limits record is not the planned one: " + difference;
    }
    const std::string why = openOrdersRule(recorded.maxOpenOrders, plan.me.commandLedgerCapacity);
    return why.empty() ? why : "the core's limits record: " + why + "; it cannot be lowered, start a new genesis";
}

std::string fundedCheck(const GenesisPlan &plan, const Observed &o)
{
    const CoreObserved &c = o.core;
    if (!c.journalEnabled) return "the money journal is not armed";
    if (const std::string why = catalogMismatch(plan, c); !why.empty()) return why;
    if (GateMode::HELD_FOR_GO_LIVE == plan.gate && !o.activation.present && !heldGate(c))
    {
        return "the catalog gate must stay SUSPENDED/GENESIS (0x20) until activation";
    }
    if (const std::string gate = gateRule(plan, c); !gate.empty()) return gate;
    if (0 != c.holds) return str(static_cast<std::int64_t>(c.holds)) + " hold(s)";
    if (0 != c.orders) return str(static_cast<std::int64_t>(c.orders)) + " order(s)";
    if (const std::string limits = limitsRule(c.limits, plan); !limits.empty())
        return limits;
    const PhaseLine risk = riskLine(plan, o, false);
    if (PhaseStatus::DONE != risk.status) return "the risk rows differ from the plan: " + risk.detail;
    const PhaseLine fund = fundLine(plan, o, false);
    if (PhaseStatus::DONE != fund.status) return "the balances are not the funding table: " + fund.detail;
    return {};
}

Assessment assess(const GenesisPlan &plan, const Observed &o)
{
    Assessment a;
    const bool activated = activatedGenesis(plan, o);

    a.lines.push_back(meLine(plan, o, activated));
    a.lines.push_back(armLine(o));
    a.lines.push_back(coreLine(plan, o, activated));
    a.lines.push_back(riskLine(plan, o, activated));
    a.lines.push_back(fundLine(plan, o, activated));
    if (activated)
    {
        a.lines.push_back({ Phase::VERIFY_FUNDED, PhaseStatus::DONE, "activated" });
    }
    else
    {
        const std::string why = fundedCheck(plan, o);
        a.lines.push_back(why.empty() ? PhaseLine{ Phase::VERIFY_FUNDED, PhaseStatus::CHECK_PASSES, "check passes now" } :
            PhaseLine{ Phase::VERIFY_FUNDED, PhaseStatus::CHECK_FAILS, why });
    }
    a.lines.push_back(activateLine(plan, o, activated));

    a.emptinessFacts = emptinessFacts(o);
    if (a.emptinessFacts.empty())
    {
        a.overall = Overall::EMPTY;
        a.next = Phase::ME_GENESIS;
        return a;
    }
    a.detail = a.emptinessFacts.front();

    if (activated)
    {
        for (Phase p : { Phase::ME_GENESIS, Phase::ARM_MONEY_JOURNAL, Phase::CORE_GENESIS, Phase::CONFIGURE_RISK })
        {
            if (PhaseStatus::DONE != a.lines[indexOf(p)].status)
            {
                a.overall = Overall::NOT_A_PREFIX;
                a.detail = std::string(phaseName(p)) + " is " + statusName(a.lines[indexOf(p)].status) +
                    " under an activation record: " + a.lines[indexOf(p)].detail;
                return a;
            }
        }
        a.overall = Overall::COMPLETE;
        a.lastComplete = Phase::ACTIVATE;
        return a;
    }

    if (const std::string foreign = foreignFact(plan, o); !foreign.empty())
    {
        a.overall = Overall::NOT_A_PREFIX;
        a.detail = foreign;
        return a;
    }

    // The leading DONE run over the state-changing phases, then nothing started after it.
    const Phase stateful[] = { Phase::ME_GENESIS, Phase::ARM_MONEY_JOURNAL, Phase::CORE_GENESIS, Phase::CONFIGURE_RISK,
        Phase::FUND };
    std::size_t k = 0;
    while (k < 5 && PhaseStatus::DONE == a.lines[indexOf(stateful[k])].status)
    {
        k++;
    }
    for (std::size_t i = k; i < 5; ++i)
    {
        const PhaseLine &l = a.lines[indexOf(stateful[i])];
        if (PhaseStatus::NOT_STARTED != l.status)
        {
            a.overall = Overall::NOT_A_PREFIX;
            a.detail = std::string(phaseName(l.phase)) + " is " + statusName(l.status) + ": " + l.detail;
            if (i > k)
            {
                a.detail += " (before it, " + std::string(phaseName(stateful[k])) + " is " +
                    statusName(a.lines[indexOf(stateful[k])].status) + ")";
            }
            return a;
        }
    }
    const PhaseLine &activate = a.lines[indexOf(Phase::ACTIVATE)];
    if (k < 5)
    {
        if (PhaseStatus::NOT_STARTED != activate.status)
        {
            a.overall = Overall::NOT_A_PREFIX;
            a.detail = std::string("activate is ") + statusName(activate.status) + " before " + phaseName(stateful[k]) +
                ": " + activate.detail;
            return a;
        }
        a.overall = Overall::PREFIX;
        if (k > 0)
        {
            a.lastComplete = stateful[k - 1];
        }
        a.next = stateful[k];
        return a;
    }
    // fund is complete
    a.lastComplete = Phase::FUND;
    if (PhaseStatus::NOT_STARTED == activate.status)
    {
        a.overall = Overall::PREFIX;
        a.next = Phase::VERIFY_FUNDED;
        return a;
    }
    a.overall = Overall::NOT_A_PREFIX;
    a.detail = std::string("activate is ") + statusName(activate.status) + ": " + activate.detail;
    return a;
}

std::string buildToken(const std::string &body)
{
    std::size_t at = 0;
    while (std::string::npos != (at = body.find("build=", at)))
    {
        if (0 == at || ' ' == body[at - 1] || '\n' == body[at - 1] || '\t' == body[at - 1])
        {
            const std::size_t from = at + 6;
            const std::size_t to = body.find_first_of(" \t\r\n", from);
            return body.substr(from, std::string::npos == to ? std::string::npos : to - from);
        }
        at += 6;
    }
    return {};
}

std::string buildRefusal(const std::vector<MemberBuild> &members)
{
    std::map<std::string, std::vector<const MemberBuild *>> byCluster;
    for (const MemberBuild &m : members)
    {
        byCluster[m.cluster].push_back(&m);
    }
    std::string why;
    for (const auto &[cluster, list] : byCluster)
    {
        std::string first;
        bool one = true;
        bool readable = true;
        for (const MemberBuild *m : list)
        {
            if (!m->problem.empty() || m->build.empty() || "unknown" == m->build)
            {
                readable = false;
            }
            else if (first.empty())
            {
                first = m->build;
            }
            else if (first != m->build)
            {
                one = false;
            }
        }
        if (readable && one)
        {
            continue;
        }
        std::string text = cluster + (readable ? " members run different builds:" : " members do not all name a build:");
        for (const MemberBuild *m : list)
        {
            text += " member " + str(m->memberId) + " (" + m->endpoint + ") ";
            text += !m->problem.empty() ? m->problem : m->build.empty() ? std::string("no build") : "build " + m->build;
            text += ";";
        }
        text.pop_back();
        why += (why.empty() ? "" : "; ") + text;
    }
    return why;
}

Refusal admit(Phase phase, const Assessment &a, bool emptinessCheck, bool prefixCheck)
{
    Refusal r;
    if (Phase::ME_GENESIS == phase)
    {
        if (emptinessCheck && Overall::EMPTY != a.overall)
        {
            r.line = NOT_EMPTY_REFUSAL;
            r.recovery = "what is there: " + a.detail + "; a genesis runs on an empty cluster only: wipe both clusters and "
                "redo (status lists the state)";
        }
        return r;
    }
    if (!prefixCheck)
    {
        return r;
    }
    const std::string name = phaseName(phase);
    const std::string wipe = "recovery: wipe both clusters and redo the genesis from me_genesis (nothing outside the "
        "clusters has seen it before the gate OPEN; after it, this is a new genesis)";
    switch (a.overall)
    {
        case Overall::NOT_A_PREFIX:
            r.line = std::string(NOT_A_PREFIX_REFUSAL) + ": " + a.detail;
            r.recovery = wipe;
            return r;
        case Overall::COMPLETE:
            r.line = std::string(NOT_A_PREFIX_REFUSAL) + ": the genesis is complete; " + name + " has nothing to do";
            r.recovery = "nothing to recover: verify reads the result";
            return r;
        case Overall::EMPTY:
            r.line = std::string(NOT_A_PREFIX_REFUSAL) + ": the cluster is empty; " + name + " needs me_genesis first";
            r.recovery = "recovery: run me_genesis";
            return r;
        case Overall::PREFIX:
            break;
    }
    const Phase next = *a.next;
    bool ok = next == phase;
    if (Phase::VERIFY_FUNDED == phase)
    {
        ok = Phase::VERIFY_FUNDED == next || Phase::ACTIVATE == next;
    }
    if (Phase::ACTIVATE == phase && Phase::VERIFY_FUNDED == next)
    {
        ok = PhaseStatus::CHECK_PASSES == a.lines[indexOf(Phase::VERIFY_FUNDED)].status;
        if (!ok)
        {
            r.line = std::string(NOT_A_PREFIX_REFUSAL) + ": activate needs verify_funded to pass: " +
                a.lines[indexOf(Phase::VERIFY_FUNDED)].detail;
            r.recovery = "recovery: run verify_funded and read its failure";
            return r;
        }
    }
    if (!ok)
    {
        const std::string done = a.lastComplete ? std::string("the last complete phase is ") + phaseName(*a.lastComplete) :
            std::string("no phase is complete");
        const bool ahead = indexOf(phase) < indexOf(next);
        r.line = std::string(NOT_A_PREFIX_REFUSAL) + ": " + name + (ahead ? " is already complete; " : " is not next; ") +
            done + ", the next phase is " + phaseName(next);
        r.recovery = std::string("recovery: run ") + phaseName(next);
    }
    return r;
}

}}}
