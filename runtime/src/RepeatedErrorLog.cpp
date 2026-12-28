#include "cluster_tools/runtime/RepeatedErrorLog.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace cluster_tools { namespace runtime {

namespace {

constexpr std::size_t MAX_KEY_CHARS = 1000;
constexpr std::size_t MAX_LATEST_CHARS = 1000;
constexpr auto END_WAIT = std::chrono::milliseconds(200);
constexpr auto END_POLL = std::chrono::milliseconds(5);
constexpr std::int64_t NEVER = std::numeric_limits<std::int64_t>::max();

std::int64_t steadyNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Positions and ids differ every time: a run of digits counts as one '#'.
std::string withoutNumbers(std::string_view text)
{
    std::string out;
    bool number = false;
    for (const char c : text.substr(0, MAX_KEY_CHARS))
    {
        const bool digit = c >= '0' && c <= '9';
        if (!digit)
        {
            out += c;
        }
        else if (!number)
        {
            out += '#';
        }
        number = digit;
    }
    return out;
}

// The "[function, file" frames of an Aeron C client message.
void appendFrames(std::string &place, std::string_view message)
{
    std::size_t from = 0;
    for (std::size_t open; std::string_view::npos != (open = message.find('[', from)) && place.size() < MAX_KEY_CHARS; from = open + 1)
    {
        const std::string_view frame = message.substr(open, message.find(']', open) - open);
        const std::size_t colon = frame.rfind(':');
        if (std::string_view::npos != colon && std::string_view::npos != frame.find(", ") && frame.size() <= 200)
        {
            place += frame.substr(0, colon);
        }
    }
}

// On one line, whatever the message holds.
std::string oneLine(std::string_view text)
{
    std::string out(text.substr(0, MAX_LATEST_CHARS));
    std::replace_if(out.begin(), out.end(), [](char c) { return c < ' ' || c > '~'; }, ' ');
    return out;
}

}

struct RepeatedErrorLog::State
{
    struct Kind
    {
        std::string place;
        std::string text;
        bool shared = false; // every further text of its place
        std::uint64_t total = 1;
        std::uint64_t open = 0;
        std::int64_t countedFromNs = 0;
        std::uint64_t lastNumber = 0;
        std::uint64_t lastUse = 0;
        std::string latest;
    };

    Writer writer;
    NanoClock clock;
    bool ownThread = false;
    std::mutex lock;
    std::condition_variable closing;
    // all below: under the lock
    std::vector<Kind> kinds;
    std::uint64_t uses = 0;
    std::int64_t nextDueNs = NEVER;
    bool printing = false;
    bool closed = false;

    // The remembered kind; nullptr when it is a new one, which is remembered from now on.
    Kind *seen(std::string place, std::string text, std::int64_t nowNs)
    {
        std::size_t texts = 0;
        Kind *shared = nullptr;
        for (Kind &k : kinds)
        {
            if (k.place != place)
            {
                continue;
            }
            if (k.shared)
            {
                shared = &k;
            }
            else if (k.text == text)
            {
                return &k;
            }
            else
            {
                texts++;
            }
        }
        const bool full = texts >= MAX_TEXTS_PER_PLACE;
        if (full && nullptr != shared)
        {
            return shared;
        }
        if (kinds.size() >= MAX_KINDS)
        {
            const auto oldest = std::min_element(kinds.begin(), kinds.end(),
                [](const Kind &a, const Kind &b) { return a.lastUse < b.lastUse; });
            print(*oldest, nowNs, writer);
            kinds.erase(oldest);
        }
        Kind k;
        k.place = std::move(place);
        k.text = std::move(text);
        k.shared = full;
        k.lastUse = ++uses;
        kinds.push_back(std::move(k));
        return nullptr;
    }

    static void print(Kind &k, std::int64_t nowNs, const Writer &to)
    {
        if (0 == k.open)
        {
            return;
        }
        to(Priority::WARNING, "#" + std::to_string(k.lastNumber) + ": the same error " + std::to_string(k.open) +
            " more time(s) in " + std::to_string((nowNs - k.countedFromNs) / 1'000'000'000LL) + " s, " +
            std::to_string(k.total) + " in all; the latest: " + k.latest);
        k.open = 0;
    }

    void printDue(std::int64_t nowNs)
    {
        if (nowNs < nextDueNs)
        {
            return;
        }
        nextDueNs = NEVER;
        for (Kind &k : kinds)
        {
            if (k.open > 0 && nowNs - k.countedFromNs >= INTERVAL_NS)
            {
                print(k, nowNs, writer);
            }
            else if (k.open > 0)
            {
                nextDueNs = std::min(nextDueNs, k.countedFromNs + INTERVAL_NS);
            }
        }
    }

    // Runs while a count is open.
    static void printWhileOpen(const std::shared_ptr<State> &s)
    {
        std::unique_lock<std::mutex> guard(s->lock);
        while (!s->closed)
        {
            const std::int64_t nowNs = s->clock();
            s->printDue(nowNs);
            if (NEVER == s->nextDueNs)
            {
                break;
            }
            s->closing.wait_for(guard, std::chrono::nanoseconds(std::max<std::int64_t>(s->nextDueNs - nowNs, 1'000'000)));
        }
        s->printing = false;
    }
};

RepeatedErrorLog::RepeatedErrorLog(Writer writer) : RepeatedErrorLog(std::move(writer), &steadyNs, true)
{
}

RepeatedErrorLog::RepeatedErrorLog(Writer writer, NanoClock clock, bool ownThread) : m_state(std::make_shared<State>())
{
    m_state->writer = std::move(writer);
    m_state->clock = std::move(clock);
    m_state->ownThread = ownThread;
}

RepeatedErrorLog::~RepeatedErrorLog()
{
    std::lock_guard<std::mutex> guard(m_state->lock);
    m_state->closed = true;
    m_state->closing.notify_all();
}

void RepeatedErrorLog::onError(std::uint64_t number, std::string_view type, std::string_view where, std::string_view message)
{
    State &s = *m_state;
    std::string place(type);
    place.append("|").append(where);
    appendFrames(place, message);
    std::string text = withoutNumbers(message);

    std::lock_guard<std::mutex> guard(s.lock);
    const std::int64_t nowNs = s.clock();
    State::Kind *kind = s.seen(std::move(place), std::move(text), nowNs);
    if (nullptr == kind)
    {
        s.writer(Priority::WARNING, std::string(message));
    }
    else
    {
        kind->total++;
        kind->lastNumber = number;
        kind->lastUse = ++s.uses;
        kind->latest = oneLine(message);
        if (0 == kind->open++)
        {
            kind->countedFromNs = nowNs;
            s.nextDueNs = std::min(s.nextDueNs, nowNs + INTERVAL_NS);
        }
        if (s.ownThread && !s.printing)
        {
            try
            {
                std::thread([state = m_state] { State::printWhileOpen(state); }).detach();
                s.printing = true;
            }
            catch (const std::system_error &)
            {
                // no thread: the next error, or the end of the process, prints the count
            }
        }
    }
    s.printDue(nowNs);
}

void RepeatedErrorLog::printOpenCounts(const Writer &writer)
{
    State &s = *m_state;
    std::unique_lock<std::mutex> guard(s.lock, std::try_to_lock);
    for (auto waited = std::chrono::milliseconds(0); !guard.owns_lock(); waited += END_POLL)
    {
        if (waited >= END_WAIT)
        {
            return;
        }
        std::this_thread::sleep_for(END_POLL);
        static_cast<void>(guard.try_lock());
    }
    const std::int64_t nowNs = s.clock();
    for (State::Kind &k : s.kinds)
    {
        State::print(k, nowNs, writer ? writer : s.writer);
    }
}

}}
