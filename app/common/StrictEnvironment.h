#ifndef CLUSTER_TOOLS_APP_COMMON_STRICT_ENVIRONMENT_H
#define CLUSTER_TOOLS_APP_COMMON_STRICT_ENVIRONMENT_H

#include <algorithm>
#include <string>
#include <vector>

#include "common/RetiredSettings.h"

// StrictEnvironment - every variable under a process's own prefix (BRIDGE_ for ct-bridge, FWD_ for ct-forwarder,
// GENESIS_ for ct-genesis) must be one the process reads. Anything else under the prefix (a typo, a setting of another
// build, a name from an older release) refuses the start (exit 78) with one line naming the variable; it is never
// ignored. Adding a setting is a deliberate act: its name goes into the process's key list, with a test.
// A retired name (RetiredSettings.h) is left to its own refusal line, which names the replacement.

namespace cluster_tools { namespace app { namespace common {

// The names of the process environment (`environ`), the part before the first '='.
inline std::vector<std::string> environmentNames(char **envp)
{
    std::vector<std::string> names;
    for (char **entry = envp; nullptr != entry && nullptr != *entry; ++entry)
    {
        const std::string text(*entry);
        names.push_back(text.substr(0, text.find('=')));
    }
    return names;
}

inline bool isRetiredSetting(const std::string &name)
{
    for (const RetiredSetting &s : RETIRED_SETTINGS)
    {
        if (name == s.retired)
        {
            return true;
        }
    }
    return false;
}

// One refusal line per variable that starts with one of `prefixes` and is not in `known`, sorted by name.
inline std::vector<std::string> unknownSettingRefusals(const std::vector<std::string> &names,
    const std::vector<std::string> &prefixes, const std::vector<std::string> &known, const std::string &process)
{
    std::vector<std::string> unknown;
    for (const std::string &name : names)
    {
        const bool owned = std::any_of(prefixes.begin(), prefixes.end(),
            [&](const std::string &prefix) { return 0 == name.compare(0, prefix.size(), prefix); });
        if (owned && std::find(known.begin(), known.end(), name) == known.end() && !isRetiredSetting(name))
        {
            unknown.push_back(name);
        }
    }
    std::sort(unknown.begin(), unknown.end());
    unknown.erase(std::unique(unknown.begin(), unknown.end()), unknown.end());
    std::vector<std::string> lines;
    for (const std::string &name : unknown)
    {
        lines.push_back("the environment variable " + name + " is not a " + process +
            " setting (a typo, or a name this build does not read): remove or rename it");
    }
    return lines;
}

}}}

#endif
