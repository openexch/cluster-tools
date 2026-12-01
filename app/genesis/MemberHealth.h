#ifndef CLUSTER_TOOLS_APP_GENESIS_MEMBER_HEALTH_H
#define CLUSTER_TOOLS_APP_GENESIS_MEMBER_HEALTH_H

#include <cstdint>
#include <string>
#include <vector>

#include "genesis/GenesisState.h"

// The build each cluster member runs, read from its node endpoint (cluster-kit NodeEndpoint): GET /health, whose body
// ends with "version=<v> build=<sha>". A blocking HTTP/1.0 GET with one deadline per member (connect, send and read);
// no redirect, no keep-alive, a body above 64 KiB is refused. Used by ct-genesis before it sends anything.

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
    std::int64_t timeoutMs);

}}}

#endif
