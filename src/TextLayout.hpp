#pragma once
#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

#include "Scene/TextLimits.h"
#include "WPTextRenderer.hpp"

namespace wallpaper
{

// Scenes write maxrows (usually 1) on every text layer whether or not the row
// limit is switched on, so the count only means something with limitrows.
// The ellipsis only exists to mark a row cut.
inline TextLimits MakeTextLimits(bool limitwidth, float maxwidth, bool limitrows, i32 maxrows,
                                 bool ellipsis) {
    TextLimits l;
    l.limitWidth  = limitwidth;
    l.maxWidth    = maxwidth;
    l.maxRows     = (limitrows && maxrows > 0) ? maxrows : 0;
    l.useEllipsis = ellipsis && l.maxRows > 0;
    return l;
}

// Width text wraps at, in layer units, or 0 for "don't wrap".  maxwidth only
// counts with limitwidth.  Nothing comes off it for a canvas or an effect
// margin: the saved sizes of limited layers are as wide as maxwidth.
inline i32 TextWrapWidth(const TextLimits& limits) {
    if (! limits.limitWidth || limits.maxWidth <= 0.0f) return 0;
    return std::max<i32>(1, static_cast<i32>(std::floor(limits.maxWidth)));
}

// Wrap width for a canvas not planned from maxwidth (effect layers, bound
// pointsize): the saved size can be a short placeholder, so rows must not go
// wider than the canvas leaves after `padding` on each side.  0 means no wrap.
inline i32 TextCanvasWrapWidth(const TextLimits& limits, i32 canvasW, i32 padding) {
    const i32 w = TextWrapWidth(limits);
    if (w == 0) return 0;
    return std::max<i32>(1, std::min(w, canvasW - 2 * padding));
}

namespace textlayout_detail
{
using Measure = std::function<int(const std::string&)>;

struct Row {
    std::string text;
    size_t      start { 0 }; // byte offset into its paragraph
    size_t      para { 0 };
};

// Byte length of the longest prefix of s that measures <= width.  Always at
// least one codepoint, so a width narrower than a glyph still advances.
inline size_t FitCodepoints(const std::string& s, i32 width, const Measure& measure) {
    const char* base = s.data();
    const char* end  = base + s.size();
    const char* p    = base;
    size_t      fit  = 0;
    while (p < end) {
        WPTextRenderer::DecodeUtf8(p, end);
        const size_t len = static_cast<size_t>(p - base);
        if (fit > 0 && measure(s.substr(0, len)) > width) break;
        fit = len;
    }
    return fit;
}

inline void TrimTrailingSpaces(std::string& s) {
    while (! s.empty() && s.back() == ' ') s.pop_back();
}

inline void WrapParagraph(const std::string& para, size_t paraIdx, i32 width,
                          const Measure& measure, std::vector<Row>& out) {
    Row cur;
    cur.para = paraIdx;
    size_t i = 0;
    while (i < para.size()) {
        const size_t gapBegin = i;
        while (i < para.size() && para[i] == ' ') ++i;
        const size_t wordBegin = i;
        while (i < para.size() && para[i] != ' ') ++i;
        if (wordBegin == i) {
            // Only trailing spaces are left.
            cur.text += para.substr(gapBegin, i - gapBegin);
            break;
        }
        const std::string gap  = para.substr(gapBegin, wordBegin - gapBegin);
        std::string       word = para.substr(wordBegin, i - wordBegin);

        const bool rowEmpty = cur.text.empty();
        // A paragraph's first row keeps its leading spaces; after a break the
        // spaces that caused it are dropped.
        const bool  firstOfPara = rowEmpty && gapBegin == 0;
        std::string candidate =
            rowEmpty ? (firstOfPara ? gap + word : word) : cur.text + gap + word;
        if (measure(candidate) <= width) {
            if (rowEmpty && ! firstOfPara) cur.start = wordBegin;
            cur.text = std::move(candidate);
            continue;
        }
        if (! rowEmpty) {
            out.push_back(std::move(cur));
            cur       = Row {};
            cur.para  = paraIdx;
            cur.start = wordBegin;
        } else if (! firstOfPara) {
            cur.start = wordBegin;
        }
        // The word alone is too wide for a row: break it between codepoints.
        std::string rest = firstOfPara ? gap + word : word;
        size_t      off  = cur.start;
        while (measure(rest) > width) {
            const size_t n = FitCodepoints(rest, width, measure);
            // One codepoint wider than the row: it is the row.
            if (n >= rest.size()) break;
            Row r;
            r.text  = rest.substr(0, n);
            r.start = off;
            r.para  = paraIdx;
            out.push_back(std::move(r));
            rest.erase(0, n);
            off += n;
        }
        cur.text  = std::move(rest);
        cur.start = off;
    }
    out.push_back(std::move(cur));
}
} // namespace textlayout_detail

// Break text into the rows to draw.  '\n' always breaks.  With wrapWidth > 0
// rows also break at spaces so each measures <= wrapWidth; a word wider than a
// row breaks between codepoints.  With maxRows > 0 later rows are dropped and
// the last kept row ends in "..." (when ellipsis) sized to still fit.
inline std::vector<std::string> LayoutTextLines(const std::string& text, i32 wrapWidth, i32 maxRows,
                                                bool                              ellipsis,
                                                const textlayout_detail::Measure& measure) {
    using namespace textlayout_detail;
    std::vector<std::string> paras;
    {
        size_t b = 0;
        for (;;) {
            const size_t nl = text.find('\n', b);
            if (nl == std::string::npos) {
                paras.push_back(text.substr(b));
                break;
            }
            paras.push_back(text.substr(b, nl - b));
            b = nl + 1;
        }
    }

    std::vector<Row> rows;
    for (size_t pi = 0; pi < paras.size(); ++pi) {
        if (wrapWidth > 0) {
            WrapParagraph(paras[pi], pi, wrapWidth, measure, rows);
        } else {
            Row r;
            r.text = paras[pi];
            r.para = pi;
            rows.push_back(std::move(r));
        }
    }

    std::vector<std::string> out;
    if (maxRows > 0 && rows.size() > static_cast<size_t>(maxRows)) {
        for (i32 i = 0; i + 1 < maxRows; ++i) out.push_back(rows[static_cast<size_t>(i)].text);
        const Row& last = rows[static_cast<size_t>(maxRows) - 1];
        if (! ellipsis) {
            out.push_back(last.text);
        } else {
            static const std::string kDots = "...";
            std::string              tail  = paras[last.para].substr(last.start);
            std::string              cut;
            if (wrapWidth <= 0) {
                cut = tail;
            } else if (measure(tail + kDots) <= wrapWidth) {
                cut = tail;
            } else {
                const i32 room = wrapWidth - measure(kDots);
                cut = tail.substr(0, FitCodepoints(tail, std::max<i32>(room, 0), measure));
                // FitCodepoints may overshoot by one when the room is tiny;
                // that is the "always one glyph" floor.
            }
            TrimTrailingSpaces(cut);
            out.push_back(cut + kDots);
        }
    } else {
        for (auto& r : rows) out.push_back(std::move(r.text));
    }
    return out;
}

} // namespace wallpaper
