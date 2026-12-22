#include "cluster_tools/runtime/JournalLine.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cluster_tools { namespace runtime {

bool journalStream(int fd) noexcept
{
    const char *named = std::getenv("JOURNAL_STREAM"); // "<device>:<inode>", decimal
    struct stat st{};
    if (nullptr == named || 0 != ::fstat(fd, &st))
    {
        return false;
    }
    char actual[48];
    std::snprintf(actual, sizeof(actual), "%llu:%llu", static_cast<unsigned long long>(st.st_dev),
        static_cast<unsigned long long>(st.st_ino));
    return 0 == std::strcmp(named, actual);
}

std::string journalLine(Priority priority, std::string_view text)
{
    std::string out = "<" + std::to_string(static_cast<int>(priority)) + ">";
    bool first = true;
    while (!text.empty())
    {
        const std::size_t end = text.find('\n');
        std::string_view part = text.substr(0, end);
        text.remove_prefix(std::string_view::npos == end ? text.size() : end + 1);
        if (!first)
        {
            const std::size_t start = part.find_first_not_of(" \t");
            part.remove_prefix(std::string_view::npos == start ? part.size() : start);
            if (part.empty() || "^" == part)
            {
                continue;
            }
            out += "; ";
        }
        out += part;
        first = false;
    }
    out += '\n';
    return out;
}

void stderrLine(Priority priority, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    if (!journalStream(STDERR_FILENO))
    {
        std::vfprintf(stderr, format, args);
        va_end(args);
        return;
    }
    va_list measure;
    va_copy(measure, args);
    const int length = std::vsnprintf(nullptr, 0, format, measure);
    va_end(measure);
    if (length >= 0)
    {
        std::string text(static_cast<std::size_t>(length) + 1, '\0');
        std::vsnprintf(text.data(), text.size(), format, args);
        text.pop_back();
        const std::string line = journalLine(priority, text);
        std::fwrite(line.data(), 1, line.size(), stderr);
    }
    va_end(args);
}

}}
