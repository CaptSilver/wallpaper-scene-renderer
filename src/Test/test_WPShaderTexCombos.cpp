#include <doctest.h>

#include <string>
#include <vector>

#include "WPShaderParser.hpp"
#include "ShaderComboGuard.hpp"
#include "Fs/VFS.h"

using wallpaper::WPShaderInfo;
using wallpaper::WPShaderParser;
using wallpaper::WPShaderTexInfo;
using wallpaper::fs::VFS;

namespace
{
// The parser only looks at uniform declaration lines, so a bare declaration
// list is a complete shader as far as these tests are concerned.
wallpaper::Combos parse(const std::string& src, const std::vector<WPShaderTexInfo>& texs) {
    VFS          vfs;
    WPShaderInfo info;
    (void)WPShaderParser::PreShaderSrc(vfs, src, &info, texs);
    return info.combos;
}

const char* kNormalCombo =
    "uniform sampler2D g_Texture1; // {\"material\":\"normal\",\"combo\":\"NORMALMAP\"}\n"
    "void main() {}\n";

const char* kNormalComboWithDefault =
    "uniform sampler2D g_Texture1; // "
    "{\"material\":\"normal\",\"combo\":\"NORMALMAP\",\"default\":\"models/normal\"}\n"
    "void main() {}\n";

const char* kSlotZeroCombo =
    "uniform sampler2D g_Texture0; // {\"material\":\"albedo\",\"combo\":\"ALBEDO\"}\n"
    "void main() {}\n";

// The spin effect declares its mask sampler inside the very conditional the
// mask combo controls.  Its default must not be read as "the scene bound a
// texture here", or the combo switches itself on and the shader blends against
// a black mask — which for spin means the untransformed sample wins and the
// layer stops spinning.
const char* kSelfGuardedCombo =
    "#if MASK == 1\n"
    "uniform sampler2D g_Texture1; // "
    "{\"combo\":\"MASK\",\"default\":\"util/black\",\"mode\":\"opacitymask\"}\n"
    "#endif\n"
    "void main() {}\n";

// A different combo in the guard must not suppress this one, and neither may a
// name this one merely prefixes.
const char* kForeignGuardedCombo = "#if MASKED == 1\n"
                                   "uniform sampler2D g_Texture1; // "
                                   "{\"combo\":\"MASK\",\"default\":\"util/black\"}\n"
                                   "#endif\n"
                                   "void main() {}\n";

// Once the guard closes, a later declaration is unconditional again.
const char* kComboAfterGuardCloses = "#if MASK == 1\n"
                                     "float unused;\n"
                                     "#endif\n"
                                     "uniform sampler2D g_Texture1; // "
                                     "{\"combo\":\"MASK\",\"default\":\"util/white\"}\n"
                                     "void main() {}\n";

const char* kFormatCombo =
    "uniform sampler2D g_Texture1; // "
    "{\"material\":\"normal\",\"format\":\"normalmap\",\"formatcombo\":true}\n"
    "void main() {}\n";
} // namespace

TEST_SUITE("shader texture combos") {
    TEST_CASE("texture combo stays off when the slot exists but holds no texture") {
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        auto                         combos = parse(kNormalCombo, texs);
        REQUIRE(combos.count("NORMALMAP") == 1);
        CHECK(combos.at("NORMALMAP") == "0");
    }

    TEST_CASE("texture combo turns on for an occupied slot") {
        std::vector<WPShaderTexInfo> texs { { true }, { true } };
        auto                         combos = parse(kNormalCombo, texs);
        REQUIRE(combos.count("NORMALMAP") == 1);
        CHECK(combos.at("NORMALMAP") == "1");
    }

    TEST_CASE("a texture declared inside its own combo guard does not enable that combo") {
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        auto                         combos = parse(kSelfGuardedCombo, texs);
        REQUIRE(combos.count("MASK") == 1);
        CHECK(combos.at("MASK") == "0");
    }

    TEST_CASE("a self-guarding conditional with blanks after the hash still guards") {
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        const char*                  spaced = "# if MASK == 1\n"
                                              "uniform sampler2D g_Texture1; // "
                                              "{\"combo\":\"MASK\",\"default\":\"util/black\"}\n"
                                              "# endif\n"
                                              "void main() {}\n";
        auto                         combos = parse(spaced, texs);
        REQUIRE(combos.count("MASK") == 1);
        CHECK(combos.at("MASK") == "0");

        const char* tabbed = "#\tif MASK == 1\n"
                             "uniform sampler2D g_Texture1; // "
                             "{\"combo\":\"MASK\",\"default\":\"util/black\"}\n"
                             "#\tendif\n"
                             "void main() {}\n";
        combos             = parse(tabbed, texs);
        REQUIRE(combos.count("MASK") == 1);
        CHECK(combos.at("MASK") == "0");
    }

    TEST_CASE("a spaced conditional closed by an unspaced endif leaves the outer one open") {
        wallpaper::ShaderComboGuard g;
        g.OnLine("#if OUTER");
        g.OnLine("# if MASK == 1");
        CHECK(g.Guards("MASK"));
        g.OnLine("#endif");
        CHECK_FALSE(g.Guards("MASK"));
        CHECK(g.Guards("OUTER"));
        REQUIRE(g.Requirements().size() == 1);
        CHECK(g.Requirements()[0].name == "OUTER");
    }

    TEST_CASE("spaced ifdef is not read as an if requirement, spaced else flips the branch") {
        wallpaper::ShaderComboGuard g;
        g.OnLine("# ifdef X");
        CHECK(g.Requirements().empty());
        g.OnLine("# endif");
        g.OnLine("# if MASK == 1");
        CHECK(g.Requirements().size() == 1);
        g.OnLine("# else");
        CHECK(g.Requirements().empty());
        g.OnLine("# endif");
        g.OnLine("# if A");
        g.OnLine("# elif B");
        CHECK(g.Requirements().empty());
    }

    TEST_CASE("spaced ifdef and ifndef open their own frame that endif closes") {
        for (const char* open : { "# ifdef X", "# ifndef X" }) {
            wallpaper::ShaderComboGuard g;
            g.OnLine("#if OUTER");
            g.OnLine(open);
            g.OnLine("# endif");
            CHECK(g.Guards("OUTER"));
            REQUIRE(g.Requirements().size() == 1);
            CHECK(g.Requirements()[0].name == "OUTER");
        }
    }

    TEST_CASE("a spaced elif replaces the tested condition") {
        wallpaper::ShaderComboGuard g;
        g.OnLine("# if A");
        g.OnLine("# elif MASK == 1");
        CHECK(g.Guards("MASK"));
        CHECK_FALSE(g.Guards("A"));
    }

    TEST_CASE("a tab after if still yields a requirement") {
        for (const char* line : { "#if\tMASK == 1", "# if\tMASK == 1" }) {
            wallpaper::ShaderComboGuard g;
            g.OnLine(line);
            REQUIRE(g.Requirements().size() == 1);
            CHECK(g.Requirements()[0].name == "MASK");
            CHECK(g.Requirements()[0].value == 1);
        }
    }

    TEST_CASE("a directive line with no word leaves the open conditionals alone") {
        for (const char* line : { "#", "#   ", "# 1 \"file\"" }) {
            wallpaper::ShaderComboGuard g;
            g.OnLine("#if OUTER");
            CHECK_NOTHROW(g.OnLine(line));
            CHECK(g.Guards("OUTER"));
            g.OnLine("#endif");
            CHECK_FALSE(g.Guards("OUTER"));
        }
    }

    // Only a line whose first non-blank character is '#' is a directive.  Code
    // such as `} else {` must not be read as #else, which would move the open
    // #if onto its other branch and drop its requirement.
    TEST_CASE("an ordinary code line is not read as a directive") {
        wallpaper::ShaderComboGuard g;
        g.OnLine("#if MASK == 1");
        g.OnLine("} else {");
        g.OnLine("x endif");
        REQUIRE(g.Requirements().size() == 1);
        CHECK(g.Requirements()[0].name == "MASK");
        CHECK(g.Guards("MASK"));
    }

    TEST_CASE("a guard naming a different combo still lets the default count") {
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        auto                         combos = parse(kForeignGuardedCombo, texs);
        REQUIRE(combos.count("MASK") == 1);
        CHECK(combos.at("MASK") == "1");
    }

    TEST_CASE("a declaration after the guard closes is unconditional again") {
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        auto                         combos = parse(kComboAfterGuardCloses, texs);
        REQUIRE(combos.count("MASK") == 1);
        CHECK(combos.at("MASK") == "1");
    }

    TEST_CASE("texture combo turns on for an empty slot the shader gives a default") {
        // Scene parsing fills the slot from the shader-declared default after
        // this runs, so the combo has to anticipate it.
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        auto                         combos = parse(kNormalComboWithDefault, texs);
        REQUIRE(combos.count("NORMALMAP") == 1);
        CHECK(combos.at("NORMALMAP") == "1");
    }

    // Slot 0 is a real slot.  A lower bound that excludes it would silently
    // drop the combo for every shader whose texture is the first one.
    TEST_CASE("texture combo turns on for an occupied slot zero") {
        std::vector<WPShaderTexInfo> texs { { true } };
        auto                         combos = parse(kSlotZeroCombo, texs);
        REQUIRE(combos.count("ALBEDO") == 1);
        CHECK(combos.at("ALBEDO") == "1");
    }

    TEST_CASE("texture combo stays off for a slot past the end of the array") {
        std::vector<WPShaderTexInfo> texs { { true } };
        auto                         combos = parse(kNormalCombo, texs);
        REQUIRE(combos.count("NORMALMAP") == 1);
        CHECK(combos.at("NORMALMAP") == "0");
    }

    TEST_CASE("format combo stays off when the slot exists but holds no texture") {
        std::vector<WPShaderTexInfo> texs { { true }, { false } };
        auto                         combos = parse(kFormatCombo, texs);
        REQUIRE(combos.count("NORMALMAP") == 1);
        CHECK(combos.at("NORMALMAP") == "0");
    }

    TEST_CASE("format combo turns on for an occupied slot") {
        std::vector<WPShaderTexInfo> texs { { true }, { true } };
        auto                         combos = parse(kFormatCombo, texs);
        REQUIRE(combos.count("NORMALMAP") == 1);
        CHECK(combos.at("NORMALMAP") == "1");
    }

    TEST_CASE("all four texture components can drive a combo") {
        const char* src =
            "uniform sampler2D g_Texture1; // {\"material\":\"generic\",\"components\":["
            "{\"label\":\"a\",\"combo\":\"COMPO_A\"},"
            "{\"label\":\"b\",\"combo\":\"COMPO_B\"},"
            "{\"label\":\"c\",\"combo\":\"COMPO_C\"},"
            "{\"label\":\"d\",\"combo\":\"COMPO_D\"}]}\n"
            "void main() {}\n";
        std::vector<WPShaderTexInfo> texs { { true }, { true, { true, true, true, true } } };
        auto                         combos = parse(src, texs);
        CHECK(combos.count("COMPO_A") == 1);
        CHECK(combos.count("COMPO_B") == 1);
        CHECK(combos.count("COMPO_C") == 1);
        CHECK(combos.count("COMPO_D") == 1);
    }
}

// ===========================================================================
// Texture format defines
// ===========================================================================

#include "TexFormatCombo.hpp"

using wallpaper::TextureFormat;

TEST_SUITE("texture format defines") {
    // The stock shaders branch on TEX<n>FORMAT for slots other than 0: a normal
    // map in slot 1 picks its decode channels, a toon gradient in slot 4 reads
    // .rrr when it is single-channel, and fur4 passes TEX8FORMAT to a function.
    TEST_CASE("every slot gets its own define name") {
        CHECK(wallpaper::TexFormatComboName(0) == "TEX0FORMAT");
        CHECK(wallpaper::TexFormatComboName(1) == "TEX1FORMAT");
        CHECK(wallpaper::TexFormatComboName(8) == "TEX8FORMAT");
    }

    TEST_CASE("formats map onto the stock FORMAT_ names") {
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RGBA8) == "FORMAT_RGBA8888");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RGB8) == "FORMAT_RGB888");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RGB565) == "FORMAT_RGB565");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::BC1) == "FORMAT_DXT1");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::BC2) == "FORMAT_DXT3");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::BC3) == "FORMAT_DXT5");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::BC7) == "FORMAT_BC7");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RG8) == "FORMAT_RG88");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::R8) == "FORMAT_R8");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RG16F) == "FORMAT_RG1616F");
        CHECK(wallpaper::TexFormatDefine(TextureFormat::R16F) == "FORMAT_R16F");
    }

    TEST_CASE("a bound slot writes its define into the combos") {
        wallpaper::Combos combos;
        wallpaper::ApplyTexFormatCombo(combos, 1, TextureFormat::BC3);
        wallpaper::ApplyTexFormatCombo(combos, 4, TextureFormat::R8);
        CHECK(combos.at("TEX1FORMAT") == "FORMAT_DXT5");
        CHECK(combos.at("TEX4FORMAT") == "FORMAT_R8");
    }

    TEST_CASE("a format with no stock name leaves the combos alone") {
        wallpaper::Combos combos;
        wallpaper::ApplyTexFormatCombo(combos, 2, TextureFormat::RGBA16F);
        CHECK(combos.count("TEX2FORMAT") == 0);
    }

    // The stock table has no name for these; leaving the define out makes it
    // read as 0, the four-channel RGBA8888 branch, which is the closest match.
    TEST_CASE("formats the stock table lacks get no define") {
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RGBA16F).empty());
        CHECK(wallpaper::TexFormatDefine(TextureFormat::BC6H).empty());
        CHECK(wallpaper::TexFormatDefine(TextureFormat::RGBA1010102).empty());
    }
}
