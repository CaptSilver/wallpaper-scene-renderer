#include <doctest.h>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

#include "SceneWallpaper.hpp"

using namespace wallpaper;

namespace
{
std::string readFile(const std::string& path) {
    std::ifstream     in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Directory holding SceneWallpaper.cpp/.hpp, derived from this file's path.
std::string sourceDir() {
    std::string here  = __FILE__;
    auto        slash = here.find_last_of('/');
    return here.substr(0, slash) + "/..";
}

// PROPERTY_X constant name -> its string value, from SceneWallpaper.hpp.
std::set<std::pair<std::string, std::string>> constantValues() {
    std::set<std::pair<std::string, std::string>> out;
    std::istringstream                            in(readFile(sourceDir() + "/SceneWallpaper.hpp"));
    std::string                                   line;
    const std::string                             key = "std::string_view ";
    while (std::getline(in, line)) {
        auto k = line.find(key);
        if (k == std::string::npos || line.compare(0, 9, "constexpr") != 0) continue;
        auto nameBeg = k + key.size();
        auto nameEnd = line.find_first_of(" =", nameBeg);
        auto q1      = line.find('"', nameEnd);
        auto q2      = q1 == std::string::npos ? q1 : line.find('"', q1 + 1);
        if (q2 == std::string::npos) continue;
        out.emplace(line.substr(nameBeg, nameEnd - nameBeg), line.substr(q1 + 1, q2 - q1 - 1));
    }
    return out;
}

// Constant names the SET_PROPERTY handler compares `property` against.
std::set<std::string> handlerBranchConstants() {
    std::string src   = readFile(sourceDir() + "/SceneWallpaper.cpp");
    auto        start = src.find("MHANDLER_CMD_IMPL(MainHandler, SET_PROPERTY)");
    REQUIRE(start != std::string::npos);
    auto end = src.find("MHANDLER_CMD_IMPL(", start + 1);
    REQUIRE(end != std::string::npos);
    std::string           body = src.substr(start, end - start);
    std::set<std::string> out;
    const std::string     needle = "property == ";
    for (auto pos = body.find(needle); pos != std::string::npos; pos = body.find(needle, pos + 1)) {
        auto b = pos + needle.size();
        auto e = body.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789", b);
        out.insert(body.substr(b, e - b));
    }
    return out;
}
} // namespace

TEST_SUITE("SceneWallpaper property names") {
    TEST_CASE("the handler's branches and KNOWN_PROPERTIES list the same names") {
        auto                  consts = constantValues();
        std::set<std::string> fromBranches;
        for (const auto& c : handlerBranchConstants()) {
            std::string value;
            for (const auto& [name, v] : consts)
                if (name == c) value = v;
            INFO("handler branch constant ", c, " has no string value in SceneWallpaper.hpp");
            REQUIRE(! value.empty());
            fromBranches.insert(value);
        }
        REQUIRE(! fromBranches.empty());

        std::set<std::string> known;
        for (auto k : KNOWN_PROPERTIES) known.emplace(k);

        for (const auto& n : fromBranches) {
            INFO("handler has a branch for '", n, "' that KNOWN_PROPERTIES lacks");
            CHECK(known.count(n) == 1);
        }
        for (const auto& n : known) {
            INFO("KNOWN_PROPERTIES lists '", n, "' but the handler has no branch for it");
            CHECK(fromBranches.count(n) == 1);
        }
    }

    TEST_CASE("names with no handler or misspelt names are unknown") {
        // hdr_content and screenshot_path are reached through the render init
        // info and requestScreenshot(), never through SET_PROPERTY.
        CHECK_FALSE(isKnownProperty("hdr_content"));
        CHECK_FALSE(isKnownProperty("screenshot_path"));
        CHECK_FALSE(isKnownProperty("fpss"));
        CHECK_FALSE(isKnownProperty(""));
        CHECK_FALSE(isKnownProperty("FPS"));
        CHECK(isKnownProperty(PROPERTY_SOURCE));
        CHECK(isKnownProperty("output_refresh_mhz"));
    }
}
