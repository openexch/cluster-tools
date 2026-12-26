// The pure client parts: ingress endpoint parsing, core credentials (byte-compatible with
// core CoreCredentials), backoff, settings validation. Runs in the no-aeron build.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "cluster_tools/client/Backoff.h"
#include "cluster_tools/client/ClientSettings.h"
#include "cluster_tools/client/Credentials.h"
#include "cluster_tools/client/IngressEndpoints.h"
#include "cluster_tools/client/Protocol.h"

using namespace cluster_tools::client;

TEST_CASE("ingress endpoints: the AeronCluster form, strictly")
{
    const ParsedEndpoints ok = parseIngressEndpoints("0=10.0.0.1:9302,1=10.0.0.2:9302,2=h3:9302");
    REQUIRE(ok.ok());
    REQUIRE(ok.members.size() == 3);
    CHECK(ok.members[2].id == 2);
    CHECK(ok.members[2].endpoint == "h3:9302");
    CHECK(ok.find(1)->endpoint == "10.0.0.2:9302");
    CHECK(nullptr == ok.find(7));

    CHECK_FALSE(parseIngressEndpoints("").ok());
    CHECK_FALSE(parseIngressEndpoints("0=a:1,").ok());          // trailing empty token
    CHECK_FALSE(parseIngressEndpoints("0=a:1,,1=b:2").ok());
    CHECK_FALSE(parseIngressEndpoints("x=a:1").ok());
    CHECK_FALSE(parseIngressEndpoints("-1=a:1").ok());
    CHECK_FALSE(parseIngressEndpoints("0=a").ok());              // no port
    CHECK_FALSE(parseIngressEndpoints("0=a:1,0=b:2").ok());      // duplicate id
    CHECK_FALSE(parseIngressEndpoints("0a=a:1").ok());
}

TEST_CASE("ingress channel: endpoint appended per member, base validated")
{
    CHECK(ingressChannelFor("aeron:udp", "h:1") == "aeron:udp?endpoint=h:1");
    CHECK(ingressChannelFor("aeron:udp?term-length=4m|mtu=8192", "h:1") ==
        "aeron:udp?term-length=4m|mtu=8192|endpoint=h:1");
    CHECK(validateIngressBaseChannel("aeron:udp?mtu=8192").empty());
    CHECK_FALSE(validateIngressBaseChannel("aeron:ipc").empty());
    CHECK_FALSE(validateIngressBaseChannel("aeron:udp?endpoint=h:1").empty());
}

TEST_CASE("core credentials: byte-identical to core CoreCredentials.encode()")
{
    // TestAuth FORWARDER key: "6:FORWARDER:" + "66" x 32 (core TestAuth.java).
    const CredentialsResult r = parseCoreCredentials("6:FORWARDER:" + std::string(64, '6'));
    REQUIRE(r.ok());
    const std::vector<std::uint8_t> bytes = r.credentials.encode();
    REQUIRE(bytes.size() == 38);
    CHECK(bytes[0] == 1);    // version
    CHECK(bytes[1] == 2);    // FORWARDER
    CHECK(bytes[2] == 6);    // keyId little endian
    CHECK(bytes[3] == 0);
    CHECK(bytes[4] == 0);
    CHECK(bytes[5] == 0);
    for (std::size_t i = 6; i < 38; i++)
    {
        CHECK(bytes[i] == 0x66);
    }
    // class by code and case-insensitively; negative key ids encode two's complement LE
    CHECK((parseCoreCredentials("3:bridge:" + std::string(64, 'a')).credentials.sessionClass == SessionClass::BRIDGE));
    CHECK((parseCoreCredentials("3:4:" + std::string(64, 'A')).credentials.sessionClass == SessionClass::ADMIN));
    for (const auto &[name, code] : { std::pair{ "PRICE", 8 }, std::pair{ "PROJECTOR", 9 } })
    {
        const CredentialsResult byName = parseCoreCredentials("6:" + std::string(name) + ":" + std::string(64, 'a'));
        const CredentialsResult byCode = parseCoreCredentials("6:" + std::to_string(code) + ":" + std::string(64, 'a'));
        REQUIRE(byName.ok());
        REQUIRE(byCode.ok());
        CHECK(static_cast<int>(byName.credentials.sessionClass) == code);
        CHECK(byCode.credentials.encode() == byName.credentials.encode());
        CHECK(std::string(nameOf(byName.credentials.sessionClass)) == name);
    }
    const auto negative = parseCoreCredentials("-2:TOOL:" + std::string(64, '0')).credentials.encode();
    CHECK(negative[2] == 0xFE);
    CHECK(negative[5] == 0xFF);
}

TEST_CASE("core credentials: every malformed spec is refused")
{
    CHECK_FALSE(parseCoreCredentials("").ok());
    CHECK_FALSE(parseCoreCredentials("6:FORWARDER").ok());
    CHECK_FALSE(parseCoreCredentials("6:FORWARDER:aa:bb").ok());
    CHECK_FALSE(parseCoreCredentials("x:FORWARDER:" + std::string(64, '6')).ok());
    CHECK_FALSE(parseCoreCredentials("6:UNSET:" + std::string(64, '6')).ok());
    CHECK_FALSE(parseCoreCredentials("6:0:" + std::string(64, '6')).ok());
    // REPLICA (7) is a class of the core, but no program of this repository opens such a session
    CHECK_FALSE(parseCoreCredentials("6:7:" + std::string(64, '6')).ok());
    CHECK_FALSE(parseCoreCredentials("6:REPLICA:" + std::string(64, '6')).ok());
    CHECK_FALSE(parseCoreCredentials("6:10:" + std::string(64, '6')).ok());
    CHECK_FALSE(parseCoreCredentials("6:FORWARDER:" + std::string(62, '6')).ok());
    CHECK_FALSE(parseCoreCredentials("6:FORWARDER:" + std::string(63, '6') + "g").ok());
}

namespace
{

// A known secret with no repeated 16-char run, a key id and a class spelling that appear in no
// error text of the parser (the class list in the field-2 error is upper case).
const std::string KNOWN_SECRET = "0123456789abcdeffedcba98765432105a6b7c8d9e0f1a2b3c4d5e6f708192a3";
const std::string KNOWN_KEY = "7341";
const std::string KNOWN_CLASS = "Forwarder";

void checkNoEcho(const std::string &spec, const std::string &error, const std::string &expected)
{
    INFO("spec: " << spec << " error: " << error);
    REQUIRE_FALSE(error.empty());
    CHECK(error.find(expected) != std::string::npos);
    CHECK(error.find(KNOWN_KEY) == std::string::npos);
    CHECK(error.find(KNOWN_CLASS) == std::string::npos);
    for (std::size_t i = 0; i + 16 <= KNOWN_SECRET.size(); i++)
    {
        CHECK(error.find(KNOWN_SECRET.substr(i, 16)) == std::string::npos);
    }
}

}

TEST_CASE("core credentials: no error message echoes any field of the spec")
{
    REQUIRE(KNOWN_SECRET.size() == 64);
    REQUIRE(parseCoreCredentials(KNOWN_KEY + ":" + KNOWN_CLASS + ":" + KNOWN_SECRET).ok());

    struct Case
    {
        std::string spec;
        std::string expected;
    };
    const std::string &k = KNOWN_KEY;
    const std::string &c = KNOWN_CLASS;
    const std::string &s = KNOWN_SECRET;
    std::string badHex = s;
    badHex[40] = 'g';
    const Case cases[] = {
        // field 1 (keyId) not an int32: secret or class first
        { s + ":" + c + ":" + k, "credential field 1 (keyId) is not an int32" },
        { s + ":" + k + ":" + c, "credential field 1 (keyId) is not an int32" },
        { c + ":" + s + ":" + k, "credential field 1 (keyId) is not an int32" },
        { c + ":" + k + ":" + s, "credential field 1 (keyId) is not an int32" },
        // field 2 (session class) unknown: secret or key id second
        { k + ":" + s + ":" + c, "credential field 2 (session class) is not a known class" },
        { "-1:" + s + ":" + c, "credential field 2 (session class) is not a known class" },
        { k + ":" + k + "0:" + s, "credential field 2 (session class) is not a known class" },
        // wrong field count, secret included
        { s + ":" + c, "credential must have exactly 3 fields" },
        { k + ":" + c + ":" + s + ":" + k, "credential must have exactly 3 fields" },
        { s, "credential must have exactly 3 fields" },
        // field 3 (secret) of the wrong length or not hex
        { k + ":" + c + ":" + s.substr(0, 62), "credential field 3 (secret) must be exactly 64 hex chars" },
        { k + ":" + c + ":" + s + "00", "credential field 3 (secret) must be exactly 64 hex chars" },
        { k + ":" + c + ":" + badHex, "credential field 3 (secret) is not hex" },
    };
    for (const Case &t : cases)
    {
        checkNoEcho(t.spec, parseCoreCredentials(t.spec).error, t.expected);
    }

    // the environment wrapper adds only the variable name
    ::setenv("CT_TEST_CREDENTIAL", (s + ":" + c + ":" + k).c_str(), 1);
    const CredentialsResult env = credentialsFromEnvironment(SessionClass::FORWARDER, "CT_TEST_CREDENTIAL");
    checkNoEcho("env", env.error, "CT_TEST_CREDENTIAL: credential field 1 (keyId) is not an int32");
    ::unsetenv("CT_TEST_CREDENTIAL");
}

TEST_CASE("credentials from the environment: missing refuses, the class is asserted")
{
    ::unsetenv("CT_TEST_CREDENTIAL");
    CHECK_FALSE(credentialsFromEnvironment(SessionClass::FORWARDER, "CT_TEST_CREDENTIAL").ok());
    ::setenv("CT_TEST_CREDENTIAL", ("3:BRIDGE:" + std::string(64, '3')).c_str(), 1);
    const CredentialsResult wrong = credentialsFromEnvironment(SessionClass::FORWARDER, "CT_TEST_CREDENTIAL");
    CHECK_FALSE(wrong.ok());
    CHECK(wrong.error.find("BRIDGE") != std::string::npos);
    CHECK(credentialsFromEnvironment(SessionClass::BRIDGE, "CT_TEST_CREDENTIAL").ok());
    CHECK(credentialsFromEnvironment(SessionClass::UNSET, "CT_TEST_CREDENTIAL").ok());
    ::unsetenv("CT_TEST_CREDENTIAL");
}

TEST_CASE("backoff: doubles from the initial delay up to the cap, reset restarts")
{
    ExponentialBackoff backoff(100, 1000);
    CHECK(backoff.next() == 100);
    CHECK(backoff.next() == 200);
    CHECK(backoff.next() == 400);
    CHECK(backoff.next() == 800);
    CHECK(backoff.next() == 1000);
    CHECK(backoff.next() == 1000);
    backoff.reset();
    CHECK(backoff.next() == 100);
}

TEST_CASE("settings: strict, no silent defaults for endpoints, channel or credentials")
{
    ClientSettings s;
    CHECK_FALSE(validate(s).empty()); // no endpoints
    s.ingressEndpoints = "0=10.0.0.1:9302";
    CHECK(validate(s).find("responseChannel") != std::string::npos);
    s.responseChannel = "aeron:udp?endpoint=10.0.0.9:0";
    CHECK(validate(s).find("credentials") != std::string::npos);
    s.credentials = { 1 };
    CHECK(validate(s).empty());
    s.maxConnectAttempts = 0;
    CHECK_FALSE(validate(s).empty());
    s.maxConnectAttempts = 1;
    s.keepAliveIntervalNs = 0;
    CHECK_FALSE(validate(s).empty());
    s.disableKeepAliveForTest = true;
    s.keepAliveIntervalNs = 1'000'000'000LL;
    CHECK(validate(s).empty());
    s.egressStreamId = s.ingressStreamId;
    CHECK_FALSE(validate(s).empty());
}

TEST_CASE("vocabulary names are stable (they appear in logs and metrics)")
{
    CHECK(std::string(nameOf(ClientState::AWAIT_NEW_LEADER_CONNECTION)) == "AWAIT_NEW_LEADER_CONNECTION");
    CHECK(std::string(nameOf(OfferStatus::BACK_PRESSURED)) == "BACK_PRESSURED");
    CHECK(std::string(nameOf(CloseReason::NEW_LEADER_TIMEOUT)) == "NEW_LEADER_TIMEOUT");
    CHECK(std::string(nameOf(ConnectError::AUTHENTICATION_REJECTED)) == "AUTHENTICATION_REJECTED");
    CHECK(std::string(nameOf(SessionClass::FORWARDER)) == "FORWARDER");
}

// ---- added by an independent review ----

namespace
{
std::string hexOf(const std::vector<std::uint8_t> &bytes)
{
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (std::uint8_t b : bytes)
    {
        out += digits[b >> 4];
        out += digits[b & 0x0F];
    }
    return out;
}
}

TEST_CASE("core credentials equal Java CoreCredentials.fromSpec(spec).encode() byte for byte")
{
    // Goldens produced by assets a9a865d CoreCredentials (assets-cluster.jar of the IT run):
    // java -cp assets-cluster.jar:. CredGolden, one line per spec below. A non-uniform secret and
    // multi-byte key ids, so byte order, nibble order and the secret position are all pinned.
    struct Golden { std::string spec; std::string hex; };
    const Golden goldens[] = {
        { "16909060:FORWARDER:000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
          "010204030201000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f" },
        { "-2:bridge:FFEEDDCCBBAA99887766554433221100F0E1D2C3B4A5968778695A4B3C2D1E0F",
          "0103feffffffffeeddccbbaa99887766554433221100f0e1d2c3b4a5968778695a4b3c2d1e0f" },
        { " 7 : 6 : 0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789ABCDEF ",
          "0106070000000123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef" },
    };
    for (std::size_t i = 0; i < sizeof(goldens) / sizeof(goldens[0]); i++)
    {
        const CredentialsResult r = parseCoreCredentials(goldens[i].spec);
        REQUIRE_MESSAGE(r.ok(), goldens[i].spec << ": " << r.error);
        CHECK(hexOf(r.credentials.encode()) == goldens[i].hex);
    }
    std::string a5;
    for (int i = 0; i < 32; i++)
    {
        a5 += "a5";
    }
    const CredentialsResult maxKey = parseCoreCredentials("2147483647:4:" + a5);
    REQUIRE(maxKey.ok());
    CHECK(hexOf(maxKey.credentials.encode()) == "0104ffffff7f" + a5);
}

TEST_CASE("a timeout large enough to overflow now + timeout is refused")
{
    // Was RED: validate() bounds every timeout at MAX_TIMEOUT_NS (1 h).
    ClientSettings s;
    s.ingressEndpoints = "0=10.0.0.1:9302";
    s.responseChannel = "aeron:udp?endpoint=10.0.0.9:0";
    s.credentials = { 1 };
    REQUIRE(validate(s).empty());
    s.messageTimeoutNs = INT64_MAX;
    CHECK_FALSE(validate(s).empty());
    s.messageTimeoutNs = 5'000'000'000LL;
    s.newLeaderTimeoutNs = INT64_MAX;
    CHECK_FALSE(validate(s).empty());
    s.newLeaderTimeoutNs = 0;
    s.connectBackoffMaxNs = INT64_MAX;
    CHECK_FALSE(validate(s).empty());
    s.connectBackoffMaxNs = MAX_TIMEOUT_NS;
    CHECK(validate(s).empty());
    s.keepAliveRetryIntervalNs = MAX_TIMEOUT_NS + 1;
    CHECK_FALSE(validate(s).empty());
}

TEST_CASE("ME journal reader credential: required, GATEWAY only, the 38-byte frame, never echoed")
{
    const std::string secret = "0123456789abcdeffedcba98765432100123456789abcdeffedcba9876543210";
    const CredentialsResult ok = parseMeJournalReaderCredential(("11:GATEWAY:" + secret).c_str());
    REQUIRE(ok.ok());
    const std::vector<std::uint8_t> frame = ok.credentials.encode();
    REQUIRE(frame.size() == 38);
    CHECK(frame[0] == 1);
    CHECK(frame[1] == 1);
    CHECK(frame[2] == 11);
    CHECK(frame[6] == 0x01);
    CHECK(frame[37] == 0x10);
    CHECK(parseMeJournalReaderCredential(("11:1:" + secret).c_str()).ok());

    const struct
    {
        const char *spec;
        const char *needle;
    } refused[] = {
        { nullptr, "ME_JOURNAL_READER_CREDENTIAL is required (no default)" },
        { " ", "ME_JOURNAL_READER_CREDENTIAL is required (no default)" },
        { "11:BRIDGE:0123456789abcdeffedcba98765432100123456789abcdeffedcba9876543210",
          "ME_JOURNAL_READER_CREDENTIAL (keyId 11) is a BRIDGE credential; the ME journal archive admits only GATEWAY" },
        { "11:FORWARDER:0123456789abcdeffedcba98765432100123456789abcdeffedcba9876543210", "is a FORWARDER credential" },
        { "11:REPLICA:0123456789abcdeffedcba98765432100123456789abcdeffedcba9876543210", "field 2 (session class)" },
        { "0123456789abcdeffedcba98765432100123456789abcdeffedcba9876543210:GATEWAY:11", "field 1 (keyId)" },
        { "11:GATEWAY:0123", "field 3 (secret) must be exactly 64 hex chars" },
        // the first 31 bytes parse before the bad pair: the refused result must not keep them
        { "11:GATEWAY:0123456789abcdeffedcba98765432100123456789abcdeffedcba98765432zz", "field 3 (secret) is not hex" },
    };
    for (const auto &r : refused)
    {
        CAPTURE(r.needle);
        const CredentialsResult result = parseMeJournalReaderCredential(r.spec);
        CHECK_FALSE(result.ok());
        CHECK(result.error.find(r.needle) != std::string::npos);
        CHECK(result.error.find("0123456789abcdef") == std::string::npos);
        CHECK(result.error.find("fedcba98") == std::string::npos);
        CHECK(result.credentials.secret == CoreCredentials{}.secret); // a refused result keeps no secret
    }
}
