#include "genesis/MemberHealth.h"

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>

#include "cluster_tools/client/IngressEndpoints.h"

namespace cluster_tools { namespace app { namespace genesis {

namespace {

constexpr std::size_t MAX_REPLY = 64 * 1024;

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
        if (reply.size() > MAX_REPLY)
        {
            r.error = "reply above 64 KiB";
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
    std::int64_t timeoutMs)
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
            m.build = buildToken(reply.body);
            if (m.build.empty())
            {
                m.problem = "/health names no build";
            }
        }
        out.push_back(m);
    }
    return out;
}

}}}
