// JournalLineTest (runtime.journal_line): a log line under the systemd journal ("<p>" and the text: no level word, no
// time) and the same line anywhere else, byte for byte what the caller formatted. The journal is stood in for by a
// file whose device and inode JOURNAL_STREAM names.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "cluster_tools/runtime/JournalLine.h"
#include "cluster_tools/runtime/Supervisor.h"

using namespace cluster_tools::runtime;

namespace {

// An unnamed file; named() points JOURNAL_STREAM at it.
class Stream
{
public:
    Stream() : m_file(std::tmpfile()) { REQUIRE(nullptr != m_file); }
    ~Stream()
    {
        ::unsetenv("JOURNAL_STREAM");
        std::fclose(m_file);
    }
    int fd() const { return ::fileno(m_file); }
    void named() const
    {
        struct stat st{};
        REQUIRE(0 == ::fstat(fd(), &st));
        ::setenv("JOURNAL_STREAM", (std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino)).c_str(), 1);
    }
    std::string text() const
    {
        std::string out(4096, '\0');
        const ssize_t n = ::pread(fd(), out.data(), out.size(), 0);
        out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        return out;
    }

private:
    std::FILE *m_file;
};

LogRecord record(LogLevel level, const char *text)
{
    LogRecord r;
    r.level = level;
    r.nowNs = 670'969'000'000LL;
    std::snprintf(r.text, sizeof(r.text), "%s", text);
    return r;
}

void writeEveryLevel(int fd)
{
    NonBlockingLogWriter writer(fd);
    writer(record(LogLevel::INFO, "attached"));
    writer(record(LogLevel::WARN, "source left"));
    writer(record(LogLevel::ERROR, "refused"));
    writer(record(LogLevel::CRITICAL, "halt"));
}

// Runs `body` with fd 2 on `stream`.
template<typename Body>
void onStderr(const Stream &stream, Body body)
{
    std::fflush(stderr);
    const int saved = ::dup(STDERR_FILENO);
    REQUIRE(saved >= 0);
    REQUIRE(STDERR_FILENO == ::dup2(stream.fd(), STDERR_FILENO));
    body();
    std::fflush(stderr);
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
}

const char *const PLAIN = "INFO [670969] attached\nWARN [670969] source left\nERROR [670969] refused\nCRITICAL [670969] halt\n";

}

TEST_CASE("JournalLineTest.aRecordUnderTheJournalHasItsPriorityAndNeitherLevelNorTime")
{
    const Stream journal;
    journal.named();
    writeEveryLevel(journal.fd());
    CHECK(journal.text() == "<6>attached\n<4>source left\n<3>refused\n<2>CRITICAL halt\n");
}

TEST_CASE("JournalLineTest.aRecordElsewhereIsUnchanged")
{
    const Stream out;
    ::unsetenv("JOURNAL_STREAM");
    writeEveryLevel(out.fd());
    CHECK(out.text() == PLAIN);
}

TEST_CASE("JournalLineTest.anInheritedVariableThatNamesAnotherStreamIsNotTheJournal")
{
    const Stream journal;
    const Stream out;
    journal.named();
    CHECK(journalStream(journal.fd()));
    CHECK(!journalStream(out.fd()));
    CHECK(!journalStream(-1));
    writeEveryLevel(out.fd());
    CHECK(out.text() == PLAIN);
    ::setenv("JOURNAL_STREAM", "", 1);
    CHECK(!journalStream(journal.fd()));
}

TEST_CASE("JournalLineTest.stderrLineAddsThePriorityOnlyUnderTheJournal")
{
    const auto body = [] {
        stderrLine(Priority::INFO, "ct-x: http listening on %s:%u\n", "127.0.0.1", 9100U);
        stderrLine(Priority::ERROR, "ct-x: %s (exit 78)\n", "bind refused");
    };
    const Stream out;
    ::unsetenv("JOURNAL_STREAM");
    onStderr(out, body);
    CHECK(out.text() == "ct-x: http listening on 127.0.0.1:9100\nct-x: bind refused (exit 78)\n");

    const Stream journal;
    journal.named();
    onStderr(journal, body);
    CHECK(journal.text() == "<6>ct-x: http listening on 127.0.0.1:9100\n<3>ct-x: bind refused (exit 78)\n");
}

TEST_CASE("JournalLineTest.oneMessageIsOneJournalEntry")
{
    CHECK(journalLine(Priority::WARNING, "ERROR:  no such relation\nLINE 1: SELECT 1 FROM x\n                      ^\n") ==
        "<4>ERROR:  no such relation; LINE 1: SELECT 1 FROM x\n");
    CHECK(journalLine(Priority::INFO, "no newline") == "<6>no newline\n");
    CHECK(journalLine(Priority::INFO, "") == "<6>\n");
}
