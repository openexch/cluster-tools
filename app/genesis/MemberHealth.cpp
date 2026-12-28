#include "genesis/MemberHealth.h"

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <sstream>
#include <string_view>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

#include "cluster_tools/client/IngressEndpoints.h"
#include "common/Sha256.h"

namespace cluster_tools { namespace app { namespace genesis {

namespace {

constexpr std::size_t MAX_REPLY = 64 * 1024;
constexpr std::size_t MAX_METRICS_REPLY = 1024 * 1024;

std::string capability(const std::string &body, const std::string &key)
{
    std::istringstream input(body);
    std::string token;
    std::string value;
    bool found = false;
    while (input >> token)
    {
        if (token.starts_with(key))
        {
            if (found) return {};
            found = true;
            value = token.substr(key.size());
        }
    }
    return value;
}

std::string riskToken(const MemberBuild &member)
{
    const auto token = capability(member.health, "riskSha256=");
    if ("none" == token) return token; // before CoreConfig
    return 64 == token.size() && token.find_first_not_of("0123456789abcdef") == token.npos ? token : "";
}

bool version(std::string_view text, unsigned &value)
{
    if (text.empty()) return false;
    auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value > 0;
}

bool supportsWire(std::string_view range, unsigned required)
{
    const auto dash = range.find('-');
    unsigned floor = 0;
    unsigned top = 0;
    return dash != range.npos && version(range.substr(0, dash), floor) && version(range.substr(dash + 1), top) &&
        floor <= required && required <= top;
}

bool includesVersion(std::string_view list, unsigned required)
{
    bool found = false;
    for (;;)
    {
        const auto comma = list.find(',');
        unsigned value = 0;
        if (!version(list.substr(0, comma), value)) return false;
        if (value == required) found = true;
        if (comma == list.npos) return found;
        list.remove_prefix(comma + 1);
    }
}

using Clock = std::chrono::steady_clock;

int remainingMs(Clock::time_point deadline)
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left <= 0 ? 0 : static_cast<int>(left);
}

class Fd
{
public:
    explicit Fd(int fd) : m_fd(fd) {}
    ~Fd()
    {
        if (m_fd >= 0)
        {
            ::close(m_fd);
        }
    }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int get() const { return m_fd; }

private:
    int m_fd;
};

bool splitHostPort(const std::string &hostPort, std::string &host, std::string &port)
{
    const std::size_t colon = hostPort.rfind(':');
    if (std::string::npos == colon || 0 == colon || colon + 1 == hostPort.size())
    {
        return false;
    }
    host = hostPort.substr(0, colon);
    port = hostPort.substr(colon + 1);
    if ('[' == host.front() && ']' == host.back())
    {
        host = host.substr(1, host.size() - 2);
    }
    return !host.empty();
}

// Connects one resolved address within the deadline; -1 with `error` otherwise.
int connectWithin(const addrinfo *ai, Clock::time_point deadline, std::string &error)
{
    const int fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
    if (fd < 0)
    {
        error = std::string("socket: ") + std::strerror(errno);
        return -1;
    }
    if (0 == ::connect(fd, ai->ai_addr, ai->ai_addrlen))
    {
        return fd;
    }
    if (EINPROGRESS != errno)
    {
        error = std::string("connect: ") + std::strerror(errno);
        ::close(fd);
        return -1;
    }
    pollfd p{ fd, POLLOUT, 0 };
    const int n = ::poll(&p, 1, remainingMs(deadline));
    int soError = 0;
    socklen_t len = sizeof(soError);
    if (n <= 0 || 0 != ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &len) || 0 != soError)
    {
        error = n <= 0 ? std::string("connect: timed out") : std::string("connect: ") + std::strerror(soError);
        ::close(fd);
        return -1;
    }
    return fd;
}

}

HttpReply httpGet(const std::string &hostPort, const std::string &path, std::int64_t timeoutMs)
{
    HttpReply r;
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    std::string host;
    std::string port;
    if (!splitHostPort(hostPort, host, port))
    {
        r.error = "not host:port: '" + hostPort + "'";
        return r;
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *found = nullptr;
    if (const int rc = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &found); 0 != rc)
    {
        r.error = std::string("resolve: ") + ::gai_strerror(rc);
        return r;
    }
    int raw = -1;
    for (const addrinfo *ai = found; nullptr != ai && raw < 0; ai = ai->ai_next)
    {
        raw = connectWithin(ai, deadline, r.error);
    }
    ::freeaddrinfo(found);
    if (raw < 0)
    {
        return r;
    }
    r.error.clear();
    Fd fd(raw);
    const std::string request = "GET " + path + " HTTP/1.0\r\nHost: " + hostPort + "\r\nConnection: close\r\n\r\n";
    std::size_t sent = 0;
    while (sent < request.size())
    {
        pollfd p{ fd.get(), POLLOUT, 0 };
        if (::poll(&p, 1, remainingMs(deadline)) <= 0)
        {
            r.error = "send: timed out";
            return r;
        }
        const ssize_t n = ::send(fd.get(), request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && EAGAIN != errno && EINTR != errno)
        {
            r.error = std::string("send: ") + std::strerror(errno);
            return r;
        }
        sent += n > 0 ? static_cast<std::size_t>(n) : 0;
    }
    const auto maxReply = "/metrics" == path ? MAX_METRICS_REPLY : MAX_REPLY;
    std::string reply;
    char buf[4096];
    for (;;)
    {
        pollfd p{ fd.get(), POLLIN, 0 };
        if (::poll(&p, 1, remainingMs(deadline)) <= 0)
        {
            r.error = "read: timed out";
            return r;
        }
        const ssize_t n = ::recv(fd.get(), buf, sizeof(buf), 0);
        if (0 == n)
        {
            break;
        }
        if (n < 0)
        {
            if (EAGAIN == errno || EINTR == errno)
            {
                continue;
            }
            r.error = std::string("read: ") + std::strerror(errno);
            return r;
        }
        reply.append(buf, static_cast<std::size_t>(n));
        if (reply.size() > maxReply)
        {
            r.error = "reply above " + std::to_string(maxReply / 1024) + " KiB";
            return r;
        }
    }
    const std::size_t head = reply.find("\r\n\r\n");
    if (0 != reply.rfind("HTTP/1.", 0) || std::string::npos == head || reply.size() < 12 || ' ' != reply[8])
    {
        r.error = "not an HTTP reply";
        return r;
    }
    int code = 0;
    for (std::size_t i = 9; i < 12; ++i)
    {
        if (reply[i] < '0' || reply[i] > '9')
        {
            r.error = "not an HTTP status line";
            return r;
        }
        code = code * 10 + (reply[i] - '0');
    }
    r.status = code;
    r.body = reply.substr(head + 4);
    return r;
}

std::vector<MemberBuild> readMemberBuilds(const std::string &cluster, const std::string &endpoints,
    std::int64_t timeoutMs, bool readMeConfig)
{
    std::vector<MemberBuild> out;
    const client::ParsedEndpoints parsed = client::parseIngressEndpoints(endpoints);
    if (!parsed.ok())
    {
        MemberBuild m;
        m.cluster = cluster;
        m.problem = "the node endpoint list does not parse: " + parsed.error;
        out.push_back(m);
        return out;
    }
    for (const client::IngressMember &member : parsed.members)
    {
        MemberBuild m;
        m.cluster = cluster;
        m.memberId = member.id;
        m.endpoint = member.endpoint;
        const HttpReply reply = httpGet(member.endpoint, "/health", timeoutMs);
        if (!reply.error.empty())
        {
            m.problem = "no /health reply: " + reply.error;
        }
        else if (200 != reply.status)
        {
            m.problem = "/health answered " + std::to_string(reply.status);
        }
        else
        {
            m.health = reply.body;
            m.build = buildToken(reply.body);
            if (m.build.empty())
            {
                m.problem = "/health names no build";
            }
            else if (readMeConfig)
            {
                const HttpReply metrics = httpGet(member.endpoint, "/metrics", timeoutMs);
                if (!metrics.error.empty() || 200 != metrics.status)
                {
                    m.problem = "cannot read /metrics: " +
                        (metrics.error.empty() ? std::to_string(metrics.status) : metrics.error);
                }
                else
                {
                    m.meConfigHash = effectiveConfigHash(metrics.body);
                    m.metrics = metrics.body;
                }
            }
        }
        out.push_back(m);
    }
    return out;
}

std::optional<double> coreSessions(const std::string &metrics, const std::string &sessionClass)
{
    const std::string prefix = "core_sessions{class=\"" + sessionClass + "\"} ";
    std::istringstream input(metrics);
    std::string line;
    while (std::getline(input, line))
    {
        if (!line.starts_with(prefix)) continue;
        const char *from = line.c_str() + prefix.size();
        char *end = nullptr;
        const double value = std::strtod(from, &end);
        if (end == from) return {};
        return value;
    }
    return {};
}

Services readServices(const std::string &coreEndpoints, std::int64_t timeoutMs)
{
    Services s;
    const client::ParsedEndpoints parsed = client::parseIngressEndpoints(coreEndpoints);
    if (!parsed.ok() || parsed.members.empty())
    {
        s.problem = "the core node endpoint list does not parse: " + parsed.error;
        return s;
    }
    s.forwarder = s.bridge = true;
    for (const client::IngressMember &member : parsed.members)
    {
        const std::string who = "core member " + std::to_string(member.id);
        const HttpReply reply = httpGet(member.endpoint, "/metrics", timeoutMs);
        if (!reply.error.empty() || 200 != reply.status)
        {
            s.problem = who + ": cannot read /metrics: " +
                (reply.error.empty() ? std::to_string(reply.status) : reply.error);
            return s;
        }
        const auto forwarders = coreSessions(reply.body, "FORWARDER");
        const auto bridges = coreSessions(reply.body, "BRIDGE");
        if (!forwarders || !bridges)
        {
            s.problem = who + ": /metrics has no core_sessions of FORWARDER and BRIDGE";
            return s;
        }
        s.forwarder = s.forwarder && *forwarders > 0;
        s.bridge = s.bridge && *bridges > 0;
    }
    return s;
}

std::string engineConfigHash(const domain::EngineConfig &config)
{
    return engineConfigHash(config, domain::implName(config.impl));
}

std::string engineConfigHash(const domain::EngineConfig &config, const std::string &impl)
{
    std::string canonical = "engine-config-v1|impl=" + impl +
        "|bookCapacity=" + std::to_string(config.bookCapacity) +
        "|maxMatchesPerOrder=" + std::to_string(config.maxMatchesPerOrder) +
        "|maxOrdersPerLevel=" + std::to_string(config.maxOrdersPerLevel) +
        "|markets=" + std::to_string(config.markets.size());
    for (const auto &market : config.markets)
    {
        canonical += "|" + std::to_string(market.marketId) + "," + market.symbol + "," +
            std::to_string(market.minPrice) + "," + std::to_string(market.maxPrice) + "," +
            std::to_string(market.tickSize);
    }
    return shortHash(canonical);
}

std::string shortHash(const std::string &canonical)
{
    std::uint8_t digest[common::Sha256::DIGEST];
    common::Sha256::digest(reinterpret_cast<const std::uint8_t *>(canonical.data()), canonical.size(), digest);
    std::uint64_t hash = 0;
    for (int i = 0; i < 8; ++i)
    {
        hash = (hash << 8) | digest[i];
    }
    return std::to_string(hash);
}

std::string effectiveConfigHash(const std::string &metrics)
{
    return unsignedMetric(metrics, "match_engine_effective_config_hash");
}

std::string unsignedMetric(const std::string &metrics, const std::string &name)
{
    const std::string prefix = name + " ";
    std::istringstream input(metrics);
    std::string line;
    std::string hash;
    while (std::getline(input, line))
    {
        if (line.starts_with(prefix))
        {
            if (!hash.empty()) return {};
            hash = line.substr(prefix.size());
            if (hash.empty() || hash.find_first_not_of("0123456789") != hash.npos) return {};
        }
    }
    return hash;
}

std::string commonRiskDigest(const std::vector<MemberBuild> &members)
{
    std::string digest;
    for (const auto &member : members)
    {
        if ("core" != member.cluster) continue;
        const auto token = riskToken(member);
        if (!member.problem.empty() || token.empty() || "none" == token || (!digest.empty() && digest != token))
        {
            return {};
        }
        digest = token;
    }
    return digest;
}

std::string catalogMemberRefusal(const GenesisPlan &plan, const std::vector<MemberBuild> &members, bool freshMe)
{
    const std::string expected = freshMe ? "0" : engineConfigHash(plan.me, plan.versions.meImpl);
    const Versions &v = plan.versions;
    bool core = false;
    bool me = false;
    for (const MemberBuild &member : members)
    {
        const std::string who = member.cluster + " member " + std::to_string(member.memberId);
        const auto wire = capability(member.health, "wire=");
        const auto behaviors = capability(member.health, "behaviors=");
        if ("core" == member.cluster)
        {
            core = true;
            if (!supportsWire(wire, v.coreMaxWire) || !includesVersion(behaviors, v.coreBehavior) ||
                !includesVersion(capability(member.health, "layouts="), CORE_SNAPSHOT_LAYOUT))
            {
                return who + " must support behaviour " + std::to_string(v.coreBehavior) + ", wire " +
                    std::to_string(v.coreMaxWire) + " and snapshot layout " + std::to_string(CORE_SNAPSHOT_LAYOUT);
            }
            if (riskToken(member).empty())
            {
                return who + " must report riskSha256 on /health";
            }
        }
        else if ("ME" == member.cluster)
        {
            me = true;
            if (!supportsWire(wire, static_cast<unsigned>(v.meMaxWire)) || !includesVersion(behaviors, static_cast<unsigned>(v.meBehavior)))
            {
                return who + " must support behaviour " + std::to_string(v.meBehavior) + " and wire " +
                    std::to_string(v.meMaxWire);
            }
            if (member.meConfigHash != expected)
            {
                return who + " must report match_engine_effective_config_hash " + expected;
            }
        }
        else
        {
            return "unknown cluster for " + who;
        }
    }
    return core && me ? "" : "catalog requires capabilities of both core and ME members";
}

}}}
