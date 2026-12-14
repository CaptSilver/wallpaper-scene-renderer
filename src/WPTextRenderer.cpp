#include "WPTextRenderer.hpp"
#include "TextLayout.hpp"
#include "TextBoxLayout.hpp"
#include "SystemFontFallback.hpp"
#include "WPGlyphCoverageMessage.hpp"
#include "Utils/Logging.h"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace wallpaper
{

// FT_Library is a process-global FreeType resource. Init/Shutdown run on
// the parser thread (per Parse() boundary); RenderText runs on the render
// thread. Without serialisation, Shutdown can free the library while
// RenderText holds a live FT_Face that references it. The mutex covers
// the full RenderText body so an in-use face outlives any concurrent
// Shutdown.
static std::mutex s_ftLibMutex;
static FT_Library s_ftLib = nullptr;

// -------- FT_Face LRU cache --------
//
// Pre-cache, every RenderText call ran FT_New_Memory_Face +
// FT_Set_Pixel_Sizes + FT_Done_Face — re-parsing the entire font file
// on each call.  Clock-style wallpapers (e.g. 2866203962 VHS Time/Date)
// drive ~9 RenderText/sec, each re-parsing the same ~200KB-1MB OTF/TTF.
//
// The cache holds at most kMaxFaceCacheEntries live faces keyed on the
// font-buffer (data ptr + size) — caller pointers are stable for the
// lifetime of TextLayer::fontData (any setTextStyle that rebuilds the
// buffer yields a different .data() pointer and correctly misses).
//
// All cache operations happen under s_ftLibMutex — no separate lock,
// no nested-lock risk.  Each entry owns a std::string COPY of the font
// payload because FT_New_Memory_Face does NOT copy the bytes — it
// expects the caller to keep the buffer alive for the face's lifetime.
// Owning a copy decouples the cache from the scene's tl.fontData
// (which may be freed by setTextStyle while the old face still sits
// in the LRU awaiting eviction).
//
// Shutdown MUST purge cached faces BEFORE FT_Done_FreeType — cached
// FT_Face objects internally reference s_ftLib and would dangle on
// the freed library otherwise.
namespace
{
struct FaceCacheKey {
    const void* dataPtr;
    std::size_t dataSize;
    bool        operator==(const FaceCacheKey& o) const noexcept {
        return dataPtr == o.dataPtr && dataSize == o.dataSize;
    }
};
struct FaceCacheKeyHash {
    std::size_t operator()(const FaceCacheKey& k) const noexcept {
        return std::hash<const void*> {}(k.dataPtr) ^ (std::hash<std::size_t> {}(k.dataSize) << 1);
    }
};
struct FaceCacheEntry {
    FaceCacheKey key;
    std::string  bytes; // owns the font payload (FT does NOT copy)
    FT_Face      face { nullptr };
    FT_UInt      lastPixelSize { 0 };
};
constexpr std::size_t     kMaxFaceCacheEntries = 8;
std::list<FaceCacheEntry> s_faceLru;
std::unordered_map<FaceCacheKey, std::list<FaceCacheEntry>::iterator, FaceCacheKeyHash> s_faceIdx;

// Forward-decl: glyph-cache purge needed by acquireFaceLocked's eviction
// branch + purgeFaceCacheLocked.  Defined further down the TU after the
// CachedGlyph / s_glyphLru declarations land.
void purgeGlyphsForFaceLocked(FT_Face face);
void purgeGlyphCacheLocked();

// Acquire (or create) an FT_Face for `fontData` and set its pixel size.
// MUST be called under s_ftLibMutex.  Returns nullptr on FT failure.
// The returned face is owned by the cache — caller must NOT FT_Done_Face it.
FT_Face acquireFaceLocked(const std::string& fontData, FT_UInt pixelSize) {
    FaceCacheKey key { fontData.data(), fontData.size() };
    if (auto it = s_faceIdx.find(key); it != s_faceIdx.end()) {
        // Hit — promote to MRU and only re-set pixel size on change.
        s_faceLru.splice(s_faceLru.begin(), s_faceLru, it->second);
        FaceCacheEntry& e = s_faceLru.front();
        if (e.lastPixelSize != pixelSize) {
            FT_Set_Pixel_Sizes(e.face, 0, pixelSize);
            e.lastPixelSize = pixelSize;
        }
        return e.face;
    }
    // Miss — evict at capacity, then create.
    while (s_faceLru.size() >= kMaxFaceCacheEntries) {
        auto& victim = s_faceLru.back();
        // Invariant: drop any glyph cache entries keyed on the victim
        // face BEFORE freeing the face.  See the glyph-cache header
        // comment near purgeFaceCacheLocked for the full rationale.
        if (victim.face) {
            purgeGlyphsForFaceLocked(victim.face);
            FT_Done_Face(victim.face);
        }
        s_faceIdx.erase(victim.key);
        s_faceLru.pop_back();
    }
    FaceCacheEntry entry;
    entry.key    = key;
    entry.bytes  = fontData; // owned copy — FT_New_Memory_Face does NOT copy
    FT_Error err = FT_New_Memory_Face(s_ftLib,
                                      reinterpret_cast<const FT_Byte*>(entry.bytes.data()),
                                      static_cast<FT_Long>(entry.bytes.size()),
                                      0,
                                      &entry.face);
    if (err || ! entry.face) {
        LOG_ERROR("acquireFaceLocked: FT_New_Memory_Face failed: %d", err);
        return nullptr;
    }
    FT_Set_Pixel_Sizes(entry.face, 0, pixelSize);
    entry.lastPixelSize = pixelSize;
    s_faceLru.push_front(std::move(entry));
    s_faceIdx[key] = s_faceLru.begin();
    return s_faceLru.front().face;
}

// Free all cached FT_Face objects.  MUST be called under s_ftLibMutex.
// Called by Shutdown BEFORE FT_Done_FreeType (cached faces internally
// reference s_ftLib; freeing the library invalidates them).
//
// Glyph cache invariant: every CachedGlyph holds a raw FT_Face pointer keyed
// to a face that lives in s_faceLru.  Purging ALL faces means EVERY glyph
// key would dangle, so the glyph cache is cleared first (cheaper than
// per-face purge here — the loop body knows we are tearing down everything).
void purgeFaceCacheLocked();

// -------- per-glyph bitmap LRU --------
//
// Layered on top of the FT_Face cache: keyed on (face, pixelSize, glyphIdx),
// stores an owned copy of the FT_LOAD_RENDER 8-bit gray bitmap plus the
// pixel metrics (bitmap_left/top) and the EffectiveAdvance integer.  The
// FT slot's `g->bitmap.buffer` is per-call reusable storage owned by FT —
// we copy out so a later cache hit does not have to re-load + re-render.
//
// Hit path: O(1) hash lookup + LRU splice + return pointer to entry.
// Miss path: one FT_Load_Glyph(FT_LOAD_RENDER) + per-row memcpy of the
// 8-bit gray rows into a contiguous std::vector<uint8_t>.  Both
// MeasureLineWidth and the RenderText raster loop go through
// acquireGlyphLocked — measure thus also benefits the raster pass (cache
// is warm by the time the line is being drawn).
//
// CRITICAL INVARIANT: CachedGlyph.face is a raw FT_Face pointer that
// stays valid only while the face lives in s_faceLru / s_fallbackFace.
// Every face-tear-down site (acquireFaceLocked eviction branch,
// purgeFallbackFaceLocked, and purgeFaceCacheLocked) MUST call
// purgeGlyphsForFaceLocked(face) BEFORE FT_Done_Face(face).  Otherwise the
// next acquireGlyphLocked sees a stale-pointer hit on the freed FT_Face.
struct GlyphCacheKey {
    FT_Face face;
    FT_UInt pixelSize;
    FT_UInt glyphIdx;
    bool    operator==(const GlyphCacheKey& o) const noexcept {
        return face == o.face && pixelSize == o.pixelSize && glyphIdx == o.glyphIdx;
    }
};
struct GlyphCacheKeyHash {
    std::size_t operator()(const GlyphCacheKey& k) const noexcept {
        std::size_t h = reinterpret_cast<std::uintptr_t>(k.face);
        h             = h * 1099511628211ull ^ static_cast<std::size_t>(k.pixelSize);
        h             = h * 1099511628211ull ^ static_cast<std::size_t>(k.glyphIdx);
        return h;
    }
};
struct CachedGlyph {
    std::vector<uint8_t> pixels; // 8-bit gray, row-major, size = width * rows
    u32                  width { 0 };
    u32                  rows { 0 };
    i32                  bitmap_left { 0 };
    i32                  bitmap_top { 0 };
    i32                  advance_x_pixels { 0 };
};

constexpr std::size_t                            kMaxGlyphCacheEntries = 256;
std::list<std::pair<GlyphCacheKey, CachedGlyph>> s_glyphLru;
std::unordered_map<GlyphCacheKey, std::list<std::pair<GlyphCacheKey, CachedGlyph>>::iterator,
                   GlyphCacheKeyHash>
            s_glyphIdx;
std::size_t s_glyphCacheHits { 0 };

// Forward-decl for the helper used by both face-eviction sites; defined
// after EffectiveAdvance below (the function it calls).
const CachedGlyph* acquireGlyphLocked(FT_Face face, FT_UInt pixelSize, FT_UInt glyphIdx);

void purgeGlyphCacheLocked() {
    s_glyphLru.clear();
    s_glyphIdx.clear();
    s_glyphCacheHits = 0;
}

void purgeGlyphsForFaceLocked(FT_Face face) {
    for (auto it = s_glyphLru.begin(); it != s_glyphLru.end();) {
        if (it->first.face == face) {
            s_glyphIdx.erase(it->first);
            it = s_glyphLru.erase(it);
        } else {
            ++it;
        }
    }
}

// Free all cached FT_Face objects.  MUST be called under s_ftLibMutex.
void purgeFaceCacheLocked() {
    // Invariant: cached glyph keys point into s_faceLru entries.  We are
    // about to FT_Done_Face every one of them, so EVERY glyph key would
    // dangle — bulk-purge the glyph cache first.  Cheaper than per-face
    // purgeGlyphsForFaceLocked in a loop.
    purgeGlyphCacheLocked();
    for (auto& e : s_faceLru) {
        if (e.face) FT_Done_Face(e.face);
    }
    s_faceLru.clear();
    s_faceIdx.clear();
}

// -------- kerning + missing-glyph + CJK fallback --------
//
// Closes two FreeType-direct gaps:
//   (a) FT_HAS_KERNING / FT_Get_Kerning were never invoked.  Pairs like AV,
//       To, Te, Wa rendered unkerned even on fonts that ship a `kern` table.
//   (b) FT_Load_Char silently loaded .notdef on a missing codepoint; mixed-
//       script text (CJK in a Latin font) rendered as silent boxes with no
//       log line for the user to investigate.  Switch to explicit
//       FT_Get_Char_Index → kerning delta → FT_Load_Glyph; count missing
//       glyphs and rate-limit a LOG_INFO.  By default, load a Noto Sans CJK
//       fallback face (held under s_ftLibMutex like the primary cache) and
//       render the Han glyph through it instead of emitting .notdef;
//       WEKDE_TEXT_CJK_FALLBACK=0 disables (opt-out preserved for the
//       .notdef-rendering testing case).
//
// Out of scope (deferred subitem): HarfBuzz-driven combining marks, RTL,
// color emoji, complex-script shaping, GPOS kerning beyond the legacy
// `kern` table.

// Counts FT_Get_Kerning attempts process-wide.  Test-only observable.
std::atomic<int> s_kerningProbeCount { 0 };
// Counts CJK fallback consults (i.e. how many times the missing-glyph branch
// invoked acquireFallbackFaceLocked) process-wide.  Test-only observable.
std::atomic<int> s_fallbackProbeCount { 0 };
// Rate-limit state for the per-call glyph-coverage LOG_INFO.  Ticks on
// every call that has a codepoint the primary face lacked (whether or not
// the CJK fallback resolved it); fires once per 32 ticks.  The two "Fired"
// counters are separate because a single call can hit both — some
// codepoints fall through to .notdef while others resolve via fallback —
// and the message (built by BuildGlyphCoverageMessage) must say which
// happened instead of always claiming a .notdef box was drawn.
std::atomic<int> s_missingGlyphLogTick { 0 };
std::atomic<int> s_missingGlyphLogFired { 0 };  // .notdef actually drawn
std::atomic<int> s_fallbackGlyphLogFired { 0 }; // resolved via CJK fallback

// Rate-limit state for the per-call FT_Load_Glyph FAILURE LOG_ERROR.
// Distinct from the missing-glyph (idx==0) machinery above: this fires on
// pathological errors — corrupt glyf, OOM, unsupported variable-axis combo —
// where the glyph index resolved but the load itself failed.  User-facing
// symptom is a missing letter mid-word; root cause is font corruption or
// unsupported FreeType feature, not script coverage.
std::atomic<int> s_loadGlyphFailLogTick { 0 };
std::atomic<int> s_loadGlyphFailLogFired { 0 };

// Query the legacy `kern` table for the (prevIdx, idx) pair.  Returns the
// horizontal kerning in pixels (already grid-fitted by FT_KERNING_DEFAULT
// and the >>6 6.6-fixed-point shift).  Caller MUST gate on hasKerning ==
// FT_HAS_KERNING(face) and on both indices being nonzero — calling
// FT_Get_Kerning with idx==0 (missing glyph) is undefined per FT docs.
//
// Counted on every invocation regardless of return value so the test
// instrumentation can prove the kerning probe is reached.  GPOS-table
// kerning is HarfBuzz scope (most fonts shipping `kern` duplicate the
// data in GPOS; the legacy table covers ~90% of Latin typographic pairs).
int getKerningDelta(FT_Face face, FT_UInt prevIdx, FT_UInt idx, bool hasKerning) {
    if (! hasKerning || prevIdx == 0 || idx == 0) return 0;
    s_kerningProbeCount.fetch_add(1, std::memory_order_relaxed);
    FT_Vector kern;
    if (FT_Get_Kerning(face, prevIdx, idx, FT_KERNING_DEFAULT, &kern) != 0) return 0;
    return static_cast<int>(kern.x >> 6);
}

// Han-script codepoint test for the Tier-2 CJK fallback.  Covers CJK
// Unified Ideographs (U+4E00..U+9FFF), the CJK Symbols & Punctuation block
// (U+3000..U+303F, used in Chinese/Japanese punctuation), Hiragana
// (U+3040..U+309F), Katakana (U+30A0..U+30FF), Hangul Syllables
// (U+AC00..U+D7AF), CJK Compatibility Ideographs (U+F900..U+FAFF), and the
// supplementary Han plane (U+20000..U+2FFFF), CJK Radicals and Kangxi
// Radicals (U+2E80..U+2FDF), Bopomofo and Hangul Compatibility Jamo
// (U+3100..U+31FF), and Halfwidth/Fullwidth Forms (U+FF00..U+FFEF, the
// full-width punctuation CJK text mixes with Latin).  Narrow enough to skip
// Cyrillic, Arabic, Devanagari (which would need their own fallback fonts).
bool isHanCodepoint(uint32_t cp) {
    return (cp >= 0x2E80u && cp <= 0x2FDFu) || (cp >= 0x3100u && cp <= 0x31FFu) ||
           (cp >= 0xFF00u && cp <= 0xFFEFu) || (cp >= 0x3000u && cp <= 0x9FFFu) ||
           (cp >= 0xAC00u && cp <= 0xD7AFu) || (cp >= 0xF900u && cp <= 0xFAFFu) ||
           (cp >= 0x20000u && cp <= 0x2FFFFu);
}

// Lazily-loaded CJK Han fallback face.  One static face per process; lives
// behind s_ftLibMutex.  The cache holds an owned copy of the font bytes
// (FT_New_Memory_Face does NOT copy).  Cleared by Shutdown.
//
// Distinct lifetime from the primary face cache — the candidate font is
// resolved from the system, not from the caller's tl.fontData, so the
// "key" is just "the one CJK font we picked".  No need to plumb through
// the LRU.
std::string s_fallbackFontBytes;
FT_Face     s_fallbackFace { nullptr };
FT_UInt     s_fallbackPixelSize { 0 };

// Counts system font searches for the fallback face.  Test-only observable,
// distinct from s_fallbackProbeCount: a consult answered from the
// remembered result bumps the probe counter but not this one.
std::atomic<int> s_fallbackResolveCount { 0 };

// Swapped by the test hook so the "no CJK font installed" branch can run on
// a host that has one.  Null means the real system resolver.  Read and
// written under s_ftLibMutex.
std::string (*s_cjkResolverOverride)() { nullptr };

std::string resolveFallbackPathLocked() {
    s_fallbackResolveCount.fetch_add(1, std::memory_order_relaxed);
    return s_cjkResolverOverride ? s_cjkResolverOverride() : ResolveCJKHanFallback();
}

// True once the fallback search has run in this Init/Shutdown cycle,
// whether or not it produced a usable face.  s_fallbackFace == nullptr on
// its own cannot carry that: a host with no pan-CJK font would redo the
// whole search for every Han codepoint of every re-raster.
bool s_fallbackResolveTried { false };

// MUST be called under s_ftLibMutex.  Loads the fallback face on the first
// call of an Init/Shutdown cycle and sets pixel size.  Returns nullptr when
// no usable CJK font was found — and then keeps returning it without
// searching again until the next Shutdown.
FT_Face acquireFallbackFaceLocked(FT_UInt pixelSize) {
    s_fallbackProbeCount.fetch_add(1, std::memory_order_relaxed);
    if (! s_fallbackFace) {
        // Remember the miss as firmly as a hit.  Searching costs four
        // fontconfig matches plus a stat per candidate, and the
        // FT_New_Memory_Face exit below re-reads and re-parses a
        // multi-megabyte .ttc; repeating that per Han codepoint on the
        // render thread, under this mutex, buys the user the same tofu.
        // Set before the attempt so all three failure exits are covered.
        if (s_fallbackResolveTried) return nullptr;
        s_fallbackResolveTried = true;
        std::string path       = resolveFallbackPathLocked();
        if (path.empty()) {
            // Once per scene load now that the answer sticks, so it is worth
            // saying out loud — otherwise CJK text is just tofu with no clue
            // that the host is missing a pan-CJK font.
            LOG_INFO("WPTextRenderer: no CJK font found; Han text renders as .notdef");
            return nullptr;
        }
        s_fallbackFontBytes = ReadSystemFile(path);
        if (s_fallbackFontBytes.empty()) {
            LOG_ERROR("WPTextRenderer: CJK fallback %s could not be read", path.c_str());
            return nullptr;
        }
        FT_Error err =
            FT_New_Memory_Face(s_ftLib,
                               reinterpret_cast<const FT_Byte*>(s_fallbackFontBytes.data()),
                               static_cast<FT_Long>(s_fallbackFontBytes.size()),
                               0,
                               &s_fallbackFace);
        if (err || ! s_fallbackFace) {
            LOG_ERROR("WPTextRenderer: CJK fallback %s is not a font FreeType accepts: %d",
                      path.c_str(),
                      err);
            s_fallbackFace = nullptr;
            s_fallbackFontBytes.clear();
            return nullptr;
        }
        LOG_INFO("WPTextRenderer: loaded CJK Han fallback face from %s", path.c_str());
    }
    if (s_fallbackPixelSize != pixelSize) {
        FT_Set_Pixel_Sizes(s_fallbackFace, 0, pixelSize);
        s_fallbackPixelSize = pixelSize;
    }
    return s_fallbackFace;
}

// MUST be called under s_ftLibMutex.  Frees the fallback face BEFORE
// FT_Done_FreeType so the FT_Face does not dangle on the freed library.
// Glyph-cache invariant: purge fallback-face glyphs BEFORE FT_Done_Face.
void purgeFallbackFaceLocked() {
    if (s_fallbackFace) {
        purgeGlyphsForFaceLocked(s_fallbackFace);
        FT_Done_Face(s_fallbackFace);
        s_fallbackFace = nullptr;
    }
    s_fallbackFontBytes.clear();
    s_fallbackPixelSize = 0;
    // Re-probe after a Shutdown/Init cycle: a user who installs Noto CJK
    // mid-session gets it on the next scene load.
    s_fallbackResolveTried = false;
}

} // namespace

void WPTextRenderer::Init() {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    if (s_ftLib != nullptr) return;
    FT_Error err = FT_Init_FreeType(&s_ftLib);
    if (err) {
        LOG_ERROR("FT_Init_FreeType failed: %d", err);
        s_ftLib = nullptr;
    }
}

void WPTextRenderer::Shutdown() {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    // Purge cached faces BEFORE freeing the library; cached FT_Face
    // objects internally reference s_ftLib and would dangle otherwise.
    purgeFaceCacheLocked();
    purgeFallbackFaceLocked();
    if (s_ftLib) {
        FT_Done_FreeType(s_ftLib);
        s_ftLib = nullptr;
    }
}

std::size_t WPTextRenderer::TEST_getFaceCacheSize() {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    return s_faceLru.size();
}

unsigned int WPTextRenderer::TEST_getLastPixelSize(const void* fontDataPtr) {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    for (const auto& e : s_faceLru) {
        if (e.key.dataPtr == fontDataPtr) {
            return static_cast<unsigned int>(e.lastPixelSize);
        }
    }
    return 0;
}

std::size_t WPTextRenderer::TEST_getFaceCacheCapacity() {
    return kMaxFaceCacheEntries; // compile-time constant; no lock needed
}

std::size_t WPTextRenderer::TEST_getGlyphCacheSize() {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    return s_glyphLru.size();
}

std::size_t WPTextRenderer::TEST_getGlyphCacheHits() {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    return s_glyphCacheHits;
}

void WPTextRenderer::TEST_clearGlyphCache() {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    purgeGlyphCacheLocked();
}

// DecodeUtf8 now lives header-inline at WPTextRenderer::DecodeUtf8 so the
// validation can be tested directly without linking the full wpScene library.

// Split text into lines by '\n'
static std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string              cur;
    for (char c : text) {
        if (c == '\n') {
            lines.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    lines.push_back(cur);
    return lines;
}

// Compute effective advance for a glyph — max of typographic advance and visual right edge.
// Decorative/3D fonts often have bitmaps wider than their advance width.
static int EffectiveAdvance(FT_GlyphSlot g) {
    int adv        = static_cast<int>(g->advance.x >> 6);
    int bearingX   = static_cast<int>(g->metrics.horiBearingX >> 6);
    int glyphWidth = static_cast<int>(g->metrics.width >> 6);
    int visualEnd  = bearingX + glyphWidth;
    return std::max(adv, visualEnd);
}

// Glyph cache — MUST be called under s_ftLibMutex.  Returns a pointer
// into the LRU's storage; the pointer is INVALIDATED by the next
// cache-modifying call (eviction or insertion), so callers must consume
// the entry before issuing another acquireGlyphLocked.
//
// Hit: O(1) hash lookup, MRU-promote, return.
// Miss: FT_Load_Glyph(FT_LOAD_RENDER) on the supplied face, copy out the
// 8-bit gray bitmap rows into an owned std::vector, store pixel metrics
// + EffectiveAdvance, evict LRU back-entry at capacity.
//
// Returns nullptr on FT_Load_Glyph failure (the existing pathological
// path).  Negative pitch is rejected with LOG_INFO and nullptr — every
// FT_LOAD_RENDER 8-bit gray bitmap we have ever seen has positive pitch
// (top-down row order), so a negative value is "unexpected font" not
// "common path"; the existing FT_Load_Glyph-fail counter would log it
// as a pathological miss anyway.
namespace
{
const CachedGlyph* acquireGlyphLocked(FT_Face face, FT_UInt pixelSize, FT_UInt glyphIdx) {
    GlyphCacheKey key { face, pixelSize, glyphIdx };
    if (auto it = s_glyphIdx.find(key); it != s_glyphIdx.end()) {
        s_glyphLru.splice(s_glyphLru.begin(), s_glyphLru, it->second);
        ++s_glyphCacheHits;
        return &s_glyphLru.front().second;
    }
    FT_Error err = FT_Load_Glyph(face, glyphIdx, FT_LOAD_RENDER);
    if (err != 0) return nullptr;
    FT_GlyphSlot g = face->glyph;
    if (g->bitmap.pitch < 0) {
        LOG_INFO("WPTextRenderer: unexpected negative pitch glyph idx=%u (skipped)",
                 (unsigned)glyphIdx);
        return nullptr;
    }
    while (s_glyphLru.size() >= kMaxGlyphCacheEntries) {
        s_glyphIdx.erase(s_glyphLru.back().first);
        s_glyphLru.pop_back();
    }
    CachedGlyph entry;
    entry.width            = g->bitmap.width;
    entry.rows             = g->bitmap.rows;
    entry.bitmap_left      = g->bitmap_left;
    entry.bitmap_top       = g->bitmap_top;
    entry.advance_x_pixels = EffectiveAdvance(g);
    entry.pixels.resize(static_cast<std::size_t>(entry.width) * entry.rows);
    const std::size_t pitch =
        static_cast<std::size_t>(g->bitmap.pitch); // sign-checked positive above
    for (u32 row = 0; row < entry.rows; ++row) {
        const uint8_t* src = g->bitmap.buffer + static_cast<std::size_t>(row) * pitch;
        std::memcpy(
            entry.pixels.data() + static_cast<std::size_t>(row) * entry.width, src, entry.width);
    }
    s_glyphLru.push_front({ key, std::move(entry) });
    s_glyphIdx[key] = s_glyphLru.begin();
    return &s_glyphLru.front().second;
}
} // namespace

namespace
{
// Default ON; WEKDE_TEXT_CJK_FALLBACK=0 opts out.  Read per call rather than
// cached in a static — the test suite toggles the var between cases, so a
// process-lifetime cache would lock in the first value seen.  The getenv cost
// (~30ns) is dwarfed by the per-call FT raster work.
bool cjkFallbackEnabled() {
    const char* env = std::getenv("WEKDE_TEXT_CJK_FALLBACK");
    return ! (env && env[0] == '0');
}

// One glyph's worth of pen movement.  The measure pass and the raster loop
// both go through this, and they have to: the measure sets startX for
// center/right alignment while the raster loop lays down the ink, so a face
// the two disagree on (Han routed to the fallback in one, .notdef in the
// other) drops the line off its anchor by the full difference in advances.
struct PenGlyph {
    const CachedGlyph* glyph;       // nullptr on FT_Load_Glyph failure
    int                kerning;     // pen delta to apply before the glyph
    FT_Face            face;        // primary face, or the CJK fallback
    bool               missing;     // primary face has no glyph for this codepoint
    bool               fellBack;    // codepoint was resolved through the CJK fallback face
    bool               advanceOnly; // a space the face lacks: no glyph, just advancePx
    int                advancePx;   // pen delta of an advance-only codepoint
};

// MUST be called under s_ftLibMutex.  `prevIdx` carries kerning state across
// calls; it comes back 0 for a glyph taken from the fallback face so the next
// pair is not kerned against a glyph index from a different font.
PenGlyph advanceGlyphLocked(FT_Face face, FT_UInt pixelSize, uint32_t cp, bool hasKerning,
                            bool cjkFallbackOn, FT_UInt& prevIdx) {
    // Explicit glyph-index lookup.  FT_Load_Char would silently substitute
    // .notdef on a miss; FT_Get_Char_Index returns 0 so we can count the miss
    // and (optionally) route to the fallback face.
    PenGlyph out { nullptr, 0, face, false, false, false, 0 };
    FT_UInt  idx     = FT_Get_Char_Index(face, cp);
    double   spaceEm = 0.0;
    if (idx == 0 && AdvanceOnlyEm(cp, spaceEm)) {
        // Not missing: the codepoint is a gap, and the face is not at fault
        // for having no ink for it.
        out.advanceOnly = true;
        out.advancePx   = static_cast<int>(std::floor(spaceEm * pixelSize + 1e-6));
        prevIdx         = 0;
        return out;
    }
    if (idx == 0) {
        out.missing = true;
        // Tier-2 CJK fallback.  Only attempted for codepoints in the Han
        // block (CJK Unified Ideographs + Hangul + Kana + CJK punctuation)
        // so Cyrillic / Arabic / Devanagari still fall through to .notdef.
        if (cjkFallbackOn && isHanCodepoint(cp)) {
            FT_Face fb = acquireFallbackFaceLocked(pixelSize);
            if (fb) {
                FT_UInt fbIdx = FT_Get_Char_Index(fb, cp);
                if (fbIdx != 0) {
                    out.face     = fb;
                    idx          = fbIdx;
                    out.fellBack = true;
                    // out.missing stays set — the primary face still lacks
                    // the glyph, and that's the font/script mismatch worth
                    // surfacing — but fellBack tells the caller a real
                    // glyph got drawn, not a .notdef box.
                }
            }
        }
    }
    // Kerning comes from the primary face's legacy `kern` table, so it only
    // means anything between two of its own glyphs.  Cross-face kerning is
    // HarfBuzz scope.
    const bool fromPrimary = out.face == face;
    out.kerning            = fromPrimary ? getKerningDelta(face, prevIdx, idx, hasKerning) : 0;
    // On a cache miss this calls FT_Load_Glyph(FT_LOAD_RENDER) and stores an
    // owned copy of the 8-bit gray bitmap + metrics + EffectiveAdvance.  On a
    // hit (second tick of a clock wallpaper, repeated digit in a line, the
    // raster half of a measure+raster pair) we get the pixels at memcpy speed.
    out.glyph = acquireGlyphLocked(out.face, pixelSize, idx);
    prevIdx   = fromPrimary ? idx : 0;
    return out;
}
} // namespace

// Measure the pixel width of a single line — kerned variant.  Must match
// the raster loop's pen advance byte-for-byte (same advanceGlyphLocked
// sequence) or right/center alignment drifts by the cumulative kerning and by
// every glyph the two passes resolved to a different face.  If FT_Load_Glyph
// fails (pathological — corrupt glyf, OOM), this measure and the raster loop
// both skip the same glyph for the same FT_Error reason, so the cumulative
// pen_x stays consistent across both paths.  The `loadGlyphFails` out-param
// accumulates into the raster-loop counter that drives the LOG_ERROR
// rate-limit; we do not double-log measurement-time failures.
//
// Both the measure and the raster pass go through acquireGlyphLocked, so
// the second-glyph-rendered-this-call hits the cache without re-issuing
// FT_Load_Glyph.  On a miss we use FT_LOAD_RENDER (one full raster +
// memcpy) instead of FT_LOAD_DEFAULT — slightly heavier per cold miss but
// it amortises the raster cost onto the next acquire (the very next call
// in the raster loop), eliminating the previous "measure with
// FT_LOAD_DEFAULT, raster with FT_LOAD_RENDER" double work.
//
// The cache stores EffectiveAdvance in the entry, so the pen advance is
// the cached integer instead of a fresh g->advance.x>>6 read.
static int MeasureLineWidth(FT_Face face, FT_UInt pixelSize, const std::string& line,
                            bool cjkFallbackOn, int& loadGlyphFails, FT_Error& lastLoadGlyphErr) {
    const bool  hasKerning = FT_HAS_KERNING(face);
    int         pen_x      = 0;
    FT_UInt     prevIdx    = 0;
    const char* p          = line.data();
    const char* end        = p + line.size();
    while (p < end) {
        uint32_t cp = WPTextRenderer::DecodeUtf8(p, end);
        if (cp == 0) break;
        // A codepoint the primary face lacks measures as whatever the raster
        // loop will draw: the fallback face's glyph when one resolves, the
        // .notdef box otherwise.
        PenGlyph g = advanceGlyphLocked(face, pixelSize, cp, hasKerning, cjkFallbackOn, prevIdx);
        pen_x += g.kerning;
        if (g.advanceOnly) {
            pen_x += g.advancePx;
            continue;
        }
        if (! g.glyph) {
            ++loadGlyphFails;
            lastLoadGlyphErr = -1; // synthetic; underlying FT error LOG_INFO'd at miss time
            continue;
        }
        pen_x += g.glyph->advance_x_pixels;
    }
    return pen_x;
}

// Unkerned MeasureLineWidth — test-only baseline for TEST_measureLineWidthNoKerning.
// Mirrors the pre-Q4 measure loop verbatim.  Do NOT delete: the kerned-vs-unkerned
// comparison test relies on this.
static int MeasureLineWidthUnkerned(FT_Face face, const std::string& line) {
    int         pen_x = 0;
    const char* p     = line.data();
    const char* end   = p + line.size();
    while (p < end) {
        uint32_t cp = WPTextRenderer::DecodeUtf8(p, end);
        if (cp == 0) break;
        if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) != 0) continue;
        pen_x += EffectiveAdvance(face->glyph);
    }
    return pen_x;
}

namespace
{
// Zeroed RGBA8 pixels (white text, alpha = coverage) for a canvas.  The Image
// below keeps the vector alive, so the bytes need no extra copy.
std::shared_ptr<std::vector<uint8_t>> makeBlankBuffer(i32 width, i32 height) {
    const usize size = static_cast<usize>(width) * static_cast<usize>(height) * 4;
    return std::make_shared<std::vector<uint8_t>>(size, 0);
}

// Wrap a canvas buffer as the Image the texture upload takes.  The captured
// shared_ptr keeps the bytes alive until the consumer releases them, typically
// right after the upload stages them.
std::shared_ptr<Image> makeRgbaImage(i32 width, i32 height,
                                     const std::shared_ptr<std::vector<uint8_t>>& buf) {
    auto  img_ptr        = std::make_shared<Image>();
    auto& img            = *img_ptr;
    img.header.width     = width;
    img.header.height    = height;
    img.header.mapWidth  = width;
    img.header.mapHeight = height;
    img.header.format    = TextureFormat::RGBA8;
    img.header.count     = 1;

    Image::Slot slot;
    slot.width  = width;
    slot.height = height;

    ImageData mipmap;
    mipmap.width  = width;
    mipmap.height = height;
    mipmap.size   = static_cast<isize>(buf->size());
    mipmap.data   = ImageDataPtr(buf->data(), [buf](uint8_t*) {
    });

    slot.mipmaps.push_back(std::move(mipmap));
    img.slots.push_back(std::move(slot));
    return img_ptr;
}

// White text, alpha = glyph coverage, max-blended where glyphs overlap.
// Pixels outside the canvas are dropped.
void blitGlyph(std::vector<uint8_t>& buf, i32 width, i32 height, const CachedGlyph& cg, i32 bx,
               i32 by) {
    for (u32 row = 0; row < cg.rows; ++row) {
        for (u32 col = 0; col < cg.width; ++col) {
            const i32 px = bx + static_cast<i32>(col);
            const i32 py = by + static_cast<i32>(row);
            if (px < 0 || px >= width || py < 0 || py >= height) continue;

            const uint8_t alpha = cg.pixels[static_cast<std::size_t>(row) * cg.width + col];
            if (alpha == 0) continue;

            const usize bidx =
                (static_cast<usize>(py) * static_cast<usize>(width) + static_cast<usize>(px)) * 4;
            buf[bidx + 0] = 255;
            buf[bidx + 1] = 255;
            buf[bidx + 2] = 255;
            buf[bidx + 3] = std::max(buf[bidx + 3], alpha);
        }
    }
}
} // namespace

namespace
{
// Rate-limited reports of glyphs the face could not give.  Called once per
// raster with that call's counts.
void logGlyphIssues(int notdefGlyphsThisCall, int fallbackGlyphsThisCall,
                    int loadGlyphFailsThisCall, FT_Error lastLoadGlyphErr,
                    const std::string& text) {
    // Rate-limited glyph-coverage log.  ~once per 32 calls that hit a
    // codepoint the primary face lacked.  Acceptable journal density for a
    // clock wallpaper that ticks through missing CJK glyphs at 1Hz (~one
    // line every 32s).  The message text distinguishes .notdef draws from
    // fallback-face resolutions (BuildGlyphCoverageMessage) — a codepoint
    // the fallback covered never hit the canvas as a box, so saying
    // ".notdef glyph emitted" for it would be false.
    if (notdefGlyphsThisCall > 0 || fallbackGlyphsThisCall > 0) {
        int n = s_missingGlyphLogTick.fetch_add(1, std::memory_order_relaxed);
        if ((n & 31) == 0) {
            if (notdefGlyphsThisCall > 0)
                s_missingGlyphLogFired.fetch_add(1, std::memory_order_relaxed);
            if (fallbackGlyphsThisCall > 0)
                s_fallbackGlyphLogFired.fetch_add(1, std::memory_order_relaxed);
            std::string msg =
                BuildGlyphCoverageMessage(notdefGlyphsThisCall, fallbackGlyphsThisCall, text);
            LOG_INFO("%s", msg.c_str());
        }
    }

    // Rate-limited FT_Load_Glyph-failure LOG_ERROR.  Distinct error class from
    // the missing-glyph LOG_INFO above: the glyph index resolved but loading
    // failed (corrupt glyf data, OOM, unsupported variable-axis combo, etc.).
    // Same 32-tick modulo rate-limit so a single corrupt font + multi-line text
    // doesn't flood the journal.  FT_Error value is included so a font packager
    // can match against freetype/fterrors.h.
    if (loadGlyphFailsThisCall > 0) {
        int n = s_loadGlyphFailLogTick.fetch_add(1, std::memory_order_relaxed);
        if ((n & 31) == 0) {
            s_loadGlyphFailLogFired.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR("WPTextRenderer: %d glyph(s) failed FT_Load_Glyph "
                      "(last FT_Error=%d) in text \"%.32s\" — "
                      "font may be corrupt or unsupported variant",
                      loadGlyphFailsThisCall,
                      (int)lastLoadGlyphErr,
                      text.c_str());
        }
    }
}
} // namespace

std::shared_ptr<Image> WPTextRenderer::RenderText(const std::string& fontData, float pointsize,
                                                  const std::string& text, i32 width, i32 height,
                                                  const std::string& halign,
                                                  const std::string& valign, i32 padding,
                                                  const TextLimits& limits) {
    // Hold the FT_Library mutex for the full body: the FT_Face created
    // below references s_ftLib internally, and a concurrent Shutdown that
    // freed the library while we still held the face would invalidate it
    // mid-raster.
    std::lock_guard<std::mutex> ftLock(s_ftLibMutex);
    if (! s_ftLib) {
        // Lazy init — scene parser shuts down after Parse(), but render
        // thread needs FreeType for dynamic text re-rasterization.
        // We're already holding s_ftLibMutex, so call FT_Init_FreeType
        // directly instead of recursing through Init() (which would
        // re-take the same mutex).
        FT_Error err = FT_Init_FreeType(&s_ftLib);
        if (err) {
            LOG_ERROR("WPTextRenderer: FreeType lazy init failed: %d", err);
            s_ftLib = nullptr;
            return nullptr;
        }
    }
    if (fontData.empty()) {
        LOG_ERROR("WPTextRenderer: empty font data");
        return nullptr;
    }
    if (width <= 0 || height <= 0) {
        LOG_ERROR("WPTextRenderer: invalid dimensions %dx%d", width, height);
        return nullptr;
    }

    // Empty text: return a fully-transparent canvas of the requested size.
    // Scripts clearing a label (e.g. wallpaper 2866203962 playervolume
    // cursorUp does `percentageLayer.text = ""`) rely on this to actually
    // blank the texture — without it the old bitmap (e.g. "100%") persists.
    if (text.empty()) return makeRgbaImage(width, height, makeBlankBuffer(width, height));

    // Convert pointsize from typographic points to pixels.
    // WE authors a scene against a 3840x2160 virtual ortho — pointsize is
    // intended to render at the native full-resolution scale, not at 96 DPI
    // of the VIEWER.  At the 2x implied "Retina"-style DPI the glyphs end
    // up the correct relative size for the reference look (comparing against
    // the YouTube capture of wallpaper 2866203962's VHS Time/Date label).
    // Net formula: points * 96/72 * 2 = points * 8/3 ≈ 2.67 × pointsize.
    // No text layer draws through here any more (see RenderTextBox).
    i32 pixelSize = static_cast<i32>(pointsize * 96.0f / 72.0f * kRasterDpiScale + 0.5f);
    if (pixelSize < 4) pixelSize = 4;

    // Cached FT_Face acquisition.  Replaces per-call
    // FT_New_Memory_Face + FT_Set_Pixel_Sizes + FT_Done_Face with an LRU
    // lookup under s_ftLibMutex (already held).  The cache owns the face;
    // we do NOT FT_Done_Face it here.
    FT_Face face = acquireFaceLocked(fontData, static_cast<FT_UInt>(pixelSize));
    if (! face) return nullptr;

    i32 usableW = width - padding * 2;
    i32 usableH = height - padding * 2;
    if (usableW < 1) usableW = 1;
    if (usableH < 1) usableH = 1;

    // Allocate RGBA buffer (white text, alpha = coverage).  Own via a
    // shared_ptr<vector> so the final ImageDataPtr can keep the bytes alive
    // without an extra new[]+memcpy.  `buf` stays a reference so the existing
    // raster body (buf[idx + n] = ...) is unchanged.  The vector is never
    // resize()/reserve()-ed after construction; bufHolder->data() is stable
    // for its lifetime.
    auto  bufHolder = makeBlankBuffer(width, height);
    auto& buf       = *bufHolder;

    i32 ascender  = static_cast<i32>(face->size->metrics.ascender >> 6);
    i32 descender = static_cast<i32>(face->size->metrics.descender >> 6); // negative
    i32 lineH     = ascender - descender;

    // Unlimited text keeps the plain '\n' split; limits go through the
    // measuring layout so rows fit the wrap width and the row cap.  The
    // layout's measuring has its own failure counters: the raster loop below
    // reports glyph failures once per call and must not count them twice.
    const i32                wrapW = TextCanvasWrapWidth(limits, width, padding);
    std::vector<std::string> lines;
    if (wrapW == 0 && limits.maxRows == 0) {
        lines = SplitLines(text);
    } else {
        const bool cjkOn        = cjkFallbackEnabled();
        int        measureFails = 0;
        FT_Error   measureErr   = 0;
        lines                   = LayoutTextLines(
            text, wrapW, limits.maxRows, limits.useEllipsis, [&](const std::string& s) {
                return MeasureLineWidth(
                    face, static_cast<FT_UInt>(pixelSize), s, cjkOn, measureFails, measureErr);
            });
        // Width and row limits are inferred from authored scenes; when a
        // layer wraps or cuts wrongly, these are the numbers to check.
        LOG_INFO("text layout: limitWidth=%d maxWidth=%.1f wrapW=%d maxRows=%d ellipsis=%d "
                 "canvas=%dx%d padding=%d rows=%zu text='%.40s'",
                 limits.limitWidth ? 1 : 0,
                 static_cast<double>(limits.maxWidth),
                 wrapW,
                 limits.maxRows,
                 limits.useEllipsis ? 1 : 0,
                 width,
                 height,
                 padding,
                 lines.size(),
                 text.c_str());
    }
    i32 totalH = lineH * static_cast<i32>(lines.size());

    // Vertical start position (baseline of first line)
    i32 startY;
    if (valign == "top") {
        startY = padding + ascender;
    } else if (valign == "bottom") {
        startY = height - padding - totalH + ascender;
    } else { // center
        startY = padding + (usableH - totalH) / 2 + ascender;
    }

    // Kerning is queried once per call (cheap — single FT_HAS_KERNING flag
    // bit).  Both MeasureLineWidth and the raster loop honour the same
    // hasKerning verdict so alignment stays in sync.
    const bool hasKerning             = FT_HAS_KERNING(face);
    int        notdefGlyphsThisCall   = 0; // no glyph in any face; .notdef drawn
    int        fallbackGlyphsThisCall = 0; // resolved through the CJK fallback face
    int        loadGlyphFailsThisCall = 0;
    FT_Error   lastLoadGlyphErr       = 0;
    const bool cjkFallbackOn          = cjkFallbackEnabled();

    for (usize li = 0; li < lines.size(); ++li) {
        const auto& line = lines[li];
        if (line.empty()) continue;

        i32 lineWidth = MeasureLineWidth(face,
                                         static_cast<FT_UInt>(pixelSize),
                                         line,
                                         cjkFallbackOn,
                                         loadGlyphFailsThisCall,
                                         lastLoadGlyphErr);
        if (wrapW > 0 || limits.maxRows > 0)
            LOG_INFO("text layout row %zu: measured=%d wrapW=%d pixelSize=%d '%.40s'",
                     li,
                     lineWidth,
                     wrapW,
                     pixelSize,
                     line.c_str());

        // Horizontal offset
        i32 startX;
        if (halign == "left") {
            startX = padding;
        } else if (halign == "right") {
            startX = padding + usableW - lineWidth;
        } else { // center
            startX = padding + (usableW - lineWidth) / 2;
        }

        i32 baselineY = startY + static_cast<i32>(li) * lineH;
        i32 pen_x     = startX;
        // Track previous glyph index for FT_Get_Kerning.  Reset per line —
        // kerning across a newline is not a thing.
        FT_UInt prevIdx = 0;

        const char* p   = line.data();
        const char* end = p + line.size();
        while (p < end) {
            uint32_t cp = WPTextRenderer::DecodeUtf8(p, end);
            if (cp == 0) break;
            // Same resolution MeasureLineWidth ran, so the pen lands where
            // the alignment maths assumed it would.
            PenGlyph g = advanceGlyphLocked(
                face, static_cast<FT_UInt>(pixelSize), cp, hasKerning, cjkFallbackOn, prevIdx);
            if (g.missing) {
                if (g.fellBack)
                    ++fallbackGlyphsThisCall;
                else
                    ++notdefGlyphsThisCall;
            }
            pen_x += g.kerning;
            if (g.advanceOnly) {
                pen_x += g.advancePx;
                continue;
            }
            // nullptr means a pathological FT_Load_Glyph failure (corrupt
            // glyf, OOM); the rate-limited LOG_ERROR fires after the loop.
            const CachedGlyph* cg = g.glyph;
            if (! cg) {
                ++loadGlyphFailsThisCall;
                lastLoadGlyphErr = -1;
                continue;
            }

            i32 bx = pen_x + cg->bitmap_left;
            i32 by = baselineY - cg->bitmap_top;

            blitGlyph(buf, width, height, *cg, bx, by);
            pen_x += cg->advance_x_pixels;
        }
    }

    logGlyphIssues(notdefGlyphsThisCall,
                   fallbackGlyphsThisCall,
                   loadGlyphFailsThisCall,
                   lastLoadGlyphErr,
                   text);

    // NB: no FT_Done_Face — face is owned by the LRU cache; Shutdown purges.

    auto img_ptr = makeRgbaImage(width, height, bufHolder);

    LOG_DEBUG("WPTextRenderer: rasterized %dx%d, %zu lines, pointsize=%.0f, text=\"%s\"",
              width,
              height,
              lines.size(),
              pointsize,
              text.c_str());

    // Optional debug dump — set WEKDE_TEXT_DUMP_DIR=/tmp/foo to write each
    // rasterized text bitmap to PPM for diagnosis.
    if (const char* dumpDir = std::getenv("WEKDE_TEXT_DUMP_DIR")) {
        static std::atomic<int> s_dumpSeq { 0 };
        int                     n = s_dumpSeq.fetch_add(1) + 1;
        char                    path[512];
        std::snprintf(path,
                      sizeof(path),
                      "%s/text_%04d_%dx%d_p%d.ppm",
                      dumpDir,
                      n,
                      width,
                      height,
                      (int)(pointsize + 0.5f));
        FILE* fp = std::fopen(path, "wb");
        if (fp) {
            std::fprintf(fp, "P6\n%d %d\n255\n", width, height);
            // RGBA → RGB with alpha as visible white-on-black
            std::vector<uint8_t> rgb(static_cast<usize>(width) * static_cast<usize>(height) * 3);
            for (usize i = 0; i < static_cast<usize>(width) * static_cast<usize>(height); ++i) {
                uint8_t a      = buf[i * 4 + 3];
                rgb[i * 3]     = a;
                rgb[i * 3 + 1] = a;
                rgb[i * 3 + 2] = a;
            }
            std::fwrite(rgb.data(), 1, rgb.size(), fp);
            std::fclose(fp);
        }
    }

    return img_ptr;
}

namespace
{
// Init FreeType if the scene parser has already shut it down.  MUST be called
// under s_ftLibMutex.
bool ensureFtLibLocked() {
    if (s_ftLib) return true;
    const FT_Error err = FT_Init_FreeType(&s_ftLib);
    if (err) {
        LOG_ERROR("WPTextRenderer: FreeType lazy init failed: %d", err);
        s_ftLib = nullptr;
        return false;
    }
    return true;
}

// Pixel size the face is set to for a given em: the em rounded to a pixel.
FT_UInt facePixelSize(double emUnits, double pxPerUnit) {
    return static_cast<FT_UInt>(std::max<long>(4, std::lround(emUnits * pxPerUnit)));
}

// The layout's width for one codepoint, in layer units.  A codepoint the
// primary face lacks but the CJK fallback face has is as wide as the glyph
// the raster will draw; anything else is the unhinted advance of the primary
// face (a .notdef box when it has none).  MUST be called under s_ftLibMutex.
i32 layoutAdvanceLocked(FT_Face face, FT_UInt pixelSize, uint32_t cp, double emUnits,
                        double pxPerUnit, bool cjkFallbackOn) {
    if (cjkFallbackOn && FT_Get_Char_Index(face, cp) == 0) {
        FT_UInt        prev = 0;
        const PenGlyph g    = advanceGlyphLocked(face, pixelSize, cp, false, true, prev);
        if (g.fellBack && g.glyph)
            return static_cast<i32>(std::floor(g.glyph->advance_x_pixels / pxPerUnit + 1e-6));
    }
    return TextGlyphAdvance(face, cp, emUnits);
}

// A row's width in layer units, advances cached per codepoint for the call.
class RowMeasure {
public:
    RowMeasure(FT_Face face, FT_UInt pixelSize, double emUnits, double pxPerUnit, bool cjkOn)
        : m_face(face),
          m_pixelSize(pixelSize),
          m_em(emUnits),
          m_pxPerUnit(pxPerUnit),
          m_cjk(cjkOn) {}

    i32 advance(uint32_t cp) {
        auto it = m_cache.find(cp);
        if (it != m_cache.end()) return it->second;
        const i32 a = layoutAdvanceLocked(m_face, m_pixelSize, cp, m_em, m_pxPerUnit, m_cjk);
        m_cache.emplace(cp, a);
        return a;
    }

    i32 width(const std::string& row) {
        const char* p   = row.data();
        const char* end = p + row.size();
        i32         w   = 0;
        while (p < end) w += advance(WPTextRenderer::DecodeUtf8(p, end));
        return w;
    }

private:
    FT_Face                           m_face;
    FT_UInt                           m_pixelSize;
    double                            m_em;
    double                            m_pxPerUnit;
    bool                              m_cjk;
    std::unordered_map<uint32_t, i32> m_cache;
};

TextBoxLayout layoutBoxLocked(RowMeasure& measure, FT_Face face, double emUnits,
                              const std::string& text, const TextLimits& limits) {
    return LayoutTextBoxWith(text, limits, TextRowPitch(face, emUnits), [&](const std::string& s) {
        return measure.width(s);
    });
}
} // namespace

TextBoxExtent WPTextRenderer::MeasureTextBox(const std::string& fontData, float pointsize,
                                             double unitsPerPoint, const std::string& text,
                                             const TextLimits& limits) {
    std::lock_guard<std::mutex> ftLock(s_ftLibMutex);
    if (fontData.empty() || ! ensureFtLibLocked()) return {};

    const double  em        = TextEmUnits(pointsize, unitsPerPoint);
    const FT_UInt pixelSize = facePixelSize(em, 1.0);
    FT_Face       face      = acquireFaceLocked(fontData, pixelSize);
    if (! face) return {};

    const bool cjkOn = cjkFallbackEnabled();
    RowMeasure measure(face, pixelSize, em, 1.0, cjkOn);
    const auto layout = layoutBoxLocked(measure, face, em, text, limits);
    return { layout.contentWidth, layout.contentHeight, layout.rowPitch };
}

std::shared_ptr<Image> WPTextRenderer::RenderTextBox(const std::string& fontData, float pointsize,
                                                     double unitsPerPoint, const std::string& text,
                                                     const TextCanvasPlan& plan,
                                                     const std::string&    halign,
                                                     const std::string&    valign,
                                                     const TextLimits& limits, TextBoxFit* fit) {
    // Held for the whole body for the reason RenderText explains.
    std::lock_guard<std::mutex> ftLock(s_ftLibMutex);
    if (! ensureFtLibLocked()) return nullptr;
    if (fontData.empty()) {
        LOG_ERROR("WPTextRenderer: empty font data");
        return nullptr;
    }
    if (plan.texW <= 0 || plan.texH <= 0) {
        LOG_ERROR("WPTextRenderer: invalid dimensions %dx%d", plan.texW, plan.texH);
        return nullptr;
    }
    if (fit) *fit = {};

    const double  em        = TextEmUnits(pointsize, unitsPerPoint);
    const double  r         = plan.pxPerUnit;
    const FT_UInt pixelSize = facePixelSize(em, r);
    FT_Face       face      = acquireFaceLocked(fontData, pixelSize);
    if (! face) return nullptr;

    auto bufHolder = makeBlankBuffer(plan.texW, plan.texH);
    // Empty text clears the canvas: a script blanking a label relies on it.
    if (text.empty()) return makeRgbaImage(plan.texW, plan.texH, bufHolder);

    const bool cjkOn = cjkFallbackEnabled();
    RowMeasure measure(face, pixelSize, em, r, cjkOn);
    const auto layout = layoutBoxLocked(measure, face, em, text, limits);
    if (fit) {
        fit->neededW  = layout.contentWidth;
        fit->neededH  = layout.contentHeight;
        fit->overflow = ! TextFitsCanvas(plan, layout.contentWidth, layout.contentHeight);
    }

    const i32    rows    = static_cast<i32>(layout.rows.size());
    const double pitchPx = layout.rowPitch * r;
    const i32    ascent  = static_cast<i32>(face->size->metrics.ascender >> 6);
    const double usableW = std::max<i32>(1, plan.texW - 2 * plan.marginXPx);
    const double usableH = std::max<i32>(1, plan.texH - 2 * plan.marginYPx);
    const double totalH  = pitchPx * rows;
    double       top;
    if (valign == "top")
        top = plan.marginYPx;
    else if (valign == "bottom")
        top = plan.texH - plan.marginYPx - totalH;
    else
        top = plan.marginYPx + (usableH - totalH) / 2.0;

    int      notdefGlyphs   = 0;
    int      fallbackGlyphs = 0;
    int      loadFails      = 0;
    FT_Error lastLoadErr    = 0;
    for (i32 li = 0; li < rows; ++li) {
        const std::string& row = layout.rows[static_cast<usize>(li)];
        if (row.empty()) continue;

        const double rowPx = measure.width(row) * r;
        double       pen;
        if (halign == "left")
            pen = plan.marginXPx;
        else if (halign == "right")
            pen = plan.marginXPx + usableW - rowPx;
        else
            pen = plan.marginXPx + (usableW - rowPx) / 2.0;
        const i32 baseline = static_cast<i32>(std::lround(top + li * pitchPx)) + ascent;

        const char* p       = row.data();
        const char* end     = p + row.size();
        FT_UInt     prevIdx = 0;
        while (p < end) {
            const uint32_t cp = WPTextRenderer::DecodeUtf8(p, end);
            if (cp == 0) break;
            const PenGlyph g = advanceGlyphLocked(face, pixelSize, cp, false, cjkOn, prevIdx);
            if (g.missing) {
                if (g.fellBack)
                    ++fallbackGlyphs;
                else
                    ++notdefGlyphs;
            }
            if (g.advanceOnly) {
                // Nothing to draw; the layout's width below moves the pen.
            } else if (g.glyph) {
                blitGlyph(*bufHolder,
                          plan.texW,
                          plan.texH,
                          *g.glyph,
                          static_cast<i32>(std::lround(pen)) + g.glyph->bitmap_left,
                          baseline - g.glyph->bitmap_top);
            } else {
                ++loadFails;
                lastLoadErr = -1;
            }
            // The layout's width, not the hinted bitmap's: the canvas was
            // planned from it.
            pen += measure.advance(cp) * r;
        }
    }
    logGlyphIssues(notdefGlyphs, fallbackGlyphs, loadFails, lastLoadErr, text);

    return makeRgbaImage(plan.texW, plan.texH, bufHolder);
}

// -------- test-only accessors --------
//
// All four "measure" / "host kerning" probes build a one-shot FT_Face via
// FT_New_Memory_Face → FT_Done_Face rather than going through Q2's LRU.
// Going through the LRU would inflate cache-size in the FT_Face cache test
// suite; the one-shot face cost is acceptable for a test path that runs
// O(10) times per binary.

int WPTextRenderer::TEST_measureLineWidthWithKerning(const std::string& fontData, float pointsize,
                                                     const std::string& line) {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    if (! s_ftLib) {
        FT_Error err = FT_Init_FreeType(&s_ftLib);
        if (err) return -1;
    }
    i32 pixelSize = static_cast<i32>(pointsize * 96.0f / 72.0f * kRasterDpiScale + 0.5f);
    if (pixelSize < 4) pixelSize = 4;
    FT_Face  face = nullptr;
    FT_Error err  = FT_New_Memory_Face(s_ftLib,
                                       reinterpret_cast<const FT_Byte*>(fontData.data()),
                                       static_cast<FT_Long>(fontData.size()),
                                       0,
                                       &face);
    if (err || ! face) return -1;
    FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(pixelSize));
    int      loadFails = 0;
    FT_Error lastErr   = 0;
    int      w         = MeasureLineWidth(
        face, static_cast<FT_UInt>(pixelSize), line, cjkFallbackEnabled(), loadFails, lastErr);
    // Glyph cache invariant: purge entries keyed on this throwaway face
    // before we free it, otherwise the next acquireGlyphLocked hits a
    // dangling pointer.  Same guard as the LRU face-eviction branch.
    purgeGlyphsForFaceLocked(face);
    FT_Done_Face(face);
    return w;
}

int WPTextRenderer::TEST_measureLineWidthNoKerning(const std::string& fontData, float pointsize,
                                                   const std::string& line) {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    if (! s_ftLib) {
        FT_Error err = FT_Init_FreeType(&s_ftLib);
        if (err) return -1;
    }
    i32 pixelSize = static_cast<i32>(pointsize * 96.0f / 72.0f * kRasterDpiScale + 0.5f);
    if (pixelSize < 4) pixelSize = 4;
    FT_Face  face = nullptr;
    FT_Error err  = FT_New_Memory_Face(s_ftLib,
                                       reinterpret_cast<const FT_Byte*>(fontData.data()),
                                       static_cast<FT_Long>(fontData.size()),
                                       0,
                                       &face);
    if (err || ! face) return -1;
    FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(pixelSize));
    int w = MeasureLineWidthUnkerned(face, line);
    FT_Done_Face(face);
    return w;
}

void WPTextRenderer::TEST_resetKerningProbeCounter() {
    s_kerningProbeCount.store(0, std::memory_order_relaxed);
}

int WPTextRenderer::TEST_getKerningProbeCount() {
    return s_kerningProbeCount.load(std::memory_order_relaxed);
}

bool WPTextRenderer::TEST_hostFontHasKerning(const std::string& fontData) {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    if (! s_ftLib) {
        FT_Error err = FT_Init_FreeType(&s_ftLib);
        if (err) return false;
    }
    FT_Face  face = nullptr;
    FT_Error err  = FT_New_Memory_Face(s_ftLib,
                                       reinterpret_cast<const FT_Byte*>(fontData.data()),
                                       static_cast<FT_Long>(fontData.size()),
                                       0,
                                       &face);
    if (err || ! face) return false;
    bool hk = FT_HAS_KERNING(face);
    FT_Done_Face(face);
    return hk;
}

void WPTextRenderer::TEST_resetFallbackProbeCounter() {
    s_fallbackProbeCount.store(0, std::memory_order_relaxed);
}

int WPTextRenderer::TEST_getFallbackProbeCount() {
    return s_fallbackProbeCount.load(std::memory_order_relaxed);
}

void WPTextRenderer::TEST_resetFallbackResolveCounter() {
    s_fallbackResolveCount.store(0, std::memory_order_relaxed);
}

int WPTextRenderer::TEST_getFallbackResolveCount() {
    return s_fallbackResolveCount.load(std::memory_order_relaxed);
}

void WPTextRenderer::TEST_setCJKFallbackResolver(std::string (*resolver)()) {
    std::lock_guard<std::mutex> lock(s_ftLibMutex);
    s_cjkResolverOverride = resolver;
}

void WPTextRenderer::TEST_resetMissingGlyphLogCounter() {
    s_missingGlyphLogTick.store(0, std::memory_order_relaxed);
    s_missingGlyphLogFired.store(0, std::memory_order_relaxed);
    s_fallbackGlyphLogFired.store(0, std::memory_order_relaxed);
}

int WPTextRenderer::TEST_getMissingGlyphLogCount() {
    return s_missingGlyphLogFired.load(std::memory_order_relaxed);
}

int WPTextRenderer::TEST_getFallbackGlyphLogCount() {
    return s_fallbackGlyphLogFired.load(std::memory_order_relaxed);
}

void WPTextRenderer::TEST_resetLoadGlyphFailLogCounter() {
    s_loadGlyphFailLogTick.store(0, std::memory_order_relaxed);
    s_loadGlyphFailLogFired.store(0, std::memory_order_relaxed);
}

int WPTextRenderer::TEST_getLoadGlyphFailLogCount() {
    return s_loadGlyphFailLogFired.load(std::memory_order_relaxed);
}

} // namespace wallpaper
