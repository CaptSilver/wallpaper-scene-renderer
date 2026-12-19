#include <doctest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <csignal>
#include <sys/resource.h>
#include <unistd.h>

#include "test_scratch.hpp"
#include "WPShaderParser.hpp"
#include "Fs/VFS.h"
#include "Fs/PhysicalFs.h"
#include "Fs/MemBinaryStream.h"

namespace fs = std::filesystem;
using wallpaper::WPShaderInfo;
using wallpaper::WPShaderParser;

namespace
{
class EmptyFs : public wallpaper::fs::Fs {
public:
    bool Contains(std::string_view) const override { return false; }
    std::shared_ptr<wallpaper::fs::IBinaryStream> Open(std::string_view) override {
        return nullptr;
    }
    std::shared_ptr<wallpaper::fs::IBinaryStreamW> OpenW(std::string_view) override {
        return nullptr;
    }
};

// Scratch cache directory, emptied on creation and removed on scope exit.
struct CacheDir {
    fs::path path;
    CacheDir() {
        static std::atomic<int> n { 0 };
        path = wallpaper::test::ScratchDir("spvcache" + std::to_string(n++), ::getpid());
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~CacheDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::vector<fs::path> entries(const std::string& ext) const {
        std::vector<fs::path> out;
        for (auto& e : fs::recursive_directory_iterator(path))
            if (e.is_regular_file() && e.path().string().find(ext) != std::string::npos)
                out.push_back(e.path());
        return out;
    }
};

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return { std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
}
void spit(const fs::path& p, const std::string& d) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << d;
}

const char* kFrag = "varying vec2 v_TexCoord;\n"
                    "void main() { gl_FragColor = vec4(v_TexCoord, %F%, 1.0); }\n";

// One compile through the disk cache; `tag` varies the shader so each test
// gets its own cache key (the in-process memo is keyed by source hash).
bool compileCached(wallpaper::fs::VFS& vfs, const std::string& tag,
                   std::vector<wallpaper::ShaderCode>& codes) {
    static const bool initOnce = [] {
        WPShaderParser::InitGlslang();
        return true;
    }();
    (void)initOnce;
    std::string src = kFrag;
    src.replace(src.find("%F%"), 3, tag);
    WPShaderInfo                            info;
    std::vector<wallpaper::WPShaderTexInfo> texs;
    std::vector<wallpaper::WPShaderUnit>    units {
        { wallpaper::ShaderType::FRAGMENT, WPShaderParser::PreShaderSrc(vfs, src, &info, texs), {} }
    };
    return WPShaderParser::CompileToSpv("spv-recovery", units, codes, vfs, &info, texs);
}

// Same path as compileCached but with a body glslang cannot parse.
bool compileBrokenCached(wallpaper::fs::VFS& vfs, std::vector<wallpaper::ShaderCode>& codes) {
    static const bool initOnce = [] {
        WPShaderParser::InitGlslang();
        return true;
    }();
    (void)initOnce;
    const std::string                       src = "void main() { this is not glsl ; }\n";
    WPShaderInfo                            info;
    std::vector<wallpaper::WPShaderTexInfo> texs;
    std::vector<wallpaper::WPShaderUnit>    units {
        { wallpaper::ShaderType::FRAGMENT, WPShaderParser::PreShaderSrc(vfs, src, &info, texs), {} }
    };
    return WPShaderParser::CompileToSpv("spv-recovery", units, codes, vfs, &info, texs);
}

std::unique_ptr<wallpaper::fs::VFS> makeVfs(const CacheDir& dir) {
    auto vfs = std::make_unique<wallpaper::fs::VFS>();
    REQUIRE(vfs->Mount("/assets", std::make_unique<EmptyFs>()));
    REQUIRE(vfs->Mount("/cache", wallpaper::fs::CreatePhysicalFs(dir.path.string()), "cache"));
    return vfs;
}
} // namespace

TEST_SUITE("SPV cache recovery") {
    TEST_CASE("a shader that fails to compile is never written to the cache") {
        CacheDir                           dir;
        auto                               vfs = makeVfs(dir);
        std::vector<wallpaper::ShaderCode> codes;
        CHECK(compileBrokenCached(*vfs, codes));
        CHECK(codes.empty());
        CHECK(dir.entries(".spvs").empty());
    }

    TEST_CASE("a truncated entry is recompiled and rewritten") {
        CacheDir                           dir;
        auto                               vfs = makeVfs(dir);
        std::vector<wallpaper::ShaderCode> first;
        REQUIRE(compileCached(*vfs, "0.25", first));
        REQUIRE_FALSE(first.empty());
        auto spvs = dir.entries(".spvs");
        REQUIRE(spvs.size() == 1);
        const std::string good = slurp(spvs[0]);

        spit(spvs[0], good.substr(0, good.size() / 2));
        std::vector<wallpaper::ShaderCode> second;
        CHECK(compileCached(*vfs, "0.25", second));
        CHECK(second == first);
        CHECK(slurp(spvs[0]) == good);
    }

    TEST_CASE("a zero-byte entry is recompiled and rewritten") {
        CacheDir                           dir;
        auto                               vfs = makeVfs(dir);
        std::vector<wallpaper::ShaderCode> first;
        REQUIRE(compileCached(*vfs, "0.5", first));
        auto spvs = dir.entries(".spvs");
        REQUIRE(spvs.size() == 1);
        const std::string good = slurp(spvs[0]);

        spit(spvs[0], "");
        std::vector<wallpaper::ShaderCode> second;
        CHECK(compileCached(*vfs, "0.5", second));
        CHECK(second == first);
        CHECK(slurp(spvs[0]) == good);
    }

    TEST_CASE("a saved entry leaves no temp files behind") {
        CacheDir                           dir;
        auto                               vfs = makeVfs(dir);
        std::vector<wallpaper::ShaderCode> codes;
        REQUIRE(compileCached(*vfs, "0.75", codes));
        CHECK(dir.entries(".tmp.").empty());
        CHECK_FALSE(dir.entries(".spvs").empty());
    }

    TEST_CASE("an open write stream does not touch the existing entry until it closes") {
        CacheDir                  dir;
        wallpaper::fs::PhysicalFs pfs(dir.path.string());
        {
            auto w = pfs.OpenW("/entry.bin");
            REQUIRE(w);
            w->Write("old", 3);
        }
        REQUIRE(slurp(dir.path / "entry.bin") == "old");
        {
            auto w = pfs.OpenW("/entry.bin");
            REQUIRE(w);
            w->Write("newer", 5);
            CHECK(slurp(dir.path / "entry.bin") == "old");
        }
        CHECK(slurp(dir.path / "entry.bin") == "newer");
        CHECK(dir.entries(".tmp.").empty());
    }

    TEST_CASE("a failed rename discards the temp file and leaves the target untouched") {
        CacheDir                  dir;
        wallpaper::fs::PhysicalFs pfs(dir.path.string());
        {
            auto w = pfs.OpenW("/entry.bin");
            REQUIRE(w);
            w->Write("data", 4);
            // A non-empty directory at the target makes the final rename fail.
            fs::create_directories(dir.path / "entry.bin");
            spit(dir.path / "entry.bin" / "keep", "x");
        }
        CHECK(dir.entries(".tmp.").empty());
        CHECK(fs::is_directory(dir.path / "entry.bin"));
        CHECK(slurp(dir.path / "entry.bin" / "keep") == "x");
    }

    TEST_CASE("a write that hits the file size limit keeps the previous entry") {
        CacheDir                  dir;
        wallpaper::fs::PhysicalFs pfs(dir.path.string());
        {
            auto w = pfs.OpenW("/entry.bin");
            REQUIRE(w);
            w->Write("old", 3);
        }
        // Exceeding RLIMIT_FSIZE fails the write the way a full disk does.
        // Small payloads fail at flush time, large ones inside fwrite itself.
        // Restores the limit and signal disposition even if a REQUIRE throws.
        struct FsizeLimit {
            void (*prev)(int);
            rlimit old {};
            FsizeLimit(): prev(std::signal(SIGXFSZ, SIG_IGN)) {
                getrlimit(RLIMIT_FSIZE, &old);
                rlimit tight   = old;
                tight.rlim_cur = 8;
                setrlimit(RLIMIT_FSIZE, &tight);
            }
            ~FsizeLimit() {
                setrlimit(RLIMIT_FSIZE, &old);
                std::signal(SIGXFSZ, prev);
            }
        };
        for (size_t len : { size_t(64), size_t(1) << 20 }) {
            {
                FsizeLimit limit;
                auto       w = pfs.OpenW("/entry.bin");
                REQUIRE(w);
                w->Write(std::string(len, 'x').data(), len);
            }
            CHECK(slurp(dir.path / "entry.bin") == "old");
            CHECK(dir.entries(".tmp.").empty());
        }
    }

    TEST_CASE("two streams open on one path publish exactly one whole payload") {
        CacheDir                  dir;
        wallpaper::fs::PhysicalFs pfs(dir.path.string());
        const std::string         a(4096, 'a');
        const std::string         b(2048, 'b');
        {
            auto first  = pfs.OpenW("/entry.bin");
            auto second = pfs.OpenW("/entry.bin");
            REQUIRE(first);
            REQUIRE(second);
            first->Write(a.data(), a.size());
            second->Write(b.data(), b.size());
        }
        const std::string got = slurp(dir.path / "entry.bin");
        CHECK((got == a || got == b));
        CHECK(dir.entries(".tmp.").empty());
    }

    TEST_CASE("opening a write stream on a directory fails without a temp file") {
        CacheDir                  dir;
        wallpaper::fs::PhysicalFs pfs(dir.path.string());
        fs::create_directories(dir.path / "entry.bin");
        CHECK(pfs.OpenW("/entry.bin") == nullptr);
        CHECK(dir.entries(".tmp.").empty());
    }

    TEST_CASE("a zero-length write does not discard the entry") {
        CacheDir                  dir;
        wallpaper::fs::PhysicalFs pfs(dir.path.string());
        {
            auto w = pfs.OpenW("/entry.bin");
            REQUIRE(w);
            w->Write("", 0);
            w->Write("data", 4);
            w->Write("", 0);
        }
        CHECK(slurp(dir.path / "entry.bin") == "data");
        CHECK(dir.entries(".tmp.").empty());
    }
}
