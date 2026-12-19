#pragma once

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <system_error>
#include <unistd.h>
#include "Fs.h"
#include "CBinaryStream.h"
#include "Utils/Logging.h"

namespace wallpaper
{
namespace fs
{

// Write stream that fills `<path>.tmp.<pid>.<n>` and renames it over `path`
// when the stream is destroyed.  Writing the final name directly leaves a
// truncated file behind if the process dies or the disk fills mid-write, and
// readers of a cache entry then see it on every later load.  A write error
// (a failed fwrite or flush, both visible through ferror) discards the temp
// file and leaves whatever was at `path` before untouched.
class AtomicWriteStream : public CBinaryStream<IBinaryStreamW> {
    using Base = CBinaryStream<IBinaryStreamW>;

public:
    static std::shared_ptr<IBinaryStreamW> Create(const std::filesystem::path& target) {
        static std::atomic<unsigned> counter { 0 };
        auto                         tmp = target;
        tmp += ".tmp." + std::to_string(::getpid()) + "." + std::to_string(counter++);
        if (std::filesystem::is_directory(target)) {
            LOG_ERROR("can't open: \'%s\', which is a directory", target.c_str());
            return nullptr;
        }
        std::FILE* file = std::fopen(tmp.c_str(), "wb+");
        if (file == nullptr) {
            LOG_ERROR("can't open: %s", tmp.c_str());
            return nullptr;
        }
        return std::shared_ptr<IBinaryStreamW>(new AtomicWriteStream(target, tmp, file));
    }

    // Runs before the base destructor closes the FILE, so the rename happens
    // on an open (but flushed) descriptor; that is fine on POSIX.  A failed
    // close after a successful flush is not observable from here.
    ~AtomicWriteStream() override {
        std::error_code ec;
        bool            ok = std::fflush(m_file) == 0 && ! std::ferror(m_file);
        if (ok) {
            std::filesystem::rename(m_tmp, m_target, ec);
            if (ec) {
                LOG_ERROR("rename \'%s\' to \'%s\' failed: %s",
                          m_tmp.c_str(),
                          m_target.c_str(),
                          ec.message().c_str());
                ok = false;
            }
        } else {
            LOG_ERROR("write to \'%s\' failed, entry discarded", m_target.c_str());
        }
        if (! ok) std::filesystem::remove(m_tmp, ec);
    }

private:
    AtomicWriteStream(std::filesystem::path target, std::filesystem::path tmp, std::FILE* file)
        : Base(tmp.native(), file),
          m_target(std::move(target)),
          m_tmp(std::move(tmp)),
          m_file(file) {}

    std::filesystem::path m_target;
    std::filesystem::path m_tmp;
    std::FILE*            m_file; // owned and closed by Base
};

class PhysicalFs : public Fs {
public:
    PhysicalFs(std::string_view physicalPath): m_path(physicalPath) {}
    virtual ~PhysicalFs() = default;
    bool Contains(std::string_view path) const override {
        auto fullpath = m_path / path.substr(1);
        return std::filesystem::exists(fullpath);
    }
    std::shared_ptr<IBinaryStream> Open(std::string_view path) override {
        return CreateCBinaryStream(FullPath(path));
    }
    std::shared_ptr<IBinaryStreamW> OpenW(std::string_view path) override {
        std::filesystem::path full_path { FullPath(path) };
        std::filesystem::create_directories(full_path.parent_path());
        return AtomicWriteStream::Create(full_path);
    }

private:
    std::string FullPath(std::string_view path) const {
        auto fullpath = m_path / path.substr(1);
        return fullpath.string();
    }
    std::filesystem::path m_path;
};

inline std::unique_ptr<PhysicalFs> CreatePhysicalFs(std::string_view path, bool create = false) {
    if (! std::filesystem::exists(path)) {
        if (create) {
            if (! std::filesystem::create_directories(path)) {
                LOG_ERROR("mkdir \"%s\" failed", path.data());
                return nullptr;
            }
        } else {
            LOG_ERROR("\"%s\" not exists", path.data());
            return nullptr;
        }
    }
    return std::make_unique<PhysicalFs>(path);
}
} // namespace fs
} // namespace wallpaper
