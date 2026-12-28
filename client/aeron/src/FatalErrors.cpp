#include "cluster_tools/client/aeron/FatalErrors.h"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <typeinfo>
#include <utility>

#include <Aeron.h>
#include "aeron_client_error.h"

#include "cluster_tools/runtime/JournalLine.h"
#include "cluster_tools/runtime/Supervisor.h"

namespace cluster_tools { namespace client { namespace aeron_transport {

bool isFatalAeronError(const std::exception &error) noexcept
{
    if (nullptr != dynamic_cast<const ::aeron::util::DriverTimeoutException *>(&error) ||
        nullptr != dynamic_cast<const ::aeron::util::ClientTimeoutException *>(&error) ||
        nullptr != dynamic_cast<const ::aeron::util::ConductorServiceTimeoutException *>(&error))
    {
        return true;
    }
    if (const auto *sourced = dynamic_cast<const ::aeron::util::SourcedException *>(&error))
    {
        // The C client conductor reports its timeouts with POSITIVE codes
        // (aeron_client_conductor.c: AERON_CLIENT_ERROR_DRIVER_TIMEOUT = 1000, ...) while the
        // cpp_wrapper maps only the NEGATED codes to DriverTimeoutException & co.
        // (util/Exceptions.h AERON_MAP_TO_SOURCED_EXCEPTION_AND_THROW), so a real driver death
        // arrives as a plain AeronException of category ERROR carrying code 1000. Classify by
        // the code, either sign. Found by it/run-it.sh fatal-exit: the type check alone let a
        // dead driver leave a live, idle process (the 2026-08-12 zombie shape).
        const std::int32_t code = sourced->errorCode() < 0 ? -sourced->errorCode() : sourced->errorCode();
        if (AERON_CLIENT_ERROR_DRIVER_TIMEOUT == code || AERON_CLIENT_ERROR_CLIENT_TIMEOUT == code ||
            AERON_CLIENT_ERROR_CONDUCTOR_SERVICE_TIMEOUT == code)
        {
            return true;
        }
        return ::aeron::util::ExceptionCategory::EXCEPTION_CATEGORY_FATAL == sourced->category();
    }
    return false;
}

bool isTransientRegistrationError(const std::exception &error) noexcept
{
    const auto *sourced = dynamic_cast<const ::aeron::util::SourcedException *>(&error);
    if (nullptr == sourced)
    {
        return false;
    }
    const std::int32_t code = sourced->errorCode() < 0 ? -sourced->errorCode() : sourced->errorCode();
    return AERON_ERROR_CODE_RESOURCE_TEMPORARILY_UNAVAILABLE == code;
}

AeronFatalMonitor::AeronFatalMonitor() : AeronFatalMonitor(&AeronFatalMonitor::exitProcess)
{
}

AeronFatalMonitor::AeronFatalMonitor(FatalAction action) :
    m_action(std::move(action)),
    m_repeated([](runtime::Priority priority, const std::string &text) {
        runtime::stderrLine(priority, "aeron client error (non-fatal): %s\n", text.c_str());
    })
{
}

AeronFatalMonitor::~AeronFatalMonitor()
{
    printOpenCounts();
}

void AeronFatalMonitor::printOpenCounts()
{
    m_repeated.printOpenCounts([](runtime::Priority priority, const std::string &text) {
        const std::string line = "aeron client error (non-fatal): " + text + "\n";
        runtime::NonBlockingLogWriter(STDERR_FILENO).write(priority, line.data(), line.size());
    });
}

void AeronFatalMonitor::exitProcess(const std::string &message)
{
    runtime::stderrLine(runtime::Priority::CRITICAL, "FATAL aeron client error, exiting %d: %s\n", FATAL_EXIT_CODE, message.c_str());
    std::fflush(stderr);
    std::_Exit(FATAL_EXIT_CODE);
}

void AeronFatalMonitor::onError(const std::exception &error)
{
    const std::uint64_t number = m_errors.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        m_lastError = error.what();
    }
    if (isFatalAeronError(error))
    {
        fatal(error.what());
        return;
    }
    const auto *sourced = dynamic_cast<const ::aeron::util::SourcedException *>(&error);
    m_repeated.onError(number, typeid(error).name(), nullptr == sourced ? "" : sourced->where(), error.what());
}

void AeronFatalMonitor::onClientClosed()
{
    if (!m_deliberateClose.load(std::memory_order_acquire))
    {
        fatal("aeron client closed without the owner closing it");
    }
}

void AeronFatalMonitor::beginDeliberateClose()
{
    m_deliberateClose.store(true, std::memory_order_release);
    printOpenCounts();
}

std::string AeronFatalMonitor::fatalMessage() const
{
    std::lock_guard<std::mutex> guard(m_lock);
    return m_fatalMessage;
}

std::string AeronFatalMonitor::lastError() const
{
    std::lock_guard<std::mutex> guard(m_lock);
    return m_lastError;
}

void AeronFatalMonitor::fatal(const std::string &message)
{
    {
        std::lock_guard<std::mutex> guard(m_lock);
        if (m_fatalMessage.empty())
        {
            m_fatalMessage = message;
        }
    }
    const bool first = !m_fatal.exchange(true, std::memory_order_acq_rel);
    if (first && m_action)
    {
        printOpenCounts();
        m_action(message);
    }
}

std::shared_ptr<::aeron::Aeron> connectAeron(
    const AeronClientOptions &options, std::shared_ptr<AeronFatalMonitor> monitor)
{
    if (!monitor)
    {
        throw std::invalid_argument("connectAeron: a fatal monitor is required");
    }
    ::aeron::Context context;
    if (!options.aeronDir.empty())
    {
        context.aeronDir(options.aeronDir);
    }
    context.clientName(options.clientName);
    context.mediaDriverTimeout(static_cast<long>(options.driverTimeoutMs));
    context.errorHandler([monitor](const std::exception &error) { monitor->onError(error); });
    context.closeClientHandler([monitor]() { monitor->onClientClosed(); });
    return ::aeron::Aeron::connect(context);
}

}}}
