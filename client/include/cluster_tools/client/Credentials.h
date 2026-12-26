#ifndef CLUSTER_TOOLS_CLIENT_CREDENTIALS_H
#define CLUSTER_TOOLS_CLIENT_CREDENTIALS_H

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Core credentials v1, byte-compatible with core
// com.openexchange.core.auth.CoreCredentials: [u8 version=1][u8 class][i32 keyId LE]
// [32 bytes secret] = 38 bytes; spec string "keyId:class:secretHex" with the class by name
// (case-insensitive) or numeric code; env CORE_AUTH_CREDENTIAL. Strict, pure.

namespace cluster_tools { namespace client {

enum class SessionClass : std::uint8_t
{
    UNSET = 0,
    GATEWAY = 1,
    FORWARDER = 2,
    BRIDGE = 3,
    ADMIN = 4,
    TOOL = 5,
    TREASURY = 6,
    // 7 is REPLICA: no program built from this repository opens such a session, so the parser refuses it
    PRICE = 8,
    PROJECTOR = 9,
};

const char *nameOf(SessionClass sessionClass) noexcept;

struct CoreCredentials
{
    static constexpr std::uint8_t VERSION = 1;
    static constexpr std::size_t SECRET_LENGTH = 32;
    static constexpr std::size_t ENCODED_LENGTH = 1 + 1 + 4 + SECRET_LENGTH;
    static constexpr const char *ENV = "CORE_AUTH_CREDENTIAL";

    SessionClass sessionClass = SessionClass::UNSET;
    std::int32_t keyId = 0;
    std::array<std::uint8_t, SECRET_LENGTH> secret{};

    std::vector<std::uint8_t> encode() const;
};

struct CredentialsResult
{
    CoreCredentials credentials;
    std::string error; // empty on success
    bool ok() const { return error.empty(); }
};

CredentialsResult parseCoreCredentials(std::string_view spec);

// Reads the spec from the environment variable (default CORE_AUTH_CREDENTIAL) and, when
// requiredClass is not UNSET, asserts the class (a FORWARDER binary started with a BRIDGE key
// is a config error, refused at start like AeFeedClient does). Missing or empty = error.
CredentialsResult credentialsFromEnvironment(
    SessionClass requiredClass, const char *variable = CoreCredentials::ENV);

// The reader credential of the ME settlement journal archive: keyId:GATEWAY:secretHex, a GATEWAY key of the ME
// members' ME_AUTH_KEYS that each member names in SETTLEMENT_JOURNAL_READER_KEY_IDS. Presented as the archive
// connect request's credentials (the same 38-byte frame). Required by every ME journal reader, no default.
inline constexpr const char *ME_JOURNAL_READER_CREDENTIAL_ENV = "ME_JOURNAL_READER_CREDENTIAL";
inline constexpr SessionClass ME_JOURNAL_READER_CLASS = SessionClass::GATEWAY;

// `raw` is the setting's value (nullptr = unset). Unset, empty, malformed or another class than GATEWAY is an
// error naming ME_JOURNAL_READER_CREDENTIAL; no message carries any byte of the value.
CredentialsResult parseMeJournalReaderCredential(const char *raw);

}}

#endif
