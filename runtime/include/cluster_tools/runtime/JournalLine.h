#ifndef CLUSTER_TOOLS_RUNTIME_JOURNAL_LINE_H
#define CLUSTER_TOOLS_RUNTIME_JOURNAL_LINE_H

#include <cstdint>
#include <string>
#include <string_view>

// JournalLine - how a line of a process looks when its stream is the systemd journal. The journal keeps the time and
// the priority of a line itself, so the line carries neither: it starts with the sd-daemon prefix "<p>", which systemd
// takes off and stores as PRIORITY, and one message is one journal entry. Anywhere else (a terminal, a test, a
// container) a line is written exactly as its caller formatted it. Pure POSIX.

namespace cluster_tools { namespace runtime {

// The syslog priorities the processes use.
enum class Priority : std::uint8_t
{
    CRITICAL = 2,
    ERROR = 3,
    WARNING = 4,
    INFO = 6
};

// True when `fd` is the journal: JOURNAL_STREAM is set and names the device and inode of `fd`. The variable alone is
// not enough: a child process inherits it, also when its own stream goes somewhere else.
bool journalStream(int fd) noexcept;

// `text` as one journal entry: "<p>", the text, a newline. A line break inside the text becomes "; " (a line that only
// holds a caret marker is dropped), since every line would be an entry of its own.
std::string journalLine(Priority priority, std::string_view text);

// One message on stderr: journalLine() when stderr is the journal, else the formatted text unchanged (the caller's
// format ends with the newline). Not for a duty thread.
void stderrLine(Priority priority, const char *format, ...) __attribute__((format(printf, 2, 3)));

}}

#endif
