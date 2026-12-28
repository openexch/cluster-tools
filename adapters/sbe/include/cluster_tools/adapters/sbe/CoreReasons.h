#ifndef CLUSTER_TOOLS_ADAPTERS_SBE_CORE_REASONS_H
#define CLUSTER_TOOLS_ADAPTERS_SBE_CORE_REASONS_H

#include <cstdint>
#include <string>

// The core's refusal reasons (CoreRejectReason: OrderReject.reason, AdminAck.reason) as an operator reads them. The names
// are the money schema's; a number this build does not know is "unknown N". Builds a string: not for a hot path.

namespace cluster_tools { namespace sbe_adapter {

// The core is paused: a new command is refused and nothing of it is recorded. It works again after the pause.
extern const std::uint8_t CORE_REJECT_EXCHANGE_HELD;
// The core is closed for good: no command is taken any more.
extern const std::uint8_t CORE_REJECT_EXCHANGE_SEALED;

std::string coreRejectReasonName(std::uint8_t raw);

}}

#endif
