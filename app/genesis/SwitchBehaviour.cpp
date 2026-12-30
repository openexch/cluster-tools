#include "genesis/SwitchBehaviour.h"

#include <algorithm>
#include <charconv>
#include <set>

namespace cluster_tools { namespace app { namespace genesis {

namespace {

// Behaviours are bits of an int64 gauge; the wire ceiling is a uint16 below its null value.
constexpr std::int64_t BEHAVIOUR_MAX = 63;
constexpr std::int64_t WIRE_MAX = 65'534;

bool number(const std::string &text, std::int64_t least, std::int64_t most, std::int64_t &out)
{
    const auto end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, out);
    return std::errc() == r.ec && end == r.ptr && out >= least && out <= most;
}

bool has(std::int64_t mask, std::int64_t behaviour)
{
    return 0 != (static_cast<std::uint64_t>(mask) >> (behaviour - 1) & 1u);
}

std::string who(const MemberBuild &m)
{
    return m.cluster + " member " + std::to_string(m.memberId);
}

void add(std::string &all, const std::string &one)
{
    all += (all.empty() ? "" : "; ") + one;
}

}

SwitchCommandResult parseSwitch(const std::vector<std::string> &args)
{
    SwitchCommandResult r;
    SwitchCommand &c = r.command;
    if (args.empty() || ("core" != args[0] && "match" != args[0]))
    {
        r.error = "switch-behaviour needs an engine: core or match";
        return r;
    }
    c.match = "match" == args[0];
    std::set<std::string> seen;
    for (std::size_t i = 1; i < args.size(); i += 2)
    {
        const std::string &flag = args[i];
        if ("--to" != flag && "--build" != flag && "--max-wire" != flag)
        {
            r.error = "switch-behaviour does not take '" + flag + "'";
            return r;
        }
        if (!seen.insert(flag).second || i + 1 == args.size() || args[i + 1].empty())
        {
            r.error = flag + " must be given once, with a value";
            return r;
        }
        const std::string &value = args[i + 1];
        bool ok = true;
        if ("--to" == flag)
        {
            ok = number(value, 2, BEHAVIOUR_MAX, c.to);
        }
        else if ("--max-wire" == flag)
        {
            std::int64_t wire = 0;
            ok = number(value, 1, WIRE_MAX, wire);
            c.maxWire = wire;
        }
        else
        {
            ok = "unknown" != value; // what a member without a build record names
            c.build = value;
        }
        if (!ok)
        {
            r.error = flag + " cannot be '" + value + "'";
            return r;
        }
    }
    for (const char *flag : { "--to", "--build" })
    {
        if (0 == seen.count(flag))
        {
            r.error = std::string("switch-behaviour needs ") + flag;
            return r;
        }
    }
    return r;
}

VersionedMember versionedMember(const MemberBuild &member, bool match)
{
    VersionedMember v;
    v.memberId = member.memberId;
    v.problem = member.problem;
    const auto read = [&](const char *name) -> std::int64_t {
        const auto value = metricValue(member.metrics, name);
        if (!value && v.problem.empty())
        {
            v.problem = std::string("/metrics has no ") + name;
        }
        return value.value_or(0);
    };
    v.recorded = read(match ? "match_engine_behavior_version" : "core_behavior_version");
    v.recordedWire = read(match ? "match_engine_max_wire_version" : "core_max_wire_version");
    v.supported = read(match ? "match_supported_behavior_versions" : "core_supported_behavior_versions");
    v.maxWire = read(match ? "match_supported_max_wire_version" : "core_supported_max_wire_version");
    return v;
}

std::string switchRefusal(const SwitchCommand &c, const std::vector<MemberBuild> &members,
    std::vector<VersionedMember> &versions)
{
    versions.clear();
    std::string wrong;
    for (const MemberBuild &m : members)
    {
        versions.push_back(versionedMember(m, c.match));
        const VersionedMember &v = versions.back();
        if (!v.problem.empty())
        {
            add(wrong, who(m) + ": " + v.problem);
        }
        else if (m.build != c.build)
        {
            add(wrong, who(m) + " runs build " + m.build + ", not " + c.build);
        }
        else if (!has(v.supported, c.to))
        {
            add(wrong, who(m) + " runs a build without behaviour " + std::to_string(c.to));
        }
        else if (v.maxWire < c.maxWire.value_or(v.recordedWire))
        {
            add(wrong, who(m) + " decodes wire versions up to " + std::to_string(v.maxWire));
        }
    }
    if (members.empty())
    {
        return "no member was read";
    }
    if (!wrong.empty())
    {
        return wrong;
    }
    const VersionedMember &first = versions.front();
    for (const VersionedMember &v : versions)
    {
        if (v.recorded != first.recorded || v.recordedWire != first.recordedWire)
        {
            return "the members have recorded different versions: member " + std::to_string(first.memberId) + " behaviour " +
                std::to_string(first.recorded) + " at wire " + std::to_string(first.recordedWire) + ", member " +
                std::to_string(v.memberId) + " behaviour " + std::to_string(v.recorded) + " at wire " +
                std::to_string(v.recordedWire);
        }
    }
    if (0 == first.recorded)
    {
        return "no genesis is recorded: there is nothing to switch";
    }
    if (first.recorded != c.to && first.recorded + 1 != c.to)
    {
        return "behaviour " + std::to_string(first.recorded) + " is recorded: a switch goes up by one, to " +
            std::to_string(first.recorded + 1);
    }
    const std::int64_t wire = c.maxWire.value_or(first.recordedWire);
    if (wire != first.recordedWire && wire != first.recordedWire + 1)
    {
        return "wire ceiling " + std::to_string(first.recordedWire) + " is recorded: it stays or goes up by one";
    }
    return {};
}

std::string followRefusal(std::int64_t to, const std::vector<MemberBuild> &coreMembers)
{
    std::string wrong;
    for (const MemberBuild &m : coreMembers)
    {
        const auto mask = metricValue(m.metrics, "core_followed_match_behaviors");
        if (!m.problem.empty())
        {
            add(wrong, who(m) + ": " + m.problem);
        }
        else if (!mask)
        {
            add(wrong, who(m) + " does not say which ME behaviours it follows (no core_followed_match_behaviors on /metrics)");
        }
        else if (!has(*mask, to))
        {
            add(wrong, who(m) + " does not follow ME behaviour " + std::to_string(to) + ": update the core first");
        }
    }
    return coreMembers.empty() ? "no core member was read" : wrong;
}

std::string switchLine(const SwitchCommand &c, const AddMarketReport &r)
{
    std::string out = std::string("{\"schema\":\"ct-genesis-switch-behaviour/1\",\"engine\":\"") + (c.match ? "match" : "core") +
        "\",\"behaviour\":" + std::to_string(c.to) + ",\"outcome\":\"" + outcomeName(r.outcome) + "\"";
    if (!r.reason.empty())
    {
        out += ",\"reason\":" + jsonText(r.reason);
    }
    if (r.configVersion)
    {
        out += ",\"configVersion\":" + std::to_string(*r.configVersion);
    }
    if (!r.detail.empty())
    {
        out += ",\"detail\":" + jsonText(r.detail);
    }
    return out + "}";
}

}}}
