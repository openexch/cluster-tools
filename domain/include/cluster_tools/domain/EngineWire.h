#ifndef CLUSTER_TOOLS_DOMAIN_ENGINE_WIRE_H
#define CLUSTER_TOOLS_DOMAIN_ENGINE_WIRE_H

#include <cstddef>
#include <cstdint>
#include <cstring>

// The schema version a frame to an engine names in its header. An engine drops every frame above the version it has
// recorded, so a sender never stamps the newest version it was built with: it stamps what the engine writes itself.
//
//   MoneyWire / OrderWire   a version of the core's money schema or the match engine's order schema. Two types, so a
//                           version read from one engine cannot stamp a frame to the other. No default: every encoder
//                           is told which version to stamp.
//   LinkWire                the version of one connection: the one in the header of the last frame the engine sent on
//                           it, and the generation's lowest until the first one arrives. It is kept under the
//                           connection's number (ClusterClient::sessionEpoch), so a new connection starts at the lowest.
//   wrapFrame               wrapAndApplyHeader of a generated encoder with the version given by the caller.
//
// Pure: no generated codec is included here.

namespace cluster_tools { namespace domain {

template<std::uint16_t SchemaId>
struct WireVersion
{
    static constexpr std::uint16_t SCHEMA_ID = SchemaId;

    explicit constexpr WireVersion(std::uint16_t v) noexcept : value(v) {}
    friend constexpr bool operator==(WireVersion a, WireVersion b) noexcept { return a.value == b.value; }

    std::uint16_t value;
};

using MoneyWire = WireVersion<2>;
using OrderWire = WireVersion<1>;

// The lowest version of this generation. An engine accepts it in every state, also before its genesis.
inline constexpr MoneyWire MONEY_WIRE_LOWEST{ 14 };
inline constexpr OrderWire ORDER_WIRE_LOWEST{ 14 };

template<typename Version>
class LinkWire
{
public:
    // `newest`: the newest version this build can read and encode.
    constexpr LinkWire(Version lowest, Version newest) noexcept : m_lowest(lowest), m_newest(newest), m_seen(lowest) {}

    // The header version of a frame of this engine's schema, received on `connection`. False when this build does not
    // know it: nothing is kept, and the owner refuses the frame.
    constexpr bool onFrame(std::uint64_t connection, std::uint16_t version) noexcept
    {
        if (version < m_lowest.value || version > m_newest.value)
        {
            return false;
        }
        m_connection = connection;
        m_seen = Version{ version };
        return true;
    }

    // What a frame offered on `connection` is stamped with.
    constexpr Version forConnection(std::uint64_t connection) const noexcept
    {
        return connection == m_connection ? m_seen : m_lowest;
    }

    constexpr Version newest() const noexcept { return m_newest; }

private:
    Version m_lowest;
    Version m_newest;
    Version m_seen;
    std::uint64_t m_connection = 0;
};

// The block and the fields stay those of this build's schema: a message that grows in a later version needs an encoder
// for each version it can be stamped with.
template<typename Message, typename Version>
Message &wrapFrame(Message &message, char *buffer, std::size_t capacity, Version version)
{
    static_assert(Message::sbeSchemaId() == Version::SCHEMA_ID, "a version of the other engine's schema");
    message.wrapAndApplyHeader(buffer, 0, capacity);
    const unsigned char le[2] = { static_cast<unsigned char>(version.value & 0xff), static_cast<unsigned char>(version.value >> 8) };
    std::memcpy(buffer + 6, le, sizeof(le)); // MessageHeader: blockLength, templateId, schemaId, version
    return message;
}

}}

#endif
