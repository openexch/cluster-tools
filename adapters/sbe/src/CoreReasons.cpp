#include "cluster_tools/adapters/sbe/CoreReasons.h"

#include <exception>

#include "cluster_tools/domain/CoreNames.h"

#include "com_openexchange_core_infrastructure_generated/CoreRejectReason.h"

namespace cluster_tools { namespace sbe_adapter {

namespace money = com::openexchange::core::infrastructure::generated;

constinit const std::uint8_t CORE_REJECT_EXCHANGE_HELD = static_cast<std::uint8_t>(money::CoreRejectReason::EXCHANGE_HELD);
constinit const std::uint8_t CORE_REJECT_EXCHANGE_SEALED = static_cast<std::uint8_t>(money::CoreRejectReason::EXCHANGE_SEALED);

std::string coreRejectReasonName(std::uint8_t raw)
{
    try
    {
        return money::CoreRejectReason::c_str(money::CoreRejectReason::get(raw));
    }
    catch (const std::exception &)
    {
        return domain::core_names::unknownCode(raw);
    }
}

}}
