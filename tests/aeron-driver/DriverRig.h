// What the tests of the Aeron C media driver share: a driver and a client in this process, UDP sockets on loopback that
// play the other side, and the settings read from the environment.
#pragma once

#include "doctest/doctest.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

// the driver headers are Aeron's own: their unused parameters are not this test's warnings
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
extern "C"
{
#include "aeronc.h"
#include "aeronmd.h"
#include "aeron_alloc.h"
#include "aeron_counters.h"
#include "media/aeron_udp_channel_transport_bindings.h"
#include "protocol/aeron_udp_protocol.h"
#include "util/aeron_error.h"
}
#pragma GCC diagnostic pop

namespace ct_aeron_driver_test {

using Clock = std::chrono::steady_clock;

inline std::int64_t setting(const char *name, std::int64_t fallback)
{
    const char *raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0')
    {
        return fallback;
    }
    char *end = nullptr;
    errno = 0;
    const long long value = std::strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0' || value <= 0)
    {
        FAIL(name << "=" << raw << " is not a positive integer");
    }
    return value;
}

inline std::string textSetting(const char *name, const char *fallback)
{
    const char *raw = std::getenv(name);
    return (raw == nullptr || *raw == '\0') ? std::string(fallback) : std::string(raw);
}

inline int boundUdpSocket(std::uint16_t port, std::uint16_t *boundPort)
{
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
    {
        return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    socklen_t len = sizeof(addr);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) < 0)
    {
        ::close(fd);
        return -1;
    }
    *boundPort = ntohs(addr.sin_port);
    return fd;
}

// The driver and the client in this process, torn down in reverse order whatever the test outcome.
struct DriverAndClient
{
    aeron_driver_context_t *driverContext = nullptr;
    aeron_driver_t *driver = nullptr;
    aeron_context_t *clientContext = nullptr;
    aeron_t *client = nullptr;
    std::string dir;

    // The driver's settings, still open for a test's own; start() launches both.
    void prepare(const std::string &directory)
    {
        dir = directory;
        REQUIRE_MESSAGE(aeron_driver_context_init(&driverContext) == 0, aeron_errmsg());
        aeron_driver_context_set_dir(driverContext, dir.c_str());
        aeron_driver_context_set_dir_delete_on_start(driverContext, true);
        aeron_driver_context_set_dir_delete_on_shutdown(driverContext, true);
        aeron_driver_context_set_threading_mode(driverContext, AERON_THREADING_MODE_SHARED);
        aeron_driver_context_set_term_buffer_sparse_file(driverContext, true);
    }

    void start()
    {
        REQUIRE_MESSAGE(aeron_driver_init(&driver, driverContext) == 0, "driver init: " << aeron_errmsg());
        REQUIRE_MESSAGE(aeron_driver_start(driver, false) == 0, "driver start: " << aeron_errmsg());
        REQUIRE(aeron_context_init(&clientContext) == 0);
        aeron_context_set_dir(clientContext, dir.c_str());
        REQUIRE_MESSAGE(aeron_init(&client, clientContext) == 0, "client init: " << aeron_errmsg());
        REQUIRE_MESSAGE(aeron_start(client) == 0, "client start: " << aeron_errmsg());
    }

    ~DriverAndClient()
    {
        if (client != nullptr)
        {
            aeron_close(client);
        }
        if (clientContext != nullptr)
        {
            aeron_context_close(clientContext);
        }
        if (driver != nullptr)
        {
            aeron_driver_close(driver);
        }
        if (driverContext != nullptr)
        {
            aeron_driver_context_close(driverContext);
        }
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
};

}  // namespace ct_aeron_driver_test
