#ifndef CLUSTER_TOOLS_DOMAIN_BRIDGE_BRIDGE_SETTINGS_H
#define CLUSTER_TOOLS_DOMAIN_BRIDGE_BRIDGE_SETTINGS_H

// BridgeSettings: the defaults are the values of the contract. The app reads none of them from
// the environment (they are not operator knobs); it supplies only `identity` (= BRIDGE_INSTANCE_ID), the source
// count and the archive's probe interval. Tests shorten the timers.

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace cluster_tools { namespace domain { namespace bridge {

struct BridgeSettings
{
    std::int64_t identity = 0;            // FeedHalt bridgeIdentity (BRIDGE_INSTANCE_ID)
    std::size_t sourceCount = 1;          // 1..MAX_SOURCES, configured order = index order
    int fragmentLimit = 32;
    std::size_t ringCapacity = std::size_t(1) << 20;
    std::size_t keyTableCapacity = 4096;  // per source
    std::chrono::milliseconds reportInterval{ 10'000 };
    std::chrono::milliseconds reportIntervalHalted{ 5'000 };
    std::chrono::milliseconds queryResend{ 500 };
    std::chrono::milliseconds reportTimeout{ 5'000 };
    std::chrono::milliseconds invalidReportResend{ 5'000 };
    std::chrono::milliseconds feedHaltResend{ 5'000 };
    std::chrono::milliseconds haltRescan{ 60'000 };
    // Silence of a followed source for this long makes it BEHIND, but only where the missing record is known to exist
    // (the bridge is halted at it, the core refuses it, another source shows a hole there). A quiet market never does.
    std::chrono::milliseconds behindDwell{ 10'000 };
    std::chrono::milliseconds behindRescan{ 60'000 };
    std::chrono::milliseconds holeGrace{ 60'000 };
    std::chrono::milliseconds unreachableRetry{ 10'000 };
    std::chrono::milliseconds probeInterval{ 10'000 }; // the archive's (FollowSettings::probeInterval, 8.4)
    std::size_t startSource = 0;          // the source followed first (the app: the identity modulo the sources)

    // The scout: a second reader that looks at ONE other source while the followed one says nothing. It is the only
    // thing that can move a healthy bridge to another source, and only with the missing record in its hands.
    // Opens after this much silence of the followed source: far above the gap between records of a busy market (no
    // scout there), and it bounds how long a lagging source goes unnoticed.
    std::chrono::milliseconds scoutAfter{ 1'000 };
    // An open scout stays at least this long on its source, and is closed only when the followed source was not silent
    // for this long: a market with an order every second or two keeps one scout instead of opening one per order.
    std::chrono::milliseconds scoutStay{ 30'000 };
    // Shorter visits while the core reports a cursor past ours, so a record is known to be missing here: 2 s is enough
    // to connect and read the head. Doubled after every round of all sources without a result, up to scoutStay.
    std::chrono::milliseconds scoutHurriedStay{ 2'000 };
    // How long the followed source may still deliver a record the scout already has. Members write a record within
    // milliseconds of each other; half a second of difference is a lagging source, not jitter.
    std::chrono::milliseconds scoutGrace{ 500 };
    // Two bridges on the same lagging source do not leave it in the same moment: an odd identity waits this much more.
    std::chrono::milliseconds scoutStagger{ 1'000 };
    int transientStrikes = 3;
    int stormFences = 2;
    // The correlation counter's base (queries and FeedHalts share it). 0 = a random base per process (9.2).
    std::int64_t correlationBase = 0;
};

}}}

#endif
