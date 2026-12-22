#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace wallpaper
{

// Tracks the preprocessor conditionals open around the line currently being
// scanned.
//
// A shader may declare a texture uniform inside the very conditional its combo
// controls:
//
//     #if MASK == 1
//     uniform sampler2D g_Texture1; // {"combo":"MASK","default":"util/black"}
//     #endif
//
// That declaration only exists once MASK is on, so its default cannot be the
// evidence that turns MASK on — the reasoning is circular, and for the spin
// effect it is actively wrong: a black mask makes the blend return the
// untransformed sample, so the layer stops spinning.
class ShaderComboGuard {
public:
    // Feed every line of the shader, in order, before inspecting it.
    void OnLine(std::string_view line) {
        std::string_view rest;
        const auto       word = DirectiveWord(line, rest);
        if (word.empty()) return;

        if (word == "endif") {
            if (! m_open.empty()) m_open.pop_back();
            if (! m_branch.empty()) m_branch.pop_back();
        } else if (word == "elif" || word == "else") {
            // Later branches of a chain no longer mean "the first test held".
            if (! m_open.empty()) {
                if (word == "elif") m_open.back() = Normalize(word, rest);
                m_branch.back() = false;
            } else {
                m_open.push_back(Normalize(word, rest));
                m_branch.push_back(false);
            }
        } else if (word == "if" || word == "ifdef" || word == "ifndef") {
            m_open.push_back(Normalize(word, rest));
            m_branch.push_back(true);
        }
    }

    // A combo a declaration at this point requires: `value` is the number it
    // must equal, or -1 for "any non-zero" (a bare `#if NAME`).
    struct Requirement {
        std::string name;
        int         value { -1 };
    };

    // Requirements of every open `#if NAME` / `#if NAME == N` whose first
    // branch is still the one being scanned.  Anything fancier is skipped, so a
    // declaration is only ever judged dead on a condition we read exactly.
    std::vector<Requirement> Requirements() const {
        std::vector<Requirement> out;
        for (std::size_t i = 0; i < m_open.size(); i++) {
            if (! m_branch[i]) continue;
            std::string_view c = m_open[i];
            // Stored as "#<word> <rest>", so only a plain `#if` has "#if " in front.
            if (! c.starts_with("#if ")) continue;
            c.remove_prefix(4);
            if (const auto cm = c.find("//"); cm != std::string_view::npos) c = c.substr(0, cm);
            c             = Trim(c);
            std::size_t n = 0;
            while (n < c.size() && IsIdentChar(c[n])) n++;
            if (n == 0 || (c[0] >= '0' && c[0] <= '9')) continue;
            Requirement r;
            r.name                = std::string(c.substr(0, n));
            std::string_view rest = Trim(c.substr(n));
            if (rest.empty()) {
                out.push_back(std::move(r));
            } else if (rest.starts_with("==")) {
                rest = Trim(rest.substr(2));
                if (rest.empty() || rest.size() > 6) continue;
                int  v  = 0;
                bool ok = true;
                for (char d : rest) {
                    if (d < '0' || d > '9') {
                        ok = false;
                        break;
                    }
                    v = v * 10 + (d - '0');
                }
                if (! ok) continue;
                r.value = v;
                out.push_back(std::move(r));
            }
        }
        return out;
    }

    // True when an open conditional tests `combo` by name.
    bool Guards(std::string_view combo) const {
        if (combo.empty()) return false;
        for (const auto& cond : m_open) {
            if (MentionsIdentifier(cond, combo)) return true;
        }
        return false;
    }

private:
    // Reads `#   word rest` the way the compiler does: blanks are allowed before
    // the '#' and between it and the directive word.  Returns the word (empty
    // when the line is not a directive) and leaves what follows it in `rest`.
    static std::string_view DirectiveWord(std::string_view line, std::string_view& rest) {
        rest       = {};
        auto first = line.find_first_not_of(" \t");
        if (first == std::string_view::npos || line[first] != '#') return {};
        first = line.find_first_not_of(" \t", first + 1);
        if (first == std::string_view::npos) return {};
        std::size_t end = first;
        while (end < line.size() && line[end] >= 'a' && line[end] <= 'z') end++;
        rest = line.substr(end);
        return line.substr(first, end - first);
    }

    // One spelling per directive so later readers need not care how it was typed.
    static std::string Normalize(std::string_view word, std::string_view rest) {
        std::string out { "#" };
        out += word;
        out += ' ';
        out += rest;
        return out;
    }

    // Whole-identifier match, so `#if MASKED` does not guard `MASK`.
    static bool MentionsIdentifier(std::string_view text, std::string_view name) {
        for (std::size_t at = text.find(name); at != std::string_view::npos;
             at             = text.find(name, at + 1)) {
            const bool        left_ok  = at == 0 || ! IsIdentChar(text[at - 1]);
            const std::size_t after    = at + name.size();
            const bool        right_ok = after >= text.size() || ! IsIdentChar(text[after]);
            if (left_ok && right_ok) return true;
        }
        return false;
    }

    static bool IsIdentChar(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    }

    static std::string_view Trim(std::string_view t) {
        const auto b = t.find_first_not_of(" \t\r");
        if (b == std::string_view::npos) return {};
        const auto e = t.find_last_not_of(" \t\r");
        return t.substr(b, e - b + 1);
    }

    std::vector<std::string> m_open;
    std::vector<bool>        m_branch; // true while in an #if's first branch
};

} // namespace wallpaper
