#ifndef CLUSTER_TOOLS_CLIENT_TEST_SEAMS_H
#define CLUSTER_TOOLS_CLIENT_TEST_SEAMS_H

// The rules of MarketDataStream.h and AeronTransport.h a negative control can switch off, only where CT_TEST_SEAMS is
// defined (test builds, run by archive/tests/run-negative-controls.sh). Everywhere else disabled() is constant false and compiles away.

#ifdef CT_TEST_SEAMS
#include <cstdlib>
#include <cstring>
#endif

namespace cluster_tools { namespace client { namespace test_seams {

#ifdef CT_TEST_SEAMS
inline bool disabled(const char *environmentName) noexcept
{
    const char *value = std::getenv(environmentName);
    return nullptr != value && 0 == std::strcmp(value, "1");
}
#else
constexpr bool disabled(const char *) noexcept { return false; }
#endif

inline constexpr const char *STREAM_BIND_GATE = "CT_TEST_DISABLE_STREAM_BIND_GATE";       // read before the bind
inline constexpr const char *STREAM_EPOCH_FILTER = "CT_TEST_DISABLE_STREAM_EPOCH_FILTER"; // another epoch is used
inline constexpr const char *STREAM_TERM_FLOOR = "CT_TEST_DISABLE_STREAM_TERM_FLOOR";     // an ended term is used
inline constexpr const char *STREAM_TERM_RESET = "CT_TEST_DISABLE_STREAM_TERM_RESET";     // a higher term resets nothing
inline constexpr const char *STREAM_SESSION_FLOOR = "CT_TEST_DISABLE_STREAM_SESSION_FLOOR"; // any leader's session is live
inline constexpr const char *STREAM_BACKOFF = "CT_TEST_DISABLE_STREAM_BACKOFF";           // the wait for a new leader never grows
inline constexpr const char *STREAM_MARKET_EXISTS = "CT_TEST_DISABLE_STREAM_MARKET_EXISTS"; // silence always renews
inline constexpr const char *STREAM_RENEW_RESETS = "CT_TEST_DISABLE_STREAM_RENEW_RESETS"; // a new subscription resets nothing
inline constexpr const char *STREAM_UNREADABLE = "CT_TEST_DISABLE_STREAM_UNREADABLE";     // live beside unreadable frames
inline constexpr const char *STREAM_KEEP_LADDERS = "CT_TEST_DISABLE_STREAM_KEEP_LADDERS"; // the end of that resets every ladder
inline constexpr const char *SESSION_WITHOUT_MARKET_DATA = "CT_TEST_DISABLE_SESSION_WITHOUT_MARKET_DATA"; // no session without it
inline constexpr const char *STREAM_SESSION_TAG = "CT_TEST_DISABLE_STREAM_SESSION_TAG";   // one tag for every session

}}}

#endif
