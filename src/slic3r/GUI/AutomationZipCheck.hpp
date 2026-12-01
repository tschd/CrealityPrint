// creality-mcp automation API: the post_process check of a 3MF (open item #11).
// Header only, with no wx and no boost, so a host test can compile it.
//
// The check reads every zip entry. It changes each name to forward slashes and to
// lower case, because miniz finds a name without case and a loader can see either
// spelling. It refuses a 3MF when:
//   - two or more entries map to metadata/project_settings.config;
//   - the project config is not one JSON object with unique keys, or sets a
//     post_process script;
//   - another settings entry (metadata/*.config, or an embedded-preset name with
//     any suffix) sets a post_process script, or cannot be read as
//     strict JSON with unique keys, DTD-free XML, or comment and `key = value` lines.
// An entry that is not UTF-8 counts as unreadable. An unread file is not a checked
// file, so each path that cannot decide refuses.
#pragma once

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace zipcheck {

using json = nlohmann::json;

inline std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// Entry name as a loader that ignores case and accepts backslashes reads it.
inline std::string norm_entry(std::string name)
{
    std::replace(name.begin(), name.end(), '\\', '/');
    const size_t start = name.find_first_not_of('/');
    return lower(start == std::string::npos ? std::string() : name.substr(start));
}

inline bool ends_with(const std::string& s, const std::string& tail)
{
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

inline bool valid_utf8(const std::string& s)
{
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = s[i];
        size_t              n = 0;
        if (c == 0)
            return false;
        if (c < 0x80) n = 0;
        else if ((c & 0xE0) == 0xC0 && c >= 0xC2) n = 1;
        else if ((c & 0xF0) == 0xE0) n = 2;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4) n = 3;
        else return false;
        for (size_t k = 1; k <= n; ++k)
            if (i + k >= s.size() || (static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80)
                return false;
        i += n + 1;
    }
    return true;
}

inline bool scripted(const json& v)
{
    if (v.is_string())
        return !v.get<std::string>().empty();
    if (v.is_array())
        for (const json& line : v)
            if (line.is_string() && !line.get<std::string>().empty())
                return true;
    return false;
}

inline std::string trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos)
        return std::string();
    const size_t b = s.find_last_not_of(" \t\r");
    return s.substr(a, b - a + 1);
}

// Strict JSON with unique keys (compared without case) in each object. False when
// the text is not such JSON; dup is set when a key repeats.
inline bool parse_json_unique(const std::string& text, json& out, bool& dup)
{
    dup = false;
    std::vector<std::set<std::string>> keys;
    json::parser_callback_t cb = [&](int /*depth*/, json::parse_event_t event, json& parsed) {
        if (event == json::parse_event_t::object_start)
            keys.emplace_back();
        else if (event == json::parse_event_t::object_end && !keys.empty())
            keys.pop_back();
        else if (event == json::parse_event_t::key && !keys.empty() && parsed.is_string())
            if (!keys.back().insert(lower(parsed.get<std::string>())).second)
                dup = true;
        return true;
    };
    out = json::parse(text, cb, false);
    return !out.is_discarded() && !dup;
}

inline bool json_scripted(const json& node)
{
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it)
            if ((lower(it.key()) == "post_process" && scripted(it.value())) || json_scripted(it.value()))
                return true;
    } else if (node.is_array()) {
        for (const json& v : node)
            if (json_scripted(v))
                return true;
    }
    return false;
}

// XML text with the 5 predefined entities and the character references expanded.
// False for a reference it cannot expand.
inline bool expand_xml_refs(const std::string& in, std::string& out)
{
    out.clear();
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '&') {
            out += in[i];
            continue;
        }
        const size_t semi = in.find(';', i);
        if (semi == std::string::npos || semi - i > 12)
            return false;
        const std::string ref = in.substr(i + 1, semi - i - 1);
        if (ref == "amp") out += '&';
        else if (ref == "lt") out += '<';
        else if (ref == "gt") out += '>';
        else if (ref == "quot") out += '"';
        else if (ref == "apos") out += '\'';
        else if (ref.size() > 1 && ref[0] == '#') {
            const bool  hex  = ref[1] == 'x' || ref[1] == 'X';
            std::string num  = ref.substr(hex ? 2 : 1);
            if (num.empty() || num.find_first_not_of(hex ? "0123456789abcdefABCDEF" : "0123456789") != std::string::npos)
                return false;
            const unsigned long cp = std::stoul(num, nullptr, hex ? 16 : 10);
            // Only the ASCII range matters for the key; any other code point stays a marker.
            out += cp < 0x80 ? char(cp) : '?';
        } else
            return false;
        i = semi;
    }
    return true;
}

// True when a non-project metadata/*.config sets post_process, or cannot be read.
inline bool other_config_scripted(const std::string& raw)
{
    std::string text = raw;
    if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0)
        text = text.substr(3);
    if (!valid_utf8(text))
        return true;
    json doc;
    bool dup = false;
    if (parse_json_unique(text, doc, dup))
        return json_scripted(doc);
    if (dup)
        return true;
    const std::string body = trim(text);
    if (!body.empty() && body[0] == '<') {
        std::string no_cdata = text;
        for (size_t p; (p = no_cdata.find("<![CDATA[")) != std::string::npos;)
            no_cdata.erase(p, 9);
        if (no_cdata.find("<!") != std::string::npos)
            return true; // a DTD could define entities
        std::string expanded;
        if (!expand_xml_refs(text, expanded))
            return true;
        // No real XML config names post_process (15 files, 2026-12-01): any mention refuses.
        return lower(expanded).find("post_process") != std::string::npos;
    }
    int    seen  = 0;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = trim(text.substr(start, end - start));
        start                  = end + 1;
        if (line.empty())
            continue;
        const size_t      first = line.find_first_not_of(";# \t");
        const std::string rest  = first == std::string::npos ? std::string() : line.substr(first);
        const size_t      eq    = rest.find('=');
        if (eq == std::string::npos) {
            if (line[0] == ';' || line[0] == '#')
                continue; // a plain comment
            return true;  // no comment and no key = value
        }
        if (lower(trim(rest.substr(0, eq))) == "post_process") {
            ++seen;
            if (seen > 1 || !trim(rest.substr(eq + 1)).empty())
                return true;
        }
    }
    return false;
}

// An entry the loader can read as settings: each metadata/*.config, and each name
// with an embedded-preset prefix, whatever its suffix (bbs_3mf.cpp:2571-2583 match
// the prefix only).
inline bool settings_entry(const std::string& name)
{
    static const char* const prefixes[] = {"metadata/print_setting_", "metadata/process_settings_",
                                           "metadata/filament_settings_", "metadata/machine_settings_"};
    if (name.compare(0, 9, "metadata/") != 0)
        return false;
    if (ends_with(name, ".config"))
        return true;
    for (const char* p : prefixes)
        if (name.compare(0, std::strlen(p), p) == 0)
            return true;
    return false;
}

// Runs the check on an open zip reader. Returns false and sets why.
inline bool configs_safe(mz_zip_archive& zip, std::string& why)
{
    const std::string     project = "metadata/project_settings.config";
    std::vector<std::string> projects;
    const mz_uint         count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            why = "The 3MF has an entry that cannot be read.";
            return false;
        }
        const std::string name = norm_entry(stat.m_filename);
        if (!settings_entry(name))
            continue;
        size_t size = 0;
        void*  data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        if (data == nullptr) {
            why = "The 3MF has a settings entry that cannot be read.";
            return false;
        }
        std::string raw(static_cast<const char*>(data), size);
        mz_free(data);
        if (name == project)
            projects.push_back(std::move(raw));
        else if (other_config_scripted(raw)) {
            why = "The 3MF entry " + name + " sets post_process or cannot be read. Save the 3MF again in CrealityPrint.";
            return false;
        }
    }
    if (projects.size() > 1) {
        why = "The 3MF has " + std::to_string(projects.size()) + " project settings entries. Save it again in CrealityPrint.";
        return false;
    }
    if (projects.empty())
        return true;
    json config;
    bool dup = false;
    if (!parse_json_unique(projects[0], config, dup) || !config.is_object()) {
        why = "The project settings of the 3MF are not JSON with unique keys.";
        return false;
    }
    for (auto it = config.begin(); it != config.end(); ++it)
        if (lower(it.key()) == "post_process" && scripted(it.value())) {
            why = "The 3MF has a post_process script. Remove it before the load.";
            return false;
        }
    return true;
}

}}} // namespace Slic3r::GUI::zipcheck
