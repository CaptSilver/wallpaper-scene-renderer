#include <doctest.h>

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "WPShaderParser.hpp"
#include "Fs/VFS.h"
#include "Fs/Fs.h"
#include "Fs/MemBinaryStream.h"

using wallpaper::WPShaderInfo;
using wallpaper::WPShaderParser;
using wallpaper::fs::Fs;
using wallpaper::fs::IBinaryStream;
using wallpaper::fs::IBinaryStreamW;
using wallpaper::fs::MemBinaryStream;
using wallpaper::fs::VFS;

namespace
{
// Minimal in-memory Fs holding text files. Mounted at /assets; VFS strips the
// mount prefix (GetPathInMount), so a lookup of "/assets/shaders/common.h"
// reaches this Fs as "/shaders/common.h" — add files under that stripped key.
class MemFs : public Fs {
public:
    void add(std::string path, std::string data) {
        std::vector<uint8_t> bytes(data.begin(), data.end());
        m_files[std::move(path)] = std::move(bytes);
    }
    bool Contains(std::string_view path) const override {
        return m_files.count(std::string(path)) > 0;
    }
    std::shared_ptr<IBinaryStream> Open(std::string_view path) override {
        auto it = m_files.find(std::string(path));
        if (it == m_files.end()) return nullptr;
        auto copy = it->second;
        return std::make_shared<MemBinaryStream>(std::move(copy));
    }
    std::shared_ptr<IBinaryStreamW> OpenW(std::string_view) override { return nullptr; }

private:
    std::unordered_map<std::string, std::vector<uint8_t>> m_files;
};

std::unique_ptr<VFS> makeAssetsVfs(std::unique_ptr<MemFs> memfs) {
    auto vfs = std::make_unique<VFS>();
    REQUIRE(vfs->Mount("/assets", std::move(memfs)));
    return vfs;
}
} // namespace

TEST_SUITE("PreShaderSrc #include handling") {
    TEST_CASE("tolerates #include with no quotes (no crash, body survives)") {
        auto         memfs = std::make_unique<MemFs>();
        auto         vfs   = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        // Malformed: a top-level #include with no quoted name. PreShaderSrc
        // collects it into the include block; LoadGlslInclude re-scans and
        // (before the fix) substr(0, npos) returned the whole line as a bogus
        // include name, emitting a "//-----include <garbage>" banner.
        std::string src = "#include\nvoid main(){}\n";
        std::string out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        // The shader body survived.
        CHECK(out.find("main") != std::string::npos);
        // Pre-fix bug: the whole malformed line became the include name → a
        // "//-----include " banner was emitted. After the fix the line is passed
        // through verbatim with no banner.
        CHECK(out.find("//-----include ") == std::string::npos);
    }

    TEST_CASE("well-formed #include inlines the file content (positive control)") {
        auto memfs = std::make_unique<MemFs>();
        // PreShaderSrc resolves includes under /assets/shaders/; VFS strips the
        // /assets mount prefix, so the key is /shaders/common.h.
        memfs->add("/shaders/common.h", "float WEK_INCLUDE_MARKER = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src = "#include \"common.h\"\nvoid main(){}\n";
        std::string  out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        // The include's content was inlined.
        CHECK(out.find("WEK_INCLUDE_MARKER") != std::string::npos);
        CHECK(out.find("main") != std::string::npos);
    }
}

TEST_SUITE("PreShaderSrc include placement") {
    // The include is pasted after the last attribute/varying/uniform line, but
    // never inside an #if block: when that line sits in one, the paste moves
    // past the matching #endif.  Pins the #if/#endif walk in
    // FindIncludeInsertPos (FindIfOrEndif), which otherwise has no coverage.
    TEST_CASE("an include is pasted after an #if block that holds the last uniform") {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/common.h", "float WEK_INCLUDE_MARKER = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src = "#include \"common.h\"\n"
                           "uniform float u_first;\n"
                           "#if HAS_EXTRA\n"
                           "uniform float u_extra;\n"
                           "#endif\n"
                           "void main(){}\n";
        std::string  out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        const auto marker = out.find("WEK_INCLUDE_MARKER");
        const auto endif  = out.find("#endif");
        const auto body   = out.find("void main");
        REQUIRE(marker != std::string::npos);
        REQUIRE(endif != std::string::npos);
        CHECK(marker > endif); // not inside the #if block
        CHECK(marker < body);  // still ahead of the functions
    }
}

TEST_SUITE("PreShaderSrc include ordering") {
    static std::string runOrdering(const std::string& src) {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/base.h", "float WEK_BASE_FN(float x) { return x; }\n");
        memfs->add("/shaders/cond.h", "float WEK_COND_FN(float x) { return WEK_BASE_FN(x); }\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        return WPShaderParser::PreShaderSrc(*vfs, src, &info, {});
    }
    static void checkBaseBeforeCond(const std::string& out) {
        const auto base = out.find("WEK_BASE_FN(float x)");
        const auto cond = out.find("WEK_COND_FN(float x)");
        REQUIRE(base != std::string::npos);
        REQUIRE(cond != std::string::npos);
        CHECK(base < cond);
    }
    TEST_CASE("hoisted include precedes an include nested in an #if") {
        checkBaseBeforeCond(runOrdering("#include \"base.h\"\n"
                                        "uniform float u_a;\n"
                                        "#if USE_COND\n"
                                        "uniform float u_b;\n"
                                        "#include \"cond.h\"\n"
                                        "#endif\n"
                                        "void main(){}\n"));
    }
    TEST_CASE("hoisted include stays after a top-level declaration it may use") {
        // The leading #if block holds the only in-place include; the sampler
        // the hoisted header needs is declared after it, outside any #if.
        auto out = runOrdering("#include \"base.h\"\n"
                               "#if USE_COND\n"
                               "#include \"cond.h\"\n"
                               "#endif\n"
                               "uniform sampler2D g_Texture0;\n"
                               "void main(){}\n");
        CHECK(out.find("uniform sampler2D g_Texture0") < out.find("WEK_BASE_FN(float x)"));
    }
    // A top-level include is hoisted ahead of the shader's functions; one
    // wrongly treated as nested stays where it was written, after them.
    static void checkHoistedAheadOfHelper(const std::string& src) {
        auto out    = runOrdering(src);
        auto cond   = out.find("WEK_COND_FN(float x)");
        auto helper = out.find("float helper()");
        REQUIRE(cond != std::string::npos);
        REQUIRE(helper != std::string::npos);
        CHECK(cond < helper);
    }
    TEST_CASE("'# endif' with a space still closes the block") {
        checkHoistedAheadOfHelper("uniform float u_a;\n"
                                  "# if USE_X\n"
                                  "uniform float u_b;\n"
                                  "# endif\n"
                                  "float helper() { return 1.0; }\n"
                                  "#include \"cond.h\"\n"
                                  "void main(){}\n");
    }
    TEST_CASE("an #if inside a block comment is not counted as nesting") {
        checkHoistedAheadOfHelper("uniform float u_a;\n"
                                  "/*\n"
                                  "#if FAKE\n"
                                  "*/\n"
                                  "float helper() { return 1.0; }\n"
                                  "#include \"cond.h\"\n"
                                  "void main(){}\n");
    }
    // A nested include is expanded where it was written, ahead of the marker
    // line that follows it; one taken for top level is hoisted past the block.
    static void checkCondInsideIf(const std::string& src) {
        auto out    = runOrdering(src);
        auto ifPos  = out.find("#if USE_COND");
        auto cond   = out.find("WEK_COND_FN(float x)");
        auto marker = out.find("WEK_AFTER_COND");
        REQUIRE(ifPos != std::string::npos);
        REQUIRE(cond != std::string::npos);
        REQUIRE(marker != std::string::npos);
        CHECK(ifPos < cond);
        CHECK(cond < marker);
    }
    TEST_CASE("an #endif inside a block comment does not close the block") {
        // Taken for top level, the include would be pasted after the commented
        // #endif, inside the comment.
        auto out  = runOrdering("uniform float u_a;\n"
                                "#if USE_COND\n"
                                "uniform float u_b;\n"
                                "/*\n"
                                "#endif\n"
                                "*/\n"
                                "#include \"cond.h\"\n"
                                "#endif\n"
                                "void main(){}\n");
        auto cond = out.find("WEK_COND_FN(float x)");
        REQUIRE(cond != std::string::npos);
        CHECK(out.find("*/") < cond);
    }
    TEST_CASE("a block-comment opener inside a line comment is ignored") {
        checkCondInsideIf("uniform float u_a; // see /* note\n"
                          "#if USE_COND\n"
                          "uniform float u_b;\n"
                          "#include \"cond.h\"\n"
                          "float WEK_AFTER_COND;\n"
                          "#endif\n"
                          "void main(){}\n");
    }
}

TEST_SUITE("LoadGlslInclude cycles and malformed tails") {
    TEST_CASE("self-including header terminates instead of overflowing the stack") {
        auto memfs = std::make_unique<MemFs>();
        // A header that includes itself. Real toolchains break this with the
        // #ifndef guard; this scanner is purely textual and never evaluates
        // preprocessor conditionals, so the guard cannot stop it.
        memfs->add("/shaders/selfref.h",
                   "#ifndef SELFREF_H\n#define SELFREF_H\n"
                   "#include \"selfref.h\"\n"
                   "float WEK_SELFREF_MARKER = 1.0;\n"
                   "#endif\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src = "#include \"selfref.h\"\nvoid main(){}\n";
        std::string  out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        // The include is expanded to a bounded depth, then refused; the shader
        // body and the header's own content still survive.
        CHECK(out.find("main") != std::string::npos);
        CHECK(out.find("WEK_SELFREF_MARKER") != std::string::npos);
    }

    TEST_CASE("mutually including headers terminate") {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/a.h",
                   "#ifndef A_H\n#define A_H\n#include \"b.h\"\n"
                   "float WEK_A_MARKER = 1.0;\n#endif\n");
        memfs->add("/shaders/b.h",
                   "#ifndef B_H\n#define B_H\n#include \"a.h\"\n"
                   "float WEK_B_MARKER = 1.0;\n#endif\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src = "#include \"a.h\"\nvoid main(){}\n";
        std::string  out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        CHECK(out.find("WEK_A_MARKER") != std::string::npos);
        CHECK(out.find("WEK_B_MARKER") != std::string::npos);
    }

    TEST_CASE("included file ending in #include with no trailing newline does not throw") {
        auto memfs = std::make_unique<MemFs>();
        // No trailing newline after the nested #include. PreShaderSrc normalises
        // the TOP-level source, so only a nested file can reach the unclamped
        // `pos = lineEnd` and the substr(npos) that follows it.
        memfs->add("/shaders/tail.h", "#include \"leaf.h\"");
        memfs->add("/shaders/leaf.h", "float WEK_LEAF_MARKER = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src = "#include \"tail.h\"\nvoid main(){}\n";
        std::string  out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        CHECK(out.find("WEK_LEAF_MARKER") != std::string::npos);
        CHECK(out.find("main") != std::string::npos);
    }

    // Pins which side of the depth bound is inclusive.  The guard is
    // `depth >= kMaxIncludeDepth`, and nothing else here distinguishes it from
    // `>`: every other case either terminates far below the bound or cycles.
    // A chain built exactly to the limit must still expand, and one link longer
    // must not -- an off-by-one either silently truncates a legal include chain
    // or leaves one more frame of recursion than intended.
    TEST_CASE("an include chain expands to exactly the depth bound and no further") {
        // Kept in step with kMaxIncludeDepth in WPShaderParser.cpp by the two
        // assertions below: if the constant moves, one of them fails.
        constexpr unsigned kBound = 16;

        auto chain = [](unsigned links) {
            auto memfs = std::make_unique<MemFs>();
            for (unsigned i = 1; i < links; ++i) {
                memfs->add("/shaders/d" + std::to_string(i) + ".h",
                           "#include \"d" + std::to_string(i + 1) + ".h\"\n");
            }
            memfs->add("/shaders/d" + std::to_string(links) + ".h", "float WEK_LEAF = 1.0;\n");
            return makeAssetsVfs(std::move(memfs));
        };
        auto expand = [](VFS& vfs) {
            WPShaderInfo info;
            std::string  out;
            CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(
                              vfs, "#include \"d1.h\"\nvoid main(){}\n", &info, {}));
            return out;
        };

        SUBCASE("a chain ending at the bound still reaches its leaf") {
            auto vfs = chain(kBound);
            CHECK(expand(*vfs).find("WEK_LEAF") != std::string::npos);
        }
        SUBCASE("one link past the bound stops before the leaf") {
            auto vfs = chain(kBound + 1);
            CHECK(expand(*vfs).find("WEK_LEAF") == std::string::npos);
        }
    }

    TEST_CASE("nested includes still expand fully (positive control)") {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/lvl1.h", "#include \"lvl2.h\"\nfloat WEK_L1 = 1.0;\n");
        memfs->add("/shaders/lvl2.h", "#include \"lvl3.h\"\nfloat WEK_L2 = 1.0;\n");
        memfs->add("/shaders/lvl3.h", "float WEK_L3 = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src = "#include \"lvl1.h\"\nvoid main(){}\n";
        std::string  out;
        CHECK_NOTHROW(out = WPShaderParser::PreShaderSrc(*vfs, src, &info, {}));
        CHECK(out.find("WEK_L1") != std::string::npos);
        CHECK(out.find("WEK_L2") != std::string::npos);
        CHECK(out.find("WEK_L3") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// Fuzz crash regression replay.
//
// Iterates tests/fixtures/fuzz_regressions/WPShaderParser/*.bin and feeds
// each file through the same entry point fuzz_WPShaderParser drives.
// ---------------------------------------------------------------------------

#include "test_data_root.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>

#include "WPShaderParser.hpp"

TEST_SUITE("regression: minimised fuzz crashes") {
    TEST_CASE("regression: minimised fuzz crashes round-trip cleanly") {
        namespace fs2 = std::filesystem;
        const fs2::path dir = wallpaper::test::test_data_root()
                              / "fuzz_regressions" / "WPShaderParser";
        if (! fs2::exists(dir)) return;
        for (auto& entry : fs2::directory_iterator(dir)) {
            if (entry.path().extension() != ".bin") continue;
            SUBCASE(entry.path().filename().string().c_str()) {
                std::ifstream in(entry.path(), std::ios::binary);
                std::string src(std::istreambuf_iterator<char>(in), {});
                VFS                                vfs;
                WPShaderInfo                       info;
                std::vector<wallpaper::WPShaderTexInfo> texs;
                CHECK_NOTHROW(
                    (void)WPShaderParser::PreShaderSrc(vfs, src, &info, texs));
            }
        }
    }
}

namespace
{
struct CondCompile {
    bool        ok { false };
    std::string src;
};
// PreShaderSrc then CompileToSpv, the order LoadMaterial uses, over an
// in-memory /assets so headers resolve.
CondCompile compileWithHeaders(const std::string& header, const std::string& frag,
                               const wallpaper::Combos& combos) {
    static const bool initOnce = [] {
        WPShaderParser::InitGlslang();
        return true;
    }();
    (void)initOnce;
    auto memfs = std::make_unique<MemFs>();
    memfs->add("/shaders/inc.h", header);
    auto                                    vfs = makeAssetsVfs(std::move(memfs));
    WPShaderInfo                            info;
    std::vector<wallpaper::WPShaderTexInfo> texs;
    std::vector<wallpaper::WPShaderUnit>    units { { wallpaper::ShaderType::FRAGMENT,
                                                      WPShaderParser::PreShaderSrc(
                                                          *vfs, frag, &info, texs),
                                                      {} } };
    for (const auto& c : combos) info.combos[c.first] = c.second;
    std::vector<wallpaper::ShaderCode> codes;
    CondCompile                        r;
    r.ok  = WPShaderParser::CompileToSpv("cond-include", units, codes, *vfs, &info, texs);
    r.src = units[0].src;
    return r;
}

// Header whose function names a macro that only the guarded block defines.
const char* kSamplerHeader = "float SampleIt(vec2 uv){ return texSample2D(SAMP, uv).r; }\n";
// The shape of the updated stock shaders: sampler, #define and #include all
// sit under one combo, and the header cannot compile without that #define.
const char* kGuardedFrag = "// [COMBO] {\"combo\":\"FLAG\",\"default\":0}\n"
                           "varying vec2 v_TexCoord;\n"
                           "uniform sampler2D g_Texture0;\n"
                           "#if FLAG\n"
                           "#define SAMP g_Texture2\n"
                           "uniform sampler2D g_Texture2;\n"
                           "#include \"inc.h\"\n"
                           "#endif\n"
                           "void main() {\n"
                           "    float a = texSample2D(g_Texture0, v_TexCoord).r;\n"
                           "#if FLAG\n"
                           "    a *= SampleIt(v_TexCoord);\n"
                           "#endif\n"
                           "    gl_FragColor = vec4(a);\n"
                           "}\n";
} // namespace

TEST_SUITE("PreShaderSrc includes inside #if") {
    TEST_CASE("an include under an #if stays inside that #if, after the #define it needs") {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/inc.h", "float WEK_INCLUDE_MARKER = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        const auto   out    = WPShaderParser::PreShaderSrc(*vfs, kGuardedFrag, &info, {});
        const auto   def    = out.find("#define SAMP");
        const auto   marker = out.find("WEK_INCLUDE_MARKER");
        const auto   endif  = out.find("#endif");
        REQUIRE(marker != std::string::npos);
        CHECK(def < marker);
        CHECK(marker < endif);
    }
    TEST_CASE("the combo off: header is dropped with its #if and the shader compiles") {
        auto r = compileWithHeaders(kSamplerHeader, kGuardedFrag, {});
        CHECK(r.ok);
    }
    TEST_CASE("the combo on: header sees the #define and the shader compiles") {
        wallpaper::Combos combos;
        combos["FLAG"] = "1";
        auto r         = compileWithHeaders(kSamplerHeader, kGuardedFrag, combos);
        CHECK(r.ok);
    }
    TEST_CASE("includes inside #ifdef / #else branches are expanded in place") {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/inc.h", "float WEK_INCLUDE_MARKER = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src    = "uniform float u_a;\n"
                              "#ifdef WEK_X\n"
                              "#else\n"
                              "#include \"inc.h\"\n"
                              "#endif\n"
                              "void main(){}\n";
        const auto   out    = WPShaderParser::PreShaderSrc(*vfs, src, &info, {});
        const auto   els    = out.find("#else");
        const auto   marker = out.find("WEK_INCLUDE_MARKER");
        const auto   endif  = out.find("#endif");
        REQUIRE(marker != std::string::npos);
        CHECK(els < marker);
        CHECK(marker < endif);
    }
    TEST_CASE("an include after a closed #if is still hoisted, a commented #if is ignored") {
        auto memfs = std::make_unique<MemFs>();
        memfs->add("/shaders/inc.h", "float WEK_INCLUDE_MARKER = 1.0;\n");
        auto         vfs = makeAssetsVfs(std::move(memfs));
        WPShaderInfo info;
        std::string  src    = "// #if NEVER\n"
                              "#if A\n"
                              "uniform float u_a;\n"
                              "#endif\n"
                              "#include \"inc.h\"\n"
                              "void main(){}\n";
        const auto   out    = WPShaderParser::PreShaderSrc(*vfs, src, &info, {});
        const auto   endif  = out.find("#endif");
        const auto   marker = out.find("WEK_INCLUDE_MARKER");
        const auto   body   = out.find("void main");
        REQUIRE(marker != std::string::npos);
        CHECK(marker > endif);
        CHECK(marker < body);
    }
    TEST_CASE("a header reached twice (top level and under an active #if) is defined once") {
        // WE headers have no guards of their own; two paths to common_vertex.h
        // would otherwise redefine its functions.
        const char*       frag = "uniform sampler2D g_Texture0;\n"
                                 "varying vec2 v_TexCoord;\n"
                                 "#include \"inc.h\"\n"
                                 "#if FLAG\n"
                                 "#include \"inc.h\"\n"
                                 "#endif\n"
                                 "void main(){ gl_FragColor = vec4(Twice(v_TexCoord)); }\n";
        wallpaper::Combos combos;
        combos["FLAG"] = "1";
        auto r = compileWithHeaders("float Twice(vec2 uv){ return uv.x * 2.0; }\n", frag, combos);
        CHECK(r.ok);
    }
}

TEST_SUITE("default textures under an inactive #if") {
    // PreShaderSrc runs ParseWPShader; the guard list it fills decides whether
    // a scene material may take the declared default.
    static WPShaderInfo scan(const char* frag) {
        auto         vfs = std::make_unique<VFS>();
        WPShaderInfo info;
        (void)WPShaderParser::PreShaderSrc(*vfs, frag, &info, {});
        return info;
    }
    static const char* kGuarded =
        "// [COMBO] {\"material\":\"x\",\"combo\":\"FLAG\",\"default\":0}\n"
        "uniform sampler2D g_Texture0; // {\"default\":\"plain\"}\n"
        "#if FLAG\n"
        "uniform sampler2D g_Texture2; // {\"default\":\"_rt_FullDepthBuffer\",\"hidden\":true}\n"
        "#endif\n"
        "#if FLAG == 2\n"
        "uniform sampler2D g_Texture3; // {\"default\":\"two\"}\n"
        "#else\n"
        "uniform sampler2D g_Texture4; // {\"default\":\"other\"}\n"
        "#endif\n"
        "void main(){}\n";

    TEST_CASE("a default declared under #if FLAG is dropped while FLAG is 0") {
        auto info = scan(kGuarded);
        CHECK(info.combos.at("FLAG") == "0");
        CHECK_FALSE(wallpaper::DefaultTexGuardedOff(info, 0));
        CHECK(wallpaper::DefaultTexGuardedOff(info, 2));
        CHECK(wallpaper::DefaultTexGuardedOff(info, 3));
    }
    TEST_CASE("the #else branch is not tied to the #if's condition") {
        auto info = scan(kGuarded);
        CHECK_FALSE(wallpaper::DefaultTexGuardedOff(info, 4));
    }
    TEST_CASE("the default is kept once the material turns FLAG on") {
        auto info           = scan(kGuarded);
        info.combos["FLAG"] = "1";
        CHECK_FALSE(wallpaper::DefaultTexGuardedOff(info, 2));
        CHECK(wallpaper::DefaultTexGuardedOff(info, 3)); // needs FLAG == 2
        info.combos["FLAG"] = "2";
        CHECK_FALSE(wallpaper::DefaultTexGuardedOff(info, 3));
    }
    TEST_CASE("a combo the shader never declared is unknown, not off") {
        auto info = scan("#if MYSTERY\nuniform sampler2D g_Texture1; // {\"default\":\"a\"}\n"
                         "#endif\nvoid main(){}\n");
        CHECK_FALSE(wallpaper::DefaultTexGuardedOff(info, 1));
    }
}

#include <atomic>
#include <unistd.h>

#include "Utils/Logging.h"
#include "Fs/PhysicalFs.h"
#include "test_scratch.hpp"

namespace
{
std::string g_ppLog;
void        capturePpLog(int, const char* msg) {
    g_ppLog += msg;
    g_ppLog += '\n';
}

// Compiles with the log sink installed.
CondCompile compileCapturingLog(const std::string& frag) {
    g_ppLog.clear();
    wallpaper_log_test::setSink(&capturePpLog);
    auto r = compileWithHeaders("", frag, {});
    wallpaper_log_test::setSink(nullptr);
    return r;
}

const char* kRedefinesSaturate = "#define saturate(x) clamp(x,0.,1.)\n"
                                 "void main() { gl_FragColor = vec4(saturate(0.5)); }\n";

// Compile `kRedefinesSaturate` through a mounted disk cache; the log is appended to g_ppLog.
void compileFailingThroughCache(wallpaper::fs::VFS& vfs) {
    static const bool initOnce = [] {
        WPShaderParser::InitGlslang();
        return true;
    }();
    (void)initOnce;
    WPShaderInfo                            info;
    std::vector<wallpaper::WPShaderTexInfo> texs;
    std::vector<wallpaper::WPShaderUnit>    units { { wallpaper::ShaderType::FRAGMENT,
                                                      WPShaderParser::PreShaderSrc(
                                                          vfs, kRedefinesSaturate, &info, texs),
                                                      {} } };
    std::vector<wallpaper::ShaderCode>      codes;
    wallpaper_log_test::setSink(&capturePpLog);
    (void)WPShaderParser::CompileToSpv("pp-cache-scene", units, codes, vfs, &info, texs);
    wallpaper_log_test::setSink(nullptr);
}

size_t countOf(const std::string& hay, const std::string& needle) {
    size_t n = 0;
    for (auto p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + 1)) n++;
    return n;
}
} // namespace

TEST_SUITE("Preprocessor logs glslang preprocess errors") {
    TEST_CASE("a macro redefined differently is reported with glslang's message") {
        // Collides with the preamble's own saturate(); glslang reports it.
        (void)compileCapturingLog(kRedefinesSaturate);
        CHECK(g_ppLog.find("glslang(preprocess) fragment shader of cond-include") !=
              std::string::npos);
        CHECK(g_ppLog.find("saturate") != std::string::npos);
    }
    TEST_CASE("a failed preprocess is logged on every load, with the cache mounted") {
        static std::atomic<int> n { 0 };
        const auto dir = wallpaper::test::ScratchDir("ppfail" + std::to_string(n++), ::getpid());
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        wallpaper::fs::VFS vfs;
        REQUIRE(vfs.Mount("/assets", std::make_unique<MemFs>()));
        REQUIRE(vfs.Mount("/cache", wallpaper::fs::CreatePhysicalFs(dir), "cache"));
        g_ppLog.clear();
        compileFailingThroughCache(vfs);
        compileFailingThroughCache(vfs);
        CHECK(countOf(g_ppLog, "glslang(preprocess)") == 2);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    TEST_CASE("a clean shader logs no preprocess line") {
        auto r = compileCapturingLog("void main() { gl_FragColor = vec4(saturate(0.5)); }\n");
        CHECK(r.ok);
        CHECK(g_ppLog.find("glslang(preprocess)") == std::string::npos);
    }
}
