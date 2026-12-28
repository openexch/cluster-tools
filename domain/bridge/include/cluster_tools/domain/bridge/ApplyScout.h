#ifndef CLUSTER_TOOLS_DOMAIN_BRIDGE_APPLY_SCOUT_H
#define CLUSTER_TOOLS_DOMAIN_BRIDGE_APPLY_SCOUT_H

// The one order in which a source set executes a ScoutCommand (the app and the tests share it). Before the
// SourceCommand of the same iteration: a switch asked for after a hand-over starts from the new followed source.

#include "cluster_tools/domain/bridge/Types.h"

namespace cluster_tools { namespace domain { namespace bridge {

template<typename Sources>
bool applyScout(const ScoutCommand &command, Sources &sources, TimePoint now)
{
    if (command.adopt)
    {
        sources.adoptScout(now);
    }
    if (command.close)
    {
        sources.endScout(now);
    }
    if (command.open)
    {
        sources.scout(command.index, now);
    }
    if (command.reattach)
    {
        sources.reattachScout(now);
    }
    return command.any();
}

}}}

#endif
