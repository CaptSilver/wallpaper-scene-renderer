#include <doctest.h>
#include <cmath>
#include <limits>

#include "Scene/TextCanvasPlan.h"

using namespace wallpaper;

namespace
{
TextLimits limitsOf(bool width, float maxWidth, i32 maxRows) {
    TextLimits l;
    l.limitWidth = width;
    l.maxWidth   = maxWidth;
    l.maxRows    = maxRows;
    return l;
}
} // namespace

TEST_SUITE("TextCanvasPlan") {
    // 30 units per em, 40 per row.  An unlimited layer has to hold text that
    // grows later, so it gets 16 ems by two rows even when it starts shorter.
    TEST_CASE("an unlimited layer gets the floor box") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        CHECK(p.boxW == 480);
        CHECK(p.boxH == 80);
    }

    TEST_CASE("the floor never shrinks a larger initial text") {
        auto p = PlanTextCanvas(900, 200, 40, 30.0, TextLimits {});
        CHECK(p.boxW == 900);
        CHECK(p.boxH == 200);
    }

    TEST_CASE("both limits give the limit box") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 1272.0f, 22));
        CHECK(p.boxW == 1272);
        CHECK(p.boxH == 22 * 40);
    }

    // A limit bounds its own axis only; the other axis keeps the floor.
    TEST_CASE("a width limit alone bounds the width and keeps the row floor") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 600.0f, 0));
        CHECK(p.boxW == 600);
        CHECK(p.boxH == 80);
    }

    TEST_CASE("a row limit alone bounds the height and keeps the width floor") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(false, 0.0f, 3));
        CHECK(p.boxW == 480);
        CHECK(p.boxH == 120);
    }

    TEST_CASE("an initial text wider than the limit box still fits") {
        // A single glyph can be wider than maxwidth.
        auto p = PlanTextCanvas(700, 40, 40, 30.0, limitsOf(true, 600.0f, 1));
        CHECK(p.boxW == 700);
    }

    // The canvas keeps a margin all round so ink that overhangs the layout box
    // (negative bearings, italics, stacked accents) is not cut off.
    TEST_CASE("the canvas adds a margin of half a row on every side") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        CHECK(p.marginX == 20);
        CHECK(p.marginY == 20);
        CHECK(p.unitsW == 480 + 40);
        CHECK(p.unitsH == 80 + 40);
        CHECK(p.texW == p.unitsW);
        CHECK(p.texH == p.unitsH);
        CHECK(p.marginXPx == 20);
        CHECK(p.marginYPx == 20);
        CHECK(p.pxPerUnit == doctest::Approx(1.0f));
    }

    // The floor is headroom for later growth; it must not cost resolution the
    // initial text or an authored limit did not ask for.
    TEST_CASE("the growth floor alone never forces a reduced scale") {
        auto p = PlanTextCanvas(300, 100, 100, 408.3, TextLimits {});
        CHECK(p.pxPerUnit == doctest::Approx(1.0f));
        CHECK(p.texW <= kMaxTextCanvasSide);
        CHECK(p.texH <= kMaxTextCanvasSide);
    }

    TEST_CASE("an oversized box is drawn at a reduced scale on a capped canvas") {
        // Pixels notepad: 1272 wide, 22 rows.  Make it wider than the cap.
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 8000.0f, 30));
        CHECK(p.texW <= kMaxTextCanvasSide);
        CHECK(p.texH <= kMaxTextCanvasSide);
        CHECK(p.texW == kMaxTextCanvasSide);
        CHECK(p.pxPerUnit < 1.0f);
        // The card stays in layer units.
        CHECK(p.unitsW == 8000 + 40);
        CHECK(p.unitsH == 30 * 40 + 40);
        // One scale for both axes, so glyphs are not squashed.
        CHECK(static_cast<float>(p.texH) / static_cast<float>(p.unitsH) ==
              doctest::Approx(p.pxPerUnit).epsilon(0.01));
    }

    TEST_CASE("the taller axis sets the reduced scale") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 600.0f, 200));
        CHECK(p.texH == kMaxTextCanvasSide);
        CHECK(p.texW < kMaxTextCanvasSide);
        CHECK(p.pxPerUnit < 1.0f);
    }

    TEST_CASE("a margin scales with the canvas when capped") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 8000.0f, 30));
        CHECK(p.marginXPx == std::lround(static_cast<float>(p.marginX) * p.pxPerUnit));
        CHECK(p.marginYPx == std::lround(static_cast<float>(p.marginY) * p.pxPerUnit));
    }

    TEST_CASE("a layout that fits the canvas is not an overflow") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        CHECK(TextFitsCanvas(p, 480, 80));
        CHECK(TextFitsCanvas(p, 100, 40));
    }

    TEST_CASE("a layout wider or taller than the box overflows") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        CHECK_FALSE(TextFitsCanvas(p, 481, 80));
        CHECK_FALSE(TextFitsCanvas(p, 480, 81));
    }

    TEST_CASE("a degenerate empty layout still gets a drawable canvas") {
        auto p = PlanTextCanvas(0, 0, 0, 0.0, TextLimits {});
        CHECK(p.texW >= 1);
        CHECK(p.texH >= 1);
    }

    // ---- growth ----

    // 30 units per em, 40 per row: the unlimited floor box is 480 x 80.
    TEST_CASE("growth grows only the axis that overflowed") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 100, 200, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.grew);
        CHECK(g.plan.boxW == base.boxW);
        CHECK(g.plan.boxH > base.boxH);
    }

    TEST_CASE("doubling growth at least doubles the overflowing axis and holds the need") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 600, 40, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.plan.boxW >= 2 * base.boxW);
        CHECK(g.plan.boxW >= 600);
        // Rows are whole row pitches.
        auto g2 = GrowTextCanvas(base, 100, 100, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g2.plan.boxH % 40 == 0);
        CHECK(g2.plan.boxH >= 2 * base.boxH);
    }

    TEST_CASE("growth at least doubles the overflowing axis, in whole ems") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 500, 80, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.grew);
        CHECK(g.plan.boxW >= 500);
        CHECK(g.plan.boxW >= 2 * base.boxW);
        CHECK(g.plan.boxW % 30 == 0);
        CHECK(g.plan.boxH == base.boxH);
    }

    TEST_CASE("growth never shrinks an axis") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 10, 400, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.plan.boxW == base.boxW);
        CHECK(g.plan.boxH >= base.boxH);
    }

    TEST_CASE("growth of text that already fits changes nothing") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 480, 80, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK_FALSE(g.grew);
        CHECK(g.plan.texW == base.texW);
        CHECK(g.plan.unitsH == base.unitsH);
    }

    // A script appending one character per step must not re-allocate the
    // texture each time.
    TEST_CASE("a typewriter sequence grows logarithmically often") {
        auto base   = PlanTextCanvas(18, 40, 40, 30.0, TextLimits {});
        auto cur    = base;
        int  events = 0;
        for (int chars = 1; chars <= 800; ++chars) {
            const i32 need = chars * 18;
            if (TextFitsCanvas(cur, need, 40)) continue;
            auto g = GrowTextCanvas(cur, need, 40, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
            REQUIRE(g.grew);
            cur = g.plan;
            ++events;
        }
        CHECK(events <= 7);
        CHECK(TextFitsCanvas(cur, 800 * 18, 40));
    }

    TEST_CASE("past the cap the texture stays at the side limit and the scale drops") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 6000, 40, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.plan.boxW >= 6000);
        CHECK(g.plan.texW == kMaxTextCanvasSide);
        CHECK(g.plan.pxPerUnit < 1.0f);
        CHECK(g.plan.pxPerUnit == doctest::Approx(static_cast<float>(kMaxTextCanvasSide) /
                                                  static_cast<float>(g.plan.unitsW))
                                      .epsilon(0.001));
    }

    TEST_CASE("the unit limit stops growth and reports it") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 50000, 40, 40, 30.0, 1000, kMaxTextGrowUnits);
        CHECK(g.capped);
        CHECK(g.plan.boxW == 1000);
    }

    TEST_CASE("a limit below the current box never shrinks it") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 900, 40, 40, 30.0, 100, kMaxTextGrowUnits);
        CHECK(g.plan.boxW == base.boxW);
        CHECK(g.capped);
        CHECK_FALSE(g.grew);
    }

    // Pixels "Log 3": a 600x84 box, text needing 810x672 (16 rows of 42).
    TEST_CASE("a log layer that outgrows its box ends up holding all its rows") {
        auto base = PlanTextCanvas(40, 42, 42, 36.0, limitsOf(true, 600.0f, 0));
        CHECK(base.boxW == 600);
        auto g = GrowTextCanvas(base, 810, 672, 42, 36.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(TextFitsCanvas(g.plan, 810, 672));
        CHECK(g.plan.boxH >= 16 * 42);
    }

    // Sailor Moon: width limit 727, needed 637x204 in a 727x102 box.
    TEST_CASE("a title that needs more rows keeps its width and grows its height") {
        auto base = PlanTextCanvas(40, 51, 51, 40.0, limitsOf(true, 727.0f, 0));
        base.boxH = 102;
        base      = FinishTextCanvasPlan(base.boxW, base.boxH, base.marginX, base.marginY);
        auto g    = GrowTextCanvas(base, 637, 204, 51, 40.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.plan.boxW == 727);
        CHECK(g.plan.boxH >= 204);
    }

    TEST_CASE("growth keeps the margin") {
        auto base = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto g    = GrowTextCanvas(base, 900, 400, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.plan.marginX == base.marginX);
        CHECK(g.plan.marginY == base.marginY);
        CHECK(g.plan.unitsW == g.plan.boxW + 2 * g.plan.marginX);
        CHECK(g.plan.unitsH == g.plan.boxH + 2 * g.plan.marginY);
    }

    TEST_CASE("FinishTextCanvasPlan derives the whole plan from box and margins") {
        auto p = FinishTextCanvasPlan(100, 60, 5, 8);
        CHECK(p.unitsW == 110);
        CHECK(p.unitsH == 76);
        CHECK(p.texW == 110);
        CHECK(p.texH == 76);
        CHECK(p.marginXPx == 5);
        CHECK(p.marginYPx == 8);
        CHECK(p.pxPerUnit == doctest::Approx(1.0f));
    }

    // ---- pointsize change ----

    TEST_CASE("a larger pointsize re-plans and keeps what the old box held") {
        auto cur = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto p   = ReplanForPointsize(cur, 200, 80, 80, 60.0, TextLimits {});
        CHECK(p.boxW >= cur.boxW);
        CHECK(p.boxH >= cur.boxH);
        CHECK(p.boxW == 960); // 16 ems of the new size
        CHECK(p.marginX == 40);
        CHECK(p.marginY == 40);
    }

    TEST_CASE("a pointsize re-plan stays inside the growth budget") {
        auto cur    = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        bool capped = false;
        auto p = ReplanForPointsize(cur, 200, 80, 80, 417.0, TextLimits {}, 1920, 1080, &capped);
        CHECK(p.boxW <= 1920);
        CHECK(p.boxH <= 1080);
        CHECK(p.boxW >= cur.boxW);
        CHECK(capped);
    }

    TEST_CASE("a pointsize re-plan never shrinks a box already past the budget") {
        auto cur = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto p   = ReplanForPointsize(cur, 200, 80, 80, 417.0, TextLimits {}, 100, 10);
        CHECK(p.boxW == cur.boxW);
        CHECK(p.boxH == cur.boxH);
    }

    TEST_CASE("a smaller pointsize keeps the extent") {
        auto cur = PlanTextCanvas(100, 40, 80, 60.0, TextLimits {});
        auto p   = ReplanForPointsize(cur, 50, 20, 20, 15.0, TextLimits {});
        CHECK(p.boxW == cur.boxW);
        CHECK(p.boxH == cur.boxH);
        CHECK(p.marginX == cur.marginX);
        CHECK(p.marginY == cur.marginY);
        CHECK(p.texW == cur.texW);
        CHECK(p.texH == cur.texH);
    }

    // ---- padding ----

    TEST_CASE("padding sets the margin on its own axis") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 50, 10 });
        CHECK(p.marginX == 50);
        CHECK(p.marginY == 10);
        CHECK(p.unitsW == p.boxW + 100);
        CHECK(p.unitsH == p.boxH + 20);
        CHECK(p.marginXPx == 50);
        CHECK(p.marginYPx == 10);
    }

    TEST_CASE("a zero padding axis keeps the half-row margin") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 0, 10 });
        CHECK(p.marginX == 20);
        CHECK(p.marginY == 10);
    }

    TEST_CASE("padding leaves the box itself alone") {
        auto bare   = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {});
        auto padded = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 50, 10 });
        CHECK(padded.boxW == bare.boxW);
        CHECK(padded.boxH == bare.boxH);
    }

    TEST_CASE("margins scale with the canvas when capped") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 8000.0f, 30), { 50, 10 });
        REQUIRE(p.pxPerUnit < 1.0f);
        CHECK(p.marginXPx == std::lround(50 * p.pxPerUnit));
        CHECK(p.marginYPx == std::lround(10 * p.pxPerUnit));
    }

    TEST_CASE("growth and a pointsize re-plan keep each axis's margin") {
        auto cur = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 50, 10 });
        auto g   = GrowTextCanvas(cur, 9000, 800, 40, 30.0, kMaxTextGrowUnits, kMaxTextGrowUnits);
        CHECK(g.plan.marginX == 50);
        CHECK(g.plan.marginY == 10);
        auto r = ReplanForPointsize(cur, 200, 80, 80, 60.0, TextLimits {});
        CHECK(r.marginX == 50);
        CHECK(r.marginY == 40);
    }

    TEST_CASE("a pointsize re-plan forwards explicit authored padding") {
        auto cur = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 50, 10 });
        auto r   = ReplanForPointsize(cur,
                                      200,
                                      80,
                                      80,
                                      60.0,
                                      TextLimits {},
                                      kMaxTextGrowUnits,
                                      kMaxTextGrowUnits,
                                      nullptr,
                                      TextPadding { 50, 10 });
        CHECK(r.marginX == 50);
        CHECK(r.marginY == 10);

        auto mixedCur = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 0, 10 });
        auto mixed    = ReplanForPointsize(mixedCur,
                                           200,
                                           80,
                                           80,
                                           60.0,
                                           TextLimits {},
                                           kMaxTextGrowUnits,
                                           kMaxTextGrowUnits,
                                           nullptr,
                                           TextPadding { 0, 10 });
        CHECK(mixed.marginX == 40);
        CHECK(mixed.marginY == 10);
    }

    TEST_CASE("huge padding clamps to the growth limit without overflowing canvas units") {
        auto p = PlanTextCanvas(100, 40, 40, 30.0, TextLimits {}, { 2000000000, 2000000000 });
        CHECK(p.marginX >= 0);
        CHECK(p.marginX <= kMaxTextGrowUnits);
        CHECK(p.marginY >= 0);
        CHECK(p.marginY <= kMaxTextGrowUnits);
        CHECK(p.unitsW > 0);
        CHECK(p.unitsH > 0);
        CHECK(p.texW >= 1);
        CHECK(p.texW <= kMaxTextCanvasSide);
        CHECK(p.texH >= 1);
        CHECK(p.texH <= kMaxTextCanvasSide);
        CHECK(p.marginXPx >= 0);
        CHECK(p.marginYPx >= 0);
        CHECK(p.pxPerUnit > 0.0f);
    }

    TEST_CASE("huge or non-finite emUnits and limits stay within canvas bounds") {
        const double inf = std::numeric_limits<double>::infinity();
        const double nan = std::numeric_limits<double>::quiet_NaN();

        for (double em : { 1e12, inf, -inf, nan }) {
            auto p = PlanTextCanvas(100, 40, 40, em, TextLimits {});
            CHECK(p.boxW >= 1);
            CHECK(p.boxH >= 1);
            CHECK(p.unitsW > 0);
            CHECK(p.unitsH > 0);
            CHECK(p.texW >= 1);
            CHECK(p.texW <= kMaxTextCanvasSide);
            CHECK(p.texH >= 1);
            CHECK(p.texH <= kMaxTextCanvasSide);
            CHECK(p.pxPerUnit > 0.0f);
        }

        auto pLim = PlanTextCanvas(100, 40, 40, 30.0, limitsOf(true, 1e12f, 100000000));
        CHECK(pLim.boxW >= 1);
        CHECK(pLim.boxW <= kMaxTextGrowUnits);
        CHECK(pLim.boxH >= 1);
        CHECK(pLim.boxH <= kMaxTextGrowUnits);
        CHECK(pLim.unitsW > 0);
        CHECK(pLim.unitsH > 0);
        CHECK(pLim.texW >= 1);
        CHECK(pLim.texW <= kMaxTextCanvasSide);
        CHECK(pLim.texH >= 1);
        CHECK(pLim.texH <= kMaxTextCanvasSide);
    }

    TEST_CASE("ClampTextPadding rejects non-finite or non-positive values and caps huge ones") {
        const float inf = std::numeric_limits<float>::infinity();
        const float nan = std::numeric_limits<float>::quiet_NaN();

        auto huge = ClampTextPadding(1.5e9f, 2.0e9f);
        CHECK(huge.x == kMaxTextGrowUnits);
        CHECK(huge.y == kMaxTextGrowUnits);

        auto infs = ClampTextPadding(inf, -inf);
        CHECK(infs.x == 0);
        CHECK(infs.y == 0);

        auto nans = ClampTextPadding(nan, -10.0f);
        CHECK(nans.x == 0);
        CHECK(nans.y == 0);

        auto normal = ClampTextPadding(32.4f, 12.6f);
        CHECK(normal.x == 32);
        CHECK(normal.y == 13);
    }
}
