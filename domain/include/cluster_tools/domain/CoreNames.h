#ifndef CLUSTER_TOOLS_DOMAIN_CORE_NAMES_H
#define CLUSTER_TOOLS_DOMAIN_CORE_NAMES_H

#include <cstdint>
#include <string>

// The core's gate and halt codes as an operator reads them, from the raw wire bytes (money schema 15: GateState,
// GateReasons, HaltedBy, FeedHaltReason). A code this build does not know is named "unknown N": it never reads as OPEN,
// as NONE or as a known code. adapters/sbe/tests/CodecLayoutTest.cpp compares every name with the generated enums.
// These build strings: not for a hot path.

namespace cluster_tools { namespace domain { namespace core_names {

inline constexpr std::uint8_t GATE_OPEN = 0;
inline constexpr std::uint8_t GATE_SUSPENDED = 1;

inline std::string unknownCode(std::uint32_t code)
{
    return "unknown " + std::to_string(code);
}

inline std::string gateState(std::uint8_t raw)
{
    switch (raw)
    {
        case GATE_OPEN: return "OPEN";
        case GATE_SUSPENDED: return "SUSPENDED";
        default: return unknownCode(raw);
    }
}

// One reason of the GateReasons set (bit = code).
inline std::string gateReason(std::uint32_t bit)
{
    switch (bit)
    {
        case 0: return "ADMIN";
        case 1: return "RETENTION_BUDGET";
        case 2: return "BRIDGE_HALT";
        case 3: return "RECOVERY";
        case 4: return "ME_CAPACITY";
        case 5: return "GENESIS";
        case 6: return "APPLY_FAULT";
        case 7: return "ME_LEG_LIVE";
        case 8: return "ME_BEHAVIOR";
        case 9: return "START_CHECK";
        case 10: return "CORE_BEHIND";
        case 11: return "MATCH_BEHIND";
        case 12: return "BOOK_PENDING";
        case 13: return "NO_MATCHING";
        case 14: return "EXCHANGE_HELD";
        case 15: return "EXCHANGE_SEALED";
        case 16: return "CANCELS_ONLY";
        default: return unknownCode(bit);
    }
}

// The names of every bit set, in bit order, or "none".
inline std::string gateReasons(std::uint32_t reasons)
{
    std::string out;
    for (std::uint32_t bit = 0; bit < 32; ++bit)
    {
        if (0 != (reasons & (1u << bit)))
        {
            out += (out.empty() ? "" : ", ") + gateReason(bit);
        }
    }
    return out.empty() ? std::string("none") : out;
}

// Who halted a market (haltedBy of AdmissionState and of a market in CoreConfigReport).
inline std::string haltedBy(std::uint8_t raw)
{
    switch (raw)
    {
        case 0: return "NONE";
        case 1: return "OPERATOR";
        case 2: return "AUTOMATIC";
        default: return unknownCode(raw);
    }
}

inline std::string feedHaltReason(std::uint8_t raw)
{
    switch (raw)
    {
        case 0: return "NONE";
        case 1: return "GAP";
        case 2: return "EPOCH_MISMATCH";
        case 3: return "SOURCE_SCHEMA";
        case 4: return "SOURCE_UNBOUND";
        case 5: return "SETTLE_REFUSED";
        case 6: return "CORE_BEHIND";
        default: return unknownCode(raw);
    }
}

}}}

#endif
