#include <algorithm>

#include "genesis/AddMarketRunner.h"
#include "genesis/GenesisSeams.h"

namespace cluster_tools { namespace app { namespace genesis {

namespace {

constexpr std::uint64_t CONNECTION = 1;

AddMarketReport ended(Outcome outcome, std::string detail)
{
    AddMarketReport r;
    r.outcome = outcome;
    r.detail = std::move(detail);
    return r;
}

struct Counters
{
    std::int32_t memberId = -1;
    std::optional<std::int64_t> stale;
    std::optional<std::int64_t> rejected;
};

std::vector<Counters> countersOf(const std::vector<MemberBuild> &members)
{
    std::vector<Counters> out;
    for (const MemberBuild &m : members)
    {
        out.push_back({ m.memberId, metricValue(m.metrics, "match_engine_config_stale_total"),
            metricValue(m.metrics, "match_engine_config_rejects_total") });
    }
    return out;
}

// Every member shows the counter one or more higher than before the command.
bool rose(const std::vector<Counters> &before, const std::vector<Counters> &now, std::optional<std::int64_t> Counters::*c)
{
    return !before.empty() && before.size() == now.size() &&
        std::equal(before.begin(), before.end(), now.begin(), [&](const Counters &a, const Counters &b) {
            return a.memberId == b.memberId && a.*c && b.*c && *(b.*c) > *(a.*c);
        });
}

}

// Reads the members until all have recorded the new behaviour, or until every ME member has counted a refusal.
AddMarketReport AddMarketRunner::awaitSwitch(const SwitchCommand &command, const std::vector<MemberBuild> &before)
{
    const std::vector<Counters> was = countersOf(before);
    const std::int64_t deadline = m_options.nowMs() + m_options.timeouts.replyMs;
    for (;;)
    {
        const std::vector<MemberBuild> members = command.match ? m_options.meMembers() : m_options.coreMembers();
        std::string waiting;
        for (const MemberBuild &m : members)
        {
            const VersionedMember v = versionedMember(m, command.match);
            if (!v.problem.empty() || v.recorded != command.to)
            {
                waiting += (waiting.empty() ? "" : "; ") + std::string("member ") + std::to_string(m.memberId) + ": " +
                    (!v.problem.empty() ? v.problem : "behaviour " + std::to_string(v.recorded));
            }
        }
        if (waiting.empty() && members.size() == before.size())
        {
            return ended(Outcome::ACCEPTED, "every member follows behaviour " + std::to_string(command.to));
        }
        if (command.match)
        {
            const std::vector<Counters> now = countersOf(members);
            if (rose(was, now, &Counters::rejected))
            {
                return ended(Outcome::REJECTED, "every ME member refused it: the reason is in its log");
            }
            if (rose(was, now, &Counters::stale))
            {
                return ended(Outcome::STALE, "the ME's config changed while this step ran: run it again");
            }
        }
        if (m_options.nowMs() >= deadline)
        {
            return ended(Outcome::NO_ANSWER, "not every member shows behaviour " + std::to_string(command.to) + " within " +
                std::to_string(m_options.timeouts.replyMs) + " ms (" + waiting + "): run the step again");
        }
        (command.match ? m_me : m_core)->pause(m_options.pollMs);
    }
}

AddMarketReport AddMarketRunner::switchBehaviour(const SwitchCommand &command)
{
    m_name = "switch-behaviour";
    const auto read = [&] { return command.match ? m_options.meMembers() : m_options.coreMembers(); };
    std::vector<MemberBuild> members;
    std::vector<VersionedMember> versions;
    const auto refusal = [&]() -> std::string {
        members = read();
        const std::string why = switchRefusal(command, members, versions);
        return why.empty() || seams::disabled(seams::Rule::SWITCH_MEMBERS) ? std::string() : why;
    };
    if (const std::string why = refusal(); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    const VersionedMember first = versions.front();
    const std::int64_t wire = command.maxWire.value_or(first.recordedWire);
    if (first.recorded == command.to)
    {
        return wire == first.recordedWire ?
            ended(Outcome::DUPLICATE, "every member follows this behaviour already: nothing was sent") :
            ended(Outcome::REFUSED, "every member follows this behaviour already, at wire ceiling " +
                std::to_string(first.recordedWire));
    }
    if (command.match && !seams::disabled(seams::Rule::SWITCH_FOLLOWED))
    {
        if (const std::string why = followRefusal(command.to, m_options.coreMembers()); !why.empty())
        {
            return ended(Outcome::REFUSED, why);
        }
    }
    CoreObserved core;
    std::string error;
    if (!readCore(core, error))
    {
        return ended(Outcome::FAILED, error);
    }
    if (!command.match)
    {
        if (core.behaviorVersion != first.recorded || core.maxWireVersion != first.recordedWire)
        {
            return ended(Outcome::REFUSED, "the core reports behaviour " + std::to_string(core.behaviorVersion) + " at wire " +
                std::to_string(core.maxWireVersion) + ", its members another: run the step again");
        }
        // Read again: an update that began meanwhile is not switched under.
        if (const std::string why = refusal(); !why.empty())
        {
            return ended(Outcome::REFUSED, why);
        }
        const std::int64_t correlationId = ++m_correlation;
        AddMarketReport r = commandCore(wire::coreConfig(correlationId, core.configVersion + 1,
            static_cast<std::uint32_t>(command.to), core.genesisId, static_cast<std::uint16_t>(wire), core.marketDefs,
            core.assets, m_coreWire.forConnection(CONNECTION)), correlationId, wire::T_CORE_CONFIG, "CoreConfig");
        if (Outcome::ACCEPTED == r.outcome || Outcome::DUPLICATE == r.outcome)
        {
            const auto version = r.configVersion;
            r = awaitSwitch(command, members);
            r.configVersion = version;
        }
        return r;
    }

    // The ME names no session's config, so it is put together from what its members report; the hash proves it.
    const std::vector<domain::MarketDef> catalog = matchRows(core.marketDefs);
    std::vector<MatchMember> match;
    for (const MemberBuild &m : members)
    {
        match.push_back(matchMember(m));
        if (!match.back().problem.empty())
        {
            return ended(Outcome::REFUSED, "ME member " + std::to_string(m.memberId) + ": " + match.back().problem);
        }
    }
    if (const std::string why = matchConfigRefusal(match); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    const auto held = recordedRows(match.front(), catalog);
    if (!held)
    {
        return ended(Outcome::REFUSED, "the ME has recorded other markets than the core (config hash " +
            match.front().configHash + ")");
    }
    const auto capacity = metricValue(members.front().metrics, "match_command_ledger_capacity");
    if (!capacity || *capacity < 1)
    {
        return ended(Outcome::REFUSED, "ME member " + std::to_string(match.front().memberId) +
            ": /metrics has no match_command_ledger_capacity");
    }
    if (auto end = meIsOf(core.genesisId))
    {
        return *end;
    }
    domain::EngineConfig config = match.front().created;
    config.configVersion = static_cast<std::int64_t>(match.front().configVersion) + 1;
    config.behaviorVersion = command.to;
    config.commandLedgerCapacity = *capacity;
    config.genesisId = core.genesisId;
    config.maxWireVersion = wire;
    config.markets.assign(catalog.begin(), catalog.begin() + static_cast<std::ptrdiff_t>(*held));
    const wire::Bytes frame = wire::engineConfig(config, m_meWire.forConnection(CONNECTION), error);
    if (frame.empty())
    {
        return ended(Outcome::FAILED, error);
    }
    if (const std::string why = refusal(); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    if (auto end = commandMatch(frame, "EngineConfig", core.genesisId))
    {
        return *end;
    }
    AddMarketReport r = awaitSwitch(command, members);
    if (Outcome::ACCEPTED == r.outcome)
    {
        r.configVersion = static_cast<std::uint32_t>(config.configVersion);
    }
    return r;
}

int AddMarketRunner::run(const SwitchCommand &command)
{
    const AddMarketReport report = switchBehaviour(command);
    m_out << switchLine(command, report) << std::endl;
    return exitCode(report.outcome);
}

}}}
