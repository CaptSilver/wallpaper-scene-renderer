#pragma once
// Cleanup of earlier --dump-passes-dir output. Kept free of Qt so a doctest
// can cover it.
#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>

// Every dump file starts with this prefix; VulkanRender.cpp writes them as
// "pass_%04zu_id%d_<shader>_<output>.ppm" plus a "_alpha.pgm" companion.
// Keep the two in step.
inline constexpr const char* kPassDumpPrefix = "pass_";

inline bool IsPassDumpOutputName(const std::string& name) {
    const std::string prefix = kPassDumpPrefix;
    if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) return false;
    auto ends_with = [&](const char* ext) {
        const std::string e = ext;
        return name.size() >= e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0;
    };
    return ends_with(".ppm") || ends_with(".pgm");
}

// Removes earlier pass dumps from the top level of `dir` and nothing else:
// the user may point --dump-passes-dir at a directory that holds other files.
// Returns the number of files removed; 0 if `dir` does not exist.
inline size_t erasePassDumpOutputs(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    size_t          erased = 0;
    for (fs::directory_iterator it(dir, ec), end; ! ec && it != end; it.increment(ec)) {
        if (! it->is_regular_file(ec) || ! IsPassDumpOutputName(it->path().filename().string()))
            continue;
        std::error_code rec;
        if (fs::remove(it->path(), rec) && ! rec) erased++;
    }
    return erased;
}
