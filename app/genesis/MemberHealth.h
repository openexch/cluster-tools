#ifndef CLUSTER_TOOLS_APP_GENESIS_MEMBER_HEALTH_H
#define CLUSTER_TOOLS_APP_GENESIS_MEMBER_HEALTH_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "genesis/GenesisState.h"

// The build each cluster member runs, read from its node endpoint (cluster-kit NodeEndpoint): GET /health, whose body
// includes build and capability tokens. Each blocking HTTP/1.0 GET has one deadline (connect, send and read),
// no redirect, no keep-alive, a reply above 64 KiB (1 MiB for /metrics) is refused. Used by ct-genesis before it sends anything.

namespace cluster_tools { namespace app { namespace genesis {

struct HttpReply
{
    int status = 0;       // the status line's code; 0 when there is no reply
    std::string body;
    std::string error;    // empty when a reply was read
};

// hostPort "host:port" (an IPv6 host in brackets).
HttpReply httpGet(const std::string &hostPort, const std::string &path, std::int64_t timeoutMs);

// One MemberBuild per member of `endpoints` ("id=host:port,...", the node endpoints). A member that does not answer
// 200 with a build token carries a problem.
std::vector<MemberBuild> readMemberBuilds(const std::string &cluster, const std::string &endpoints,
    std::int64_t timeoutMs, bool readMeConfig = false);

// Whether a forwarder and a bridge are registered with the core: core_sessions on the /metrics of every core member. A
// class counts once every member shows a session of it, so a member that still applies the log is waited for.
Services readServices(const std::string &coreEndpoints, std::int64_t timeoutMs);
// The sessions of one class on a /metrics body; nothing when the member does not report the class.
std::optional<double> coreSessions(const std::string &metrics, const std::string &sessionClass);

// EngineConfigState.canonicalHash: compare unsigned decimal text directly, never through a floating point metric.
std::string engineConfigHash(const domain::EngineConfig &normalized);
// The same with the book's name as a genesis recorded it (Versions::meImpl), which this build need not know.
std::string engineConfigHash(const domain::EngineConfig &normalized, const std::string &impl);
std::string effectiveConfigHash(const std::string &metrics);
// The unsigned decimal text of the one unlabelled sample `name`; empty when it is absent, repeated or anything else.
std::string unsignedMetric(const std::string &metrics, const std::string &name);
// The method of engineConfigHash: the first 8 bytes of SHA-256, big endian, in unsigned decimal.
std::string shortHash(const std::string &canonical);

// The common risk digest on the core members. A missing, malformed or conflicting observation is not a digest.
std::string commonRiskDigest(const std::vector<MemberBuild> &members);

// Check after buildRefusal and before changing state. A fresh ME must report no configuration. From the next
// phase on, even a plan reusing the same genesisId must agree with every member's recorded market ladder.
std::string catalogMemberRefusal(const GenesisPlan &plan, const std::vector<MemberBuild> &members, bool freshMe);

}}}

#endif
