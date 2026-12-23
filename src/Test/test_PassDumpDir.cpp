#include <doctest.h>

#include "../../standalone_view/pass_dump_dir.hpp"
#include "test_scratch.hpp"

#include <unistd.h>

#include <fstream>

namespace fs = std::filesystem;

namespace
{
// Mull runs many copies of this binary at once, so the directory is per-process.
fs::path scratchDir(const char* leaf) {
    fs::path dir = fs::path(wallpaper::test::ScratchDir("pass_dump_dir", (int)::getpid())) / leaf;
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void touch(const fs::path& p) { std::ofstream(p) << "x"; }
} // namespace

TEST_SUITE("standalone_view::pass_dump_dir") {
    TEST_CASE("erase removes only pass dump outputs") {
        const fs::path dir = scratchDir("mixed");
        touch(dir / "pass_0001_id3_foo_out.ppm");
        touch(dir / "pass_0001_id3_foo_out_alpha.pgm");
        touch(dir / "notes.txt");
        touch(dir / "a.png");
        touch(dir / "pass_x.txt");
        touch(dir / "my_pass_0001.ppm");
        fs::create_directories(dir / "sub");
        touch(dir / "sub" / "pass_0002_id1_a_b.ppm");
        // Empty directory whose name passes the filter: only the regular-file check keeps it.
        fs::create_directories(dir / "pass_0003_id1_dir.ppm");

        CHECK(erasePassDumpOutputs(dir) == 2);
        CHECK(fs::is_directory(dir / "pass_0003_id1_dir.ppm"));

        CHECK_FALSE(fs::exists(dir / "pass_0001_id3_foo_out.ppm"));
        CHECK_FALSE(fs::exists(dir / "pass_0001_id3_foo_out_alpha.pgm"));
        CHECK(fs::exists(dir / "notes.txt"));
        CHECK(fs::exists(dir / "a.png"));
        CHECK(fs::exists(dir / "pass_x.txt"));
        CHECK(fs::exists(dir / "my_pass_0001.ppm"));
        CHECK(fs::exists(dir / "sub" / "pass_0002_id1_a_b.ppm"));
        fs::remove_all(dir);
    }

    TEST_CASE("erase on a missing or empty dir returns zero") {
        const fs::path dir = scratchDir("empty");
        CHECK(erasePassDumpOutputs(dir) == 0);
        CHECK(erasePassDumpOutputs(dir / "does-not-exist") == 0);
        fs::remove_all(dir);
    }
}
