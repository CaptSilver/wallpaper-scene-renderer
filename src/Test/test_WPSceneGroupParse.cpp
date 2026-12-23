// Tests for ParseGroupNode — the group-object parse helper extracted
// from WPSceneParser.
//
// Coverage:
//   - origin/scale/angles defaults and overrides
//   - id required, parent_id optional
//   - `visible: false` reflected on the SceneNode (the bug this helper
//     was extracted to fix — group `visible:false` previously ignored,
//     letting renderable descendants of e.g. Solar System's `p4cloud`
//     group render despite the hidden parent).
//   - cascade through SceneNode::IsVisible() when a renderable child
//     is parented to a hidden group.

#include <doctest.h>
#include <stdexcept>

#include "WPSceneGroupParse.hpp"
#include "WPSceneParser.hpp"
#include "WPUserProperties.hpp"
#include "Audio/SoundManager.h"
#include "Fs/VFS.h"

#include "WPSceneParserTestSeam.hpp"

#include <nlohmann/json.hpp>

using nlohmann::json;
using namespace wallpaper;

namespace
{
struct SeamReset {
    static void reset() {
        wallpaper::g_parseTestSeam.afterSubsystemsUp = nullptr;
        wallpaper::g_parseTestSeam.afterRelease      = nullptr;
        wallpaper::g_parseTestSeam.releaseCount      = 0;
    }
    SeamReset() { reset(); }
    ~SeamReset() { reset(); }
};
void throwFromHook() { throw std::runtime_error("injected"); }
} // namespace

TEST_SUITE("WPSceneGroupParse") {
    TEST_CASE("minimal group: id only, defaults populate the rest") {
        auto j = json::parse(R"({"id": 42})");
        auto g = ParseGroupNode(j);
        CHECK(g.id == 42);
        CHECK(g.parent_id == -1);
        CHECK(g.visible);
        REQUIRE(g.node);
        CHECK(g.node->ID() == 42);
        CHECK(g.node->IsVisible());
        CHECK(g.node->Translate().isApprox(Eigen::Vector3f::Zero()));
        CHECK(g.node->Scale().isApprox(Eigen::Vector3f(1.0f, 1.0f, 1.0f)));
    }

    TEST_CASE("origin/scale/angles applied from JSON") {
        auto j = json::parse(R"({
            "id": 7,
            "origin": "100 200 -50",
            "scale": "2 3 4",
            "angles": "0 0 0"
        })");
        auto g = ParseGroupNode(j);
        CHECK(g.node->Translate().isApprox(Eigen::Vector3f(100.0f, 200.0f, -50.0f)));
        CHECK(g.node->Scale().isApprox(Eigen::Vector3f(2.0f, 3.0f, 4.0f)));
    }

    TEST_CASE("parent field captured into parent_id") {
        auto j = json::parse(R"({"id": 3, "parent": 99})");
        auto g = ParseGroupNode(j);
        CHECK(g.parent_id == 99);
    }

    TEST_CASE("attachment field captured, empty when absent") {
        auto g =
            ParseGroupNode(json::parse(R"({"id": 2754, "parent": 1547, "attachment": "hair"})"));
        CHECK(g.attachment == "hair");
        CHECK(ParseGroupNode(json::parse(R"({"id": 3})")).attachment.empty());
    }

    TEST_CASE("visible:false propagates to SceneNode (the Solar System fix)") {
        auto j = json::parse(R"({"id": 1385, "visible": false})");
        auto g = ParseGroupNode(j);
        CHECK_FALSE(g.visible);
        REQUIRE(g.node);
        CHECK_FALSE(g.node->IsVisible());
    }

    TEST_CASE("visible:true is the default when key absent") {
        auto j = json::parse(R"({"id": 1})");
        auto g = ParseGroupNode(j);
        CHECK(g.visible);
        CHECK(g.node->IsVisible());
    }

    TEST_CASE("hidden group hides renderable descendant via parent-walk") {
        // Matches Solar System pattern: group id=1385 visible:false with
        // a renderable child id=1386 (default-visible).  The child must
        // report IsVisible()=false once parented under the hidden group.
        auto group_json = json::parse(R"({"id": 1385, "visible": false})");
        auto group      = ParseGroupNode(group_json).node;
        REQUIRE(group);
        CHECK_FALSE(group->IsVisible());

        auto child = std::make_shared<SceneNode>();
        child->SetVisible(true);
        CHECK(child->IsVisible());

        group->AppendChild(child);
        CHECK_FALSE(child->IsVisible());

        // Restoring the group's visibility lifts the child too.
        group->SetVisible(true);
        CHECK(child->IsVisible());
    }

    TEST_CASE("missing id falls back to 0 (GET_JSON_NAME_VALUE logs, doesn't throw)") {
        auto j = json::parse(R"({"visible": true})");
        auto g = ParseGroupNode(j);
        CHECK(g.id == 0);
        REQUIRE(g.node);
        CHECK(g.node->ID() == 0);
    }

    TEST_CASE("parallaxDepth: not set when key absent (hasParallaxDepth=false)") {
        auto j = json::parse(R"({"id": 1})");
        auto g = ParseGroupNode(j);
        CHECK_FALSE(g.hasParallaxDepth);
        CHECK(g.parallaxDepth[0] == doctest::Approx(0.0f));
        CHECK(g.parallaxDepth[1] == doctest::Approx(0.0f));
    }

    TEST_CASE("parallaxDepth: parsed from string array form") {
        // Driver: 3363252053 audio-bars group (id 1115).
        auto j = json::parse(R"({"id": 1115, "parallaxDepth": "0.06 0.06"})");
        auto g = ParseGroupNode(j);
        CHECK(g.hasParallaxDepth);
        CHECK(g.parallaxDepth[0] == doctest::Approx(0.06f));
        CHECK(g.parallaxDepth[1] == doctest::Approx(0.06f));
    }

    TEST_CASE("parallaxDepth: parsed from user-property-bound form") {
        // Driver: 3363252053 '组件' group (id 4995) — value bound to user
        // property 'newproperty1' with default '0 0'.  Without per-user-prop
        // resolution context the default-value branch in ResolveUserProperty
        // returns the literal value string.
        auto j = json::parse(R"({
            "id": 4995,
            "parallaxDepth": {"user": "newproperty1", "value": "0.5 0.25"}
        })");
        auto g = ParseGroupNode(j);
        CHECK(g.hasParallaxDepth);
        CHECK(g.parallaxDepth[0] == doctest::Approx(0.5f));
        CHECK(g.parallaxDepth[1] == doctest::Approx(0.25f));
    }

    TEST_CASE("parallaxDepth: asymmetric X/Y values") {
        // Body-like depths e.g. 3363252053 id 751 (-0.52, -0.16) — much
        // stronger X parallax than Y, common for "moving forward" feel.
        auto j = json::parse(R"({"id": 751, "parallaxDepth": "-0.52 -0.16"})");
        auto g = ParseGroupNode(j);
        CHECK(g.hasParallaxDepth);
        CHECK(g.parallaxDepth[0] == doctest::Approx(-0.52f));
        CHECK(g.parallaxDepth[1] == doctest::Approx(-0.16f));
    }

    // A scene.json that is valid JSON but the wrong shape makes nlohmann throw
    // from inside the parse.  Parse is the boundary: it has to turn that into
    // nullptr so the host reports the load as failed instead of the exception
    // unwinding through its caller.
    TEST_CASE("Parse returns nullptr, not an exception, for a misshapen scene.json") {
        fs::VFS             vfs;
        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;

        CHECK_NOTHROW(
            CHECK(parser.Parse("no_objects", R"({"general": {}})", vfs, sm, props) == nullptr));
        CHECK_NOTHROW(
            CHECK(parser.Parse("null_shape",
                               R"({"general": {}, "objects": [{"id": 1, "shape": null}]})",
                               vfs,
                               sm,
                               props) == nullptr));
        CHECK_NOTHROW(CHECK(parser.Parse("number_shape",
                                         R"({"general": {}, "objects": [{"id": 1, "shape": 5}]})",
                                         vfs,
                                         sm,
                                         props) == nullptr));
    }

    TEST_CASE("Parse still succeeds after an earlier misshapen scene.json") {
        fs::VFS             vfs;
        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;

        CHECK_NOTHROW(CHECK(parser.Parse("bad", R"({"general": {}})", vfs, sm, props) == nullptr));
        auto scene = parser.Parse(
            "ok", R"({"general": {}, "objects": [{"id": 1, "origin": "0 0 0"}]})", vfs, sm, props);
        CHECK(scene != nullptr);
    }

    // A throw after the compiler and text subsystems came up must release them
    // exactly once.  glslang's init count is shared by every screen's parse, so
    // a missed release leaks it and an extra one tears the compiler down under
    // another screen's parse.
    TEST_CASE("Parse releases the subsystems once when it throws after they are up") {
        SeamReset           reset;
        fs::VFS             vfs;
        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;

        wallpaper::g_parseTestSeam.afterSubsystemsUp = throwFromHook;
        CHECK_NOTHROW(
            CHECK(parser.Parse("late_throw", R"({"general": {}, "objects": []})", vfs, sm, props) ==
                  nullptr));
        CHECK(wallpaper::g_parseTestSeam.releaseCount == 1);
    }

    TEST_CASE("Parse does not release a second time when it throws after the release") {
        SeamReset           reset;
        fs::VFS             vfs;
        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;

        wallpaper::g_parseTestSeam.afterRelease = throwFromHook;
        CHECK_NOTHROW(
            CHECK(parser.Parse("tail_throw", R"({"general": {}, "objects": []})", vfs, sm, props) ==
                  nullptr));
        CHECK(wallpaper::g_parseTestSeam.releaseCount == 1);
    }

    TEST_CASE("Parse never releases subsystems that were not initialised") {
        SeamReset           reset;
        fs::VFS             vfs;
        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;

        CHECK(parser.Parse("early_throw", R"({"general": {}})", vfs, sm, props) == nullptr);
        CHECK(wallpaper::g_parseTestSeam.releaseCount == 0);
    }

    TEST_CASE("A successful Parse releases the subsystems once") {
        SeamReset           reset;
        fs::VFS             vfs;
        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;

        CHECK(parser.Parse("ok", R"({"general": {}, "objects": []})", vfs, sm, props) != nullptr);
        CHECK(wallpaper::g_parseTestSeam.releaseCount == 1);
    }
}
