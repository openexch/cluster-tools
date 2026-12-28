#ifndef CLUSTER_TOOLS_APP_GENESIS_JSON_FIELDS_H
#define CLUSTER_TOOLS_APP_GENESIS_JSON_FIELDS_H

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "genesis/Json.h"

namespace cluster_tools { namespace app { namespace genesis { namespace json {

// One object's fields: every read is required and range-checked; unknown keys are reported by finish().
class Fields
{
public:
    Fields(const Value &object, std::string where, std::vector<std::string> &errors) :
        m_object(object), m_where(std::move(where)), m_errors(errors)
    {
    }

    bool isObject()
    {
        if (Value::Kind::OBJECT != m_object.kind)
        {
            error(m_where + " must be an object, got " + json::kindName(m_object.kind));
            return false;
        }
        return true;
    }

    const Value *take(const char *key, bool required)
    {
        m_known.insert(key);
        const Value *v = m_object.find(key);
        if (nullptr == v && required)
        {
            error(m_where + "." + key + " is required");
        }
        return v;
    }

    std::int64_t integer(const char *key, std::int64_t min, std::int64_t max)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return 0;
        }
        if (Value::Kind::INT != v->kind)
        {
            error(m_where + "." + key + " must be an integer, got " + json::kindName(v->kind));
            return 0;
        }
        if (v->integer < min || v->integer > max)
        {
            error(m_where + "." + key + " must be in [" + std::to_string(min) + ", " + std::to_string(max) + "], got " +
                std::to_string(v->integer));
            return 0;
        }
        return v->integer;
    }

    std::string text(const char *key)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return {};
        }
        if (Value::Kind::STRING != v->kind)
        {
            error(m_where + "." + key + " must be a string, got " + json::kindName(v->kind));
            return {};
        }
        return v->text;
    }

    const Value *array(const char *key)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return nullptr;
        }
        if (Value::Kind::ARRAY != v->kind)
        {
            error(m_where + "." + key + " must be an array, got " + json::kindName(v->kind));
            return nullptr;
        }
        return v;
    }

    const Value *object(const char *key)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return nullptr;
        }
        if (Value::Kind::OBJECT != v->kind)
        {
            error(m_where + "." + key + " must be an object, got " + json::kindName(v->kind));
            return nullptr;
        }
        return v;
    }

    void finish()
    {
        for (const auto &member : m_object.members)
        {
            if (0 == m_known.count(member.first))
            {
                error(m_where + " has an unknown key \"" + member.first + "\"");
            }
        }
    }

    void error(const std::string &text) { m_errors.push_back(text); }
    const std::string &where() const { return m_where; }

private:
    const Value &m_object;
    std::string m_where;
    std::vector<std::string> &m_errors;
    std::set<std::string> m_known;
};

}}}}

#endif
