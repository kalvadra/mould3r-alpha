#pragma once
// ===========================================================================
// SourceLinks.h — the "links" a fixture, machine or machine part can carry:
// where to buy parts or find information (a supplier page, a datasheet, a
// build guide). Shown in Select Fixture / Select Machine's Links box.
//
// FILE FORM: one line per link, in the element's own section, in order:
//
//   link = Supplier page | https://example.com/vise
//   link = https://example.com/datasheet.pdf        (no label: the address shows)
//
// The value splits at its FIRST '|': the label before it, the address after
// (so an address may itself contain '|'). A label can't hold '|' — Format
// turns one into '/'. A line with no address (a blank template line) is
// skipped. Pure C++, header-only, so the file modules can use it without wx.
// ===========================================================================

#include <cctype>
#include <string>
#include <vector>

struct SourceLink
{
    std::string label;   // UTF-8, may be blank
    std::string url;     // as written; see SourceLinks::OpenableUrl

    // What the Links box shows: the label, or the address when it has none.
    const std::string& DisplayLabel() const { return label.empty() ? url : label; }
};

namespace SourceLinks
{
    inline std::string Trim(const std::string& s)
    {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace((unsigned char)s[a])) ++a;
        while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
        return s.substr(a, b - a);
    }

    // One `link =` value (already trimmed or not). False when there's no
    // address: a blank template line, or "Label |" with nothing after.
    inline bool Parse(const std::string& value, SourceLink& out)
    {
        const size_t bar = value.find('|');
        SourceLink l;
        if (bar == std::string::npos)
            l.url = Trim(value);
        else
        {
            l.label = Trim(value.substr(0, bar));
            l.url = Trim(value.substr(bar + 1));
        }
        if (l.url.empty()) return false;
        out = std::move(l);
        return true;
    }

    // The value written after "link = ". Line breaks can't survive an INI
    // value, so they become spaces; a '|' in the label becomes '/'. An
    // unlabelled address that contains '|' gets an empty label ("| url") so
    // it reads back whole.
    inline std::string Format(const SourceLink& l)
    {
        auto oneLine = [](std::string s)
        {
            for (char& c : s)
                if (c == '\r' || c == '\n') c = ' ';
            return Trim(s);
        };
        std::string label = oneLine(l.label);
        for (char& c : label)
            if (c == '|') c = '/';
        const std::string url = oneLine(l.url);
        if (!label.empty()) return label + " | " + url;
        if (url.find('|') != std::string::npos) return "| " + url;
        return url;
    }

    // "link = ..." lines (each ending in '\n') for every link with an
    // address. With none: a single blank "link =" line when `blankWhenNone`
    // (so a template shows the key), else nothing.
    inline std::string Lines(const std::vector<SourceLink>& links, bool blankWhenNone)
    {
        std::string out;
        for (const SourceLink& l : links)
            if (!Trim(l.url).empty()) out += "link = " + Format(l) + "\n";
        if (out.empty() && blankWhenNone) out = "link =\n";
        return out;
    }

    // The address to hand the browser, or "" when Mould3r won't open it.
    // Only web (http / https) and email (mailto) links open: a shared fixture
    // or machine file shouldn't be able to launch a program or a local file.
    // A bare "www.example.com/..." or "example.com/..." gets https:// added.
    inline std::string OpenableUrl(const std::string& raw)
    {
        const std::string url = Trim(raw);
        if (url.empty()) return std::string();
        std::string lower = url;
        for (char& c : lower) c = (char)std::tolower((unsigned char)c);
        if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0 ||
            lower.rfind("mailto:", 0) == 0)
            return url;

        // Any other scheme ("ftp://", "file:", "javascript:", or a drive
        // letter "C:\...") isn't opened.
        if (lower.find("://") != std::string::npos) return std::string();
        const size_t colon = lower.find(':');
        if (colon != std::string::npos)
        {
            bool letters = colon > 0;
            for (size_t i = 0; i < colon && letters; ++i)
                letters = std::isalpha((unsigned char)lower[i]) != 0;
            if (letters) return std::string();
        }

        // A bare host: no spaces, a dot, doesn't start like a path.
        for (char c : url)
            if (std::isspace((unsigned char)c)) return std::string();
        if (url.find('.') == std::string::npos || url[0] == '.' || url[0] == '/' || url[0] == '\\')
            return std::string();
        return "https://" + url;
    }
}
