#ifndef CLUSTER_TOOLS_APP_GENESIS_SWITCH_BEHAVIOUR_H
#define CLUSTER_TOOLS_APP_GENESIS_SWITCH_BEHAVIOUR_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "genesis/AddMarket.h"
#include "genesis/GenesisState.h"

// ct-genesis switch-behaviour: raises the recorded behaviour of a running core or ME by one, once every member runs a
// build that has it. Until then all members follow the recorded behaviour, whatever build they run; from the log entry of
// the switch on they all follow the new one. There is no way back. Pure: the command line, what a member reports and the
// result line. The step itself: AddMarketRunner::switchBehaviour.
//
//   switch-behaviour core  --to N --build B [--max-wire W]
//   switch-behaviour match --to N --build B [--max-wire W]

namespace cluster_tools { namespace app { namespace genesis {

struct SwitchCommand
{
    bool match = false;                  // false = the core
    std::int64_t to = 0;
    std::string build;                   // every member of that cluster must name it on /health
    std::optional<std::int64_t> maxWire; // the wire ceiling to record with it; nothing = the recorded one
};

struct SwitchCommandResult
{
    SwitchCommand command;
    std::string error; // empty = parsed
};

// The arguments after "switch-behaviour".
SwitchCommandResult parseSwitch(const std::vector<std::string> &args);

// What one member reports of its versions on /metrics.
struct VersionedMember
{
    std::int32_t memberId = -1;
    std::string problem;           // not empty: the rest is not set
    std::int64_t recorded = 0;     // behaviour, 0 = no genesis
    std::int64_t recordedWire = 0; // ceiling
    std::int64_t supported = 0;    // bit n-1 = behaviour n
    std::int64_t maxWire = 0;      // the highest one the build decodes
};

VersionedMember versionedMember(const MemberBuild &member, bool match);

// Every member answered with build `command.build`, runs behaviour `command.to`, decodes the ceiling and has recorded the
// same as the others; and the step is one up. Empty = holds. All members at `to` already is not a refusal.
std::string switchRefusal(const SwitchCommand &command, const std::vector<MemberBuild> &members,
    std::vector<VersionedMember> &versions);

// The core stops its feed at a record of an ME behaviour it does not know. Every core member must say that it follows
// behaviour `to` of the ME. Empty = holds.
std::string followRefusal(std::int64_t to, const std::vector<MemberBuild> &coreMembers);

// The last line the step prints: one JSON object.
std::string switchLine(const SwitchCommand &command, const AddMarketReport &report);

}}}

#endif
