#ifndef CLUSTER_TOOLS_ADAPTERS_SBE_EXACT_SHAPE_H
#define CLUSTER_TOOLS_ADAPTERS_SBE_EXACT_SHAPE_H

#include <cstddef>
#include <cstdint>

// ExactShape - the one structural rule every SBE frame the forwarder and the bridge read must pass: the header's block
// length equals the schema's block for the version this build speaks (the version is checked exactly by the caller,
// so the block is exact too), every repeating group states the schema's entry block, and the frame ends right after
// its last group (no trailing byte). A block one byte larger, an entry block one byte larger or one byte after the last
// group is a refusal, never "the SBE extension rule": this binary reads exactly one schema version.
//
// Flat messages only (a root block and up to two groups, no var data): that is every template the two processes read
// or ignore. Never reads outside [frame, frame + length); nothing throws or allocates.

namespace cluster_tools { namespace sbe_adapter {

inline constexpr std::size_t SBE_HEADER_LENGTH = 8;
inline constexpr std::size_t SBE_GROUP_HEADER_LENGTH = 4; // uint16 blockLength, uint16 numInGroup

struct ExactLayout
{
    std::uint16_t templateId = 0;
    std::uint16_t blockLength = 0;
    std::uint8_t groups = 0;
    std::uint16_t groupBlockLength[2] = { 0, 0 };
};

namespace exact_shape_detail {
inline std::uint16_t le16(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
}

// True when `frame` (message header included) has exactly `layout`'s shape. The caller has already checked the
// schema id and the version; the template id is checked here too.
inline bool exactShape(const std::uint8_t *frame, std::size_t length, const ExactLayout &layout) noexcept
{
    using exact_shape_detail::le16;
    if (nullptr == frame || length < SBE_HEADER_LENGTH || le16(frame + 2) != layout.templateId ||
        le16(frame) != layout.blockLength || layout.groups > 2)
    {
        return false;
    }
    std::size_t at = SBE_HEADER_LENGTH + layout.blockLength;
    for (unsigned g = 0; g < layout.groups; ++g)
    {
        if (at > length || length - at < SBE_GROUP_HEADER_LENGTH)
        {
            return false;
        }
        const std::uint16_t entryBlock = le16(frame + at);
        const std::size_t count = le16(frame + at + 2);
        if (entryBlock != layout.groupBlockLength[g])
        {
            return false;
        }
        at += SBE_GROUP_HEADER_LENGTH;
        const std::size_t entries = static_cast<std::size_t>(entryBlock) * count;
        if (entries > length - at)
        {
            return false;
        }
        at += entries;
    }
    return at == length;
}

}}

#endif
