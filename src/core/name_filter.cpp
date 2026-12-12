#include "core/name_filter.h"

#include <cctype>
#include <string_view>

namespace flo {

namespace {

inline char ascii_lower(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') ? static_cast<char>(u + 32) : c;
}

std::string lower(std::string s) {
    for (auto &c : s)
        c = ascii_lower(c);
    return s;
}

std::string_view basename_view(std::string_view name) {
    const std::size_t slash = name.rfind('/');
    return slash == std::string_view::npos ? name : name.substr(slash + 1);
}

std::string_view extension_view_of(std::string_view name) {
    const std::string_view base = basename_view(name);
    const std::size_t dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0)
        return {};
    return base.substr(dot + 1);
}

bool iequals_lower(std::string_view s, const std::string &lowered) {
    if (s.size() != lowered.size())
        return false;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (ascii_lower(s[i]) != lowered[i])
            return false;
    return true;
}

bool icontains_lower(std::string_view hay, const std::string &needle_lower) {
    const std::size_t n = needle_lower.size();
    if (n == 0)
        return true;
    if (hay.size() < n)
        return false;
    const char first = needle_lower[0];
    const std::size_t limit = hay.size() - n;
    for (std::size_t i = 0; i <= limit; ++i) {
        if (ascii_lower(hay[i]) != first)
            continue;
        std::size_t j = 1;
        while (j < n && ascii_lower(hay[i + j]) == needle_lower[j])
            ++j;
        if (j == n)
            return true;
    }
    return false;
}

// A [...] class at p[pi] (pi on the "["): whether c is in it, and where the class
// ends. Ranges (a-z), negation ([!..] or [^..]) and a leading "]" work as in
// fnmatch. An unclosed "[" is a plain character.
bool class_match(std::string_view p, std::size_t pi, char c, std::size_t &next) {
    std::size_t i = pi + 1;
    bool neg = i < p.size() && (p[i] == '!' || p[i] == '^');
    if (neg)
        ++i;
    std::size_t first = i;
    bool hit = false;
    while (i < p.size() && (p[i] != ']' || i == first)) {
        char lo = ascii_lower(p[i]);
        if (i + 2 < p.size() && p[i + 1] == '-' && p[i + 2] != ']') {
            char hi = ascii_lower(p[i + 2]);
            hit = hit || (lo <= c && c <= hi);
            i += 3;
        } else {
            hit = hit || lo == c;
            ++i;
        }
    }
    if (i >= p.size()) { // no closing "]"
        next = pi + 1;
        return c == '[';
    }
    next = i + 1;
    return hit != neg;
}

bool glob_match_view(std::string_view p, std::string_view t) {
    std::size_t pi = 0, ti = 0, star = std::string_view::npos, mark = 0;
    while (ti < t.size()) {
        const char pc = pi < p.size() ? ascii_lower(p[pi]) : 0;
        const char tc = ascii_lower(t[ti]);
        std::size_t next = 0;
        if (pi < p.size() && pc == '[' && class_match(p, pi, tc, next)) {
            pi = next, ++ti;
        } else if (pi < p.size() && pc != '[' && pc != '*' && (pc == '?' || pc == tc)) {
            ++pi, ++ti;
        } else if (pi < p.size() && pc == '*') {
            star = pi++;
            mark = ti;
        } else if (star != std::string_view::npos) {
            pi = star + 1;
            ti = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*')
        ++pi;
    return pi == p.size();
}

} // namespace

bool glob_match(const std::string &p, const std::string &t) { return glob_match_view(p, t); }

NameFilter::NameFilter(const std::string &text) {
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] == ' ')
            ++i;
        std::size_t j = text.find(' ', i);
        std::string w = text.substr(i, j == std::string::npos ? std::string::npos : j - i);
        i = j == std::string::npos ? text.size() : j;
        if (w.empty())
            continue;
        Word word;
        word.kind = Kind::Contains;
        if (w[0] == '!' && w.size() > 1) {
            word.negate = true;
            w = w.substr(1);
        }
        std::string lw = lower(w);
        if (lw.compare(0, 4, "ext:") == 0) {
            word.kind = Kind::Ext;
            std::string rest = lw.substr(4);
            std::size_t k = 0;
            while (k <= rest.size()) {
                std::size_t c = rest.find(',', k);
                std::string e = rest.substr(k, c == std::string::npos ? std::string::npos : c - k);
                while (!e.empty() && e[0] == '.')
                    e.erase(0, 1);
                if (!e.empty())
                    word.exts.push_back(e);
                if (c == std::string::npos)
                    break;
                k = c + 1;
            }
            if (word.exts.empty()) {
                error_ = "ext: needs an extension";
                continue;
            }
        } else if (lw.compare(0, 5, "type:") == 0) {
            word.kind = Kind::Type;
            std::string v = lw.substr(5);
            if (v == "dir" || v == "folder" || v == "d")
                word.dirs = true;
            else if (v == "file" || v == "f")
                word.dirs = false;
            else {
                error_ = "type: takes dir or file";
                continue;
            }
        } else if (lw.find_first_of("*?") != std::string::npos) {
            word.kind = Kind::Glob;
            word.text = lw;
        } else {
            word.text = lw;
        }
        words_.push_back(std::move(word));
    }
}

bool NameFilter::matches_view(std::string_view name, bool is_dir) const {
    for (const auto &w : words_) {
        bool ok = false;
        switch (w.kind) {
        case Kind::Contains:
            ok = icontains_lower(name, w.text);
            break;
        case Kind::Glob:
            ok = glob_match_view(w.text, name);
            break;
        case Kind::Ext: {
            if (!is_dir) {
                const std::string_view e = extension_view_of(name);
                for (const auto &x : w.exts)
                    if (iequals_lower(e, x)) {
                        ok = true;
                        break;
                    }
            }
            break;
        }
        case Kind::Type:
            ok = is_dir == w.dirs;
            break;
        }
        if (ok == w.negate)
            return false;
    }
    return true;
}

bool NameFilter::matches(const std::string &name, bool is_dir) const { return matches_view(name, is_dir); }

bool NameFilter::matches(const Entry &e) const { return matches_view(basename_view(e.name), e.is_dir); }

} // namespace flo
