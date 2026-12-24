#include "genesis/GenesisState.h"

#include "cluster_tools/domain/CoreNames.h"

#include <algorithm>
#include <cstdio>

#include "common/Sha256.h"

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

std::string gateReasonNames(std::uint32_t reasons)
{
    // the pinned money schema may not know NO_MATCHING yet
    std::string names = domain::core_names::gateReasons(reasons);
    const std::string unknown = domain::core_names::unknownCode(13);
    if (const std::size_t at = names.find(unknown); std::string::npos != at)
    {
        names.replace(at, unknown.size(), "NO_MATCHING");
    }
    return names;
}

std::string gateNamed(const CoreObserved &c)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%x", c.gateReasons);
    return domain::core_names::gateState(c.gateState) + " (reasons 0x" + buf + ": " + gateReasonNames(c.gateReasons) + ")";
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
    if (core.maxWireVersion != CORE_MAX_WIRE_VERSION)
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
    if (0 != c.limitsVersion) facts.push_back("the core records limits version " + str(c.limitsVersion));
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

PhaseLine meLine(const GenesisPlan &plan, const Observed &o)
{
    PhaseLine l{ Phase::ME_GENESIS, PhaseStatus::NOT_STARTED, "ME epoch 0" };
    if (o.meEpoch == plan.genesisId)
    {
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
    if (c.configVersion != CORE_GENESIS_CONFIG_VERSION || c.behaviorVersion != CORE_BEHAVIOR)
    {
        // a genesis records exactly one CoreConfig; anything else is a later config or another tool's
        l.status = PhaseStatus::FOREIGN;
        l.detail = "the core records CoreConfig " + str(c.configVersion) + " at behaviour " + str(c.behaviorVersion) +
            ", the genesis record is CoreConfig " + str(CORE_GENESIS_CONFIG_VERSION) + " at behaviour " +
            str(CORE_BEHAVIOR);
        return l;
    }
    if (const std::string why = catalogMismatch(plan, c); !why.empty())
    {
        return { Phase::CORE_GENESIS, PhaseStatus::FOREIGN, why };
    }
    // A held catalog may open only after its activation was recorded.
    const bool awaitingActivation = GateMode::HELD_FOR_GO_LIVE == plan.gate && !activated;
    if (activated || (!awaitingActivation && openedGate(c)))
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
    // A held catalog must still have exactly the planned risk rows and limits when it goes live.
    const bool allowNewer = activated && openedGate(c);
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
    const Limits &want = plan.limits;
    const bool limitsTouched = 0 != c.limitsVersion;
    const bool limitsEqual = allowNewer ? (c.limitsVersion >= want.configVersion) :
        (c.limitsVersion == want.configVersion && c.requestTtlMs == want.requestTtlMs &&
            c.requestPerUserCap == want.requestPerUserCap && c.orderEventRingCapacity == want.orderEventRingCapacity);
    const std::string limitsText = "limits version " + str(c.limitsVersion) + " requestPerUserCap " +
        str(c.requestPerUserCap) + " (plan " + str(want.configVersion) + ", " + str(want.requestPerUserCap) + ")";
    if (0 == touched && !limitsTouched)
    {
        l.detail = "no risk row and no limits record; " + limitsText;
        return l;
    }
    if (matching == plan.risk.size() && limitsEqual)
    {
        if (!allowNewer && c.riskDigest != catalogRiskDigest(plan))
        {
            l.status = PhaseStatus::FOREIGN;
            l.detail = "the full replicated risk table differs from the plan (riskSha256)";
            return l;
        }
        l.status = PhaseStatus::DONE;
        l.detail = str(static_cast<std::int64_t>(matching)) + " risk row(s); " + limitsText;
        return l;
    }
    l.status = PhaseStatus::PARTIAL;
    l.detail = str(static_cast<std::int64_t>(matching)) + " of " + str(static_cast<std::int64_t>(plan.risk.size())) +
        " risk row(s) as planned" + (firstMismatch.empty() ? "" : " (" + firstMismatch + ")") + "; " + limitsText;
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
        // risk and limits records must be complete before an empty balance snapshot can count.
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
    const PhaseLine risk = riskLine(plan, o, false);
    if (PhaseStatus::DONE != risk.status) return "the risk rows or limits differ from the plan: " + risk.detail;
    const PhaseLine fund = fundLine(plan, o, false);
    if (PhaseStatus::DONE != fund.status) return "the balances are not the funding table: " + fund.detail;
    return {};
}

Assessment assess(const GenesisPlan &plan, const Observed &o)
{
    Assessment a;
    const CoreObserved &c = o.core;
    const bool activated = c.configVersion == CORE_GENESIS_CONFIG_VERSION && c.behaviorVersion == CORE_BEHAVIOR &&
        c.genesisId == plan.genesisId && o.activation.present && o.activation.genesisId == plan.genesisId &&
        o.meEpoch == plan.genesisId;

    a.lines.push_back(meLine(plan, o));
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
