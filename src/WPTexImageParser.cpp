#include "WPTexImageParser.hpp"

#include "Type.hpp"
#include "WPTexImageHelpers.h"
#include "TexVariants.hpp"
#include "WPCommon.hpp"
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <lz4.h>

#include "SpriteAnimation.hpp"
#include "Utils/Algorism.h"
#include "Utils/SceneProfiler.h"
#include "Fs/VFS.h"
#include "Utils/BitFlags.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wallpaper
{
namespace
{
// Where the extracted video goes: the plugin cache when the host gave one,
// else the per-user runtime dir, else a per-uid dir under the temp dir. Never a
// fixed name in a shared directory. `shared` marks the temp-dir fallback, whose
// parent anyone can write to, so the dir itself must be vetted.
struct VideoBase {
    std::filesystem::path path;
    bool                  shared { false };
};

VideoBase VideoBaseDir(const std::string& cachePath) {
    if (! cachePath.empty()) return { cachePath, false };
    if (const char* run = std::getenv("XDG_RUNTIME_DIR"); run && *run) return { run, false };
    std::error_code ec;
    auto            tmp = std::filesystem::temp_directory_path(ec);
    if (ec) tmp = "/tmp";
    return { tmp / ("wek-" + std::to_string(geteuid())), true };
}

std::string ErrnoText(const char* step, const std::filesystem::path& path, int err) {
    return std::string(step) + " '" + path.string() + "': " + std::strerror(err);
}

// Create `dir` mode 0700 if missing, and refuse one that is a symlink or
// belongs to someone else (another user could have pre-created it). On
// failure `why` names the step and path.
bool PreparePrivateDir(const std::filesystem::path& dir, std::string& why) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        why = ErrnoText("cannot create directory", dir, ec.value());
        return false;
    }
    struct stat st {};
    if (::lstat(dir.c_str(), &st) != 0) {
        why = ErrnoText("cannot stat directory", dir, errno);
        return false;
    }
    if (! S_ISDIR(st.st_mode)) {
        why = "'" + dir.string() + "' is a symlink or not a directory";
        return false;
    }
    if (st.st_uid != geteuid()) {
        why = "directory '" + dir.string() + "' is owned by another user";
        return false;
    }
    if (::chmod(dir.c_str(), 0700) != 0) {
        why = ErrnoText("cannot chmod directory", dir, errno);
        return false;
    }
    return true;
}

// Writes the payload to <base>/video_tex/<safeName>.mp4 and returns that path,
// or an empty string on failure with the reason in `why`. The data goes to a
// fresh O_EXCL temp file and is renamed into place, so a symlink planted at the
// final name is replaced rather than followed.
std::string ExtractVideoPayload(const std::string& cachePath, const std::string& safeName,
                                const char* data, size_t size, std::string& why) {
    VideoBase base = VideoBaseDir(cachePath);
    if (base.shared) {
        if (! PreparePrivateDir(base.path, why)) return {};
    } else {
        std::error_code ec;
        std::filesystem::create_directories(base.path, ec);
        if (ec) {
            why = ErrnoText("cannot create directory", base.path, ec.value());
            return {};
        }
    }
    std::filesystem::path dir = base.path / "video_tex";
    if (! PreparePrivateDir(dir, why)) return {};

    std::string finalPath = (dir / (safeName + ".mp4")).string();
    std::string tmpPath   = finalPath + ".XXXXXX";
    int         fd        = ::mkstemp(tmpPath.data());
    if (fd < 0) {
        why = ErrnoText("cannot create temp file", tmpPath, errno);
        return {};
    }
    size_t off = 0;
    while (why.empty() && off < size) {
        ssize_t n = ::write(fd, data + off, size - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) why = ErrnoText("cannot write", tmpPath, n < 0 ? errno : EIO);
        else off += (size_t)n;
    }
    if (::close(fd) != 0 && why.empty()) why = ErrnoText("cannot close", tmpPath, errno);
    if (why.empty() && ::rename(tmpPath.c_str(), finalPath.c_str()) != 0)
        why = ErrnoText("cannot rename into place", finalPath, errno);
    if (! why.empty()) {
        ::unlink(tmpPath.c_str());
        return {};
    }
    return finalPath;
}
} // namespace
} // namespace wallpaper

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <iostream>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

using namespace wallpaper;

enum class WPTexFlagEnum : uint32_t
{
    // true for no bilinear
    noInterpolation = 0,
    // true for no repeat
    clampUVs = 1,
    sprite   = 2,

    compo1 = 20,
    compo2 = 21,
    compo3 = 22
};
using WPTexFlags = BitFlags<WPTexFlagEnum>;

namespace
{

using namespace wallpaper::teximage_helpers;

// Hostile-input bounds for Parse().  Wallpaper Engine ships textures up to 4K
// per side with ≤13 mips and ≤6 slots (cube faces) in practice; the three
// plausibility caps right below (image count, mipmap count, per-axis mip
// dimension) sit well above any real .tex while keeping fuzz inputs from
// declaring 80GB image_count, INT32_MAX dimensions, or thousands of mip
// levels. The cumulative byte budget further down is a different kind of
// cap -- see the comment above it -- since a real texture can get close to
// that one.
//
// Surfaced by fuzz_WPTexImageParser pathologies — a 105-byte hostile .tex
// embedding a TGA with declared dims 10000×10000 routes through
// stbi_load_from_memory and allocates ~716MB before failing on truncated input;
// a many-mip header with each mip declaring decompressed_size near the 256MB
// per-allocation cap accumulates total RSS across slot.mipmaps[].data without
// bound.
//
// Each LOG_INFO names the field and the rejected value so journal forensics on
// a refused texture localises the bad header field.
constexpr usize kMaxImageCount   = 16;
constexpr usize kMaxMipmapCount  = 24;
constexpr i32   kMaxMipmapDim    = 16384;
// Cumulative texture budget: the host-heap bytes one .tex may keep resident
// in slot.mipmaps[].data while Parse() decodes it from untrusted workshop
// content. Unlike the plausibility caps above, this bounds accumulation
// across many mips rather than rejecting one bad field outright -- it's a
// fuzz-derived DoS margin, not an estimate of how big a real texture gets.
//
// Default is 2 GiB: large multi-frame sprites exist (e.g. Hackercore's
// 7680x8000 sheet), and the old hard 1 GiB cap dropped them to a 1x1
// fallback (a blank wallpaper) instead of just costing more memory. The
// 256 MB per-allocation cap below still bounds any single mip, but a
// texture built from many mips near that cap can still run the cumulative
// total up to this budget -- accepted, since rejecting it would mean
// blanking a real wallpaper.
//
// Two independent ways to change it, matching how every other WEKDE_*/WEK_*
// knob in this codebase splits runtime vs. build time: WEKDE_MAX_TEX_BYTES
// overrides it per run (DefaultMaxTexBytes(), read fresh whenever a
// WPTexImageParser is constructed without an explicit budget);
// WEK_MAX_TEX_BYTES overrides the compiled-in default for packagers who want
// to ship a different one.
#ifndef WEK_MAX_TEX_BYTES
#  define WEK_MAX_TEX_BYTES (2ll * 1024 * 1024 * 1024)
#endif
constexpr i64 kMaxTotalBytes = WEK_MAX_TEX_BYTES;
constexpr i32   kMaxEmbeddedDim  = 16384;

std::vector<char> Lz4Decompress(const char* src, int size, int decompressed_size) {
    std::vector<char> dst((usize)decompressed_size);
    int               load_size = LZ4_decompress_safe(src, dst.data(), size, decompressed_size);
    if (load_size < decompressed_size) {
        LOG_ERROR("lz4 decompress failed");
        return {};
    }
    return dst;
}
// Header records and per-mip patches of conditional variants (TexVariants.hpp).
// Every file in the wild carries a handful; the cap only bounds hostile input.
constexpr i32 kMaxTexVariants = 64;
// Smallest variant header record: three i32 plus the JSON's NUL.
constexpr usize kVariantRecordMinBytes = 13;
// Every patch record is eight i32 ahead of its bytes.
constexpr usize kVariantPatchHeaderBytes = 32;

// Reads the variant table that follows imageType in a TEXB0004 header: a count,
// then per variant {i32 1, i32 index, i32 0, NUL-terminated JSON condition}.
// A record whose fixed fields or JSON are not the known shape is logged and
// dropped, so its variant can never be selected and the base image shows.
// Returns false when the count cannot fit the rest of the stream.
bool LoadVariantTable(fs::IBinaryStream& file, ImageHeader& header) {
    i32 count = file.ReadInt32();
    if (count < 0 || count > kMaxTexVariants ||
        ! CountFitsStream(file, (usize)count, kVariantRecordMinBytes)) {
        LOG_ERROR("tex: variant count %d is not plausible for this file", count);
        return false;
    }
    header.extraHeader["variantcount"].val = count;
    for (i32 i = 0; i < count; i++) {
        i32         tag   = file.ReadInt32();
        i32         index = file.ReadInt32();
        i32         pad   = file.ReadInt32();
        std::string json  = file.ReadStr();
        auto        cond  = texvariant::ParseCondition(index, json);
        if (tag != 1 || pad != 0 || ! cond) {
            LOG_INFO("tex: ignoring variant record %d (tag=%d index=%d pad=%d): %.200s",
                     i,
                     tag,
                     index,
                     pad,
                     json.c_str());
            continue;
        }
        header.variants.push_back(std::move(*cond));
    }
    return true;
}

// One patch of the selected variant for a single mip, still LZ4-compressed.
struct MipVariantPatch {
    i32               x { 0 }, y { 0 }, w { 0 }, h { 0 };
    std::vector<char> bytes;
};

// Reads the trailer a file with variants stores after each mip:
// {i32 1, i32 n} then n patches of {i32 1, i32 index, i32 x, i32 y, i32 w,
// i32 h, i32 13, i32 size} + `size` LZ4 bytes. Keeps the patches belonging to
// `selected` (0 keeps nothing) and seeks past the rest. A selected patch
// whose fixed fields are unfamiliar is logged and skipped, leaving that mip
// on the base image. Returns false when the trailer overruns the stream.
bool ReadMipVariantTrailer(fs::IBinaryStream& file, const std::string& name, usize mip,
                           i32 selected, std::vector<MipVariantPatch>& out) {
    i32 lead = file.ReadInt32();
    i32 n    = file.ReadInt32();
    if (n < 0 || n > kMaxTexVariants ||
        ! CountFitsStream(file, (usize)n, kVariantPatchHeaderBytes)) {
        LOG_ERROR("tex '%s' mip[%zu]: variant patch count %d exceeds stream", name.c_str(), mip, n);
        return false;
    }
    for (i32 i = 0; i < n; i++) {
        i32 rec[8];
        for (auto& v : rec) v = file.ReadInt32();
        const i32 size = rec[7];
        if (size < 0 || ! CountFitsStream(file, (usize)size)) {
            LOG_ERROR(
                "tex '%s' mip[%zu]: variant patch size %d exceeds stream", name.c_str(), mip, size);
            return false;
        }
        if (rec[1] != selected || selected == 0) {
            file.SeekCur(size);
            continue;
        }
        if (lead != 1 || rec[0] != 1 || rec[6] != 13) {
            LOG_INFO("tex '%s' mip[%zu]: skipping variant %d patch with unknown "
                     "fields (lead=%d tag=%d kind=%d)",
                     name.c_str(),
                     mip,
                     selected,
                     lead,
                     rec[0],
                     rec[6]);
            file.SeekCur(size);
            continue;
        }
        MipVariantPatch p { rec[2], rec[3], rec[4], rec[5], std::vector<char>((usize)size) };
        file.Read(p.bytes.data(), (usize)size);
        out.push_back(std::move(p));
    }
    return true;
}

bool HasVariantTrailers(const ImageHeader& header) {
    auto it = header.extraHeader.find("variantcount");
    return it != header.extraHeader.end() && it->second.val > 0;
}

// Decompresses `patch` and copies it over its rectangle of `mip`. A patch
// that does not decode to exactly its rectangle's size, or does not fit the
// mip, leaves the mip on the base image.
void ApplyMipVariantPatch(const std::string& name, usize mip_index, TextureFormat fmt,
                          std::vector<char>& mip, i32 mipW, i32 mipH,
                          const MipVariantPatch& patch) {
    const i64         want = texvariant::RegionBytes(fmt, patch.w, patch.h);
    std::vector<char> raw;
    if (want > 0 && want <= (i64)mip.size())
        raw = Lz4Decompress(patch.bytes.data(), (int)patch.bytes.size(), (int)want);
    if (raw.empty() || ! texvariant::BlitPatch(fmt,
                                               reinterpret_cast<uint8_t*>(mip.data()),
                                               (isize)mip.size(),
                                               mipW,
                                               mipH,
                                               reinterpret_cast<const uint8_t*>(raw.data()),
                                               (isize)raw.size(),
                                               patch.x,
                                               patch.y,
                                               patch.w,
                                               patch.h)) {
        LOG_ERROR("tex '%s' mip[%zu]: variant patch %dx%d at (%d,%d) does not fit the "
                  "%dx%d mip, keeping the base image",
                  name.c_str(),
                  mip_index,
                  patch.w,
                  patch.h,
                  patch.x,
                  patch.y,
                  mipW,
                  mipH);
    }
}

bool LoadHeader(fs::IBinaryStream& file, ImageHeader& header) {
    header.extraHeader["texv"].val = ReadTexVesion(file);
    header.extraHeader["texi"].val = ReadTexVesion(file);

    header.format = ToTexFormate(file.ReadInt32());
    WPTexFlags flags(file.ReadUint32());
    {
        header.isSprite     = flags[WPTexFlagEnum::sprite];
        header.sample.wrapS = header.sample.wrapT =
            flags[WPTexFlagEnum::clampUVs] ? TextureWrap::CLAMP_TO_EDGE : TextureWrap::REPEAT;
        header.sample.minFilter = header.sample.magFilter =
            flags[WPTexFlagEnum::noInterpolation] ? TextureFilter::NEAREST : TextureFilter::LINEAR;
        header.extraHeader["compo1"].val = flags[WPTexFlagEnum::compo1];
        header.extraHeader["compo2"].val = flags[WPTexFlagEnum::compo2];
        header.extraHeader["compo3"].val = flags[WPTexFlagEnum::compo3];
    }

    /*
        picture:
        width, height --> pow of 2 (tex size)
        mapw, maph    --> pic size
        mips
        mipw,miph     --> pow of 2

        sprites:
        width, height --> piece of sprite sheet
        mapw, maph    --> same
        1 mip
        mipw,mimp     --> tex size
    */

    header.width  = file.ReadInt32();
    header.height = file.ReadInt32();
    // in sprite this mean one pic
    header.mapWidth  = file.ReadInt32();
    header.mapHeight = file.ReadInt32();

    file.ReadInt32(); // unknown

    header.extraHeader["texb"].val = ReadTexVesion(file);

    header.count = file.ReadInt32();

    if (header.extraHeader["texb"].val >= 3) header.type = static_cast<ImageType>(file.ReadInt32());
    if (header.extraHeader["texb"].val >= 4) return LoadVariantTable(file, header);
    return true;
}

inline ImageHeader MakeFallbackHeader() {
    ImageHeader header;
    header.width     = 1;
    header.height    = 1;
    header.mapWidth  = 1;
    header.mapHeight = 1;
    header.format    = TextureFormat::RGBA8;
    header.count     = 1;
    return header;
}

// The renderer's one "we have no real texture to show" image: a 1x1 opaque
// white pixel. Parse() returns this for an "_alias_"-prefixed name with no
// backing file. Not exported: the only other place that wanted a "nothing to
// show" placeholder (the media system textures) needs its slot's registered
// size to stay non-degenerate for later real thumbnails, so it builds its own
// transparent placeholder instead of reusing this one -- see
// WPMediaSystemTexture.cpp's ResolveMediaSystemTexture.
inline std::shared_ptr<Image> MakeFallbackImage(const std::string& name) {
    auto  img_ptr = std::make_shared<Image>();
    auto& img     = *img_ptr;
    img.key       = name;
    img.header    = MakeFallbackHeader();

    Image::Slot slot;
    slot.width  = 1;
    slot.height = 1;

    ImageData mipmap;
    mipmap.width  = 1;
    mipmap.height = 1;
    mipmap.size   = 4;
    mipmap.data   = ImageDataPtr(new uint8_t[4] { 255, 255, 255, 255 }, [](uint8_t* p) {
        delete[] p;
    });
    slot.mipmaps.push_back(std::move(mipmap));
    img.slots.push_back(std::move(slot));
    return img_ptr;
}

} // namespace

i64 wallpaper::DefaultMaxTexBytes() {
    // Per-call getenv(), no caching -- matches WEKDE_MSAA / WEKDE_DEBUG_FRAMETIME:
    // Parse() isn't hot enough for a getenv() to matter, and this way a test
    // (or an operator re-running with the var set) sees the new value without
    // a process restart.
    const char* env = std::getenv("WEKDE_MAX_TEX_BYTES");
    if (! env) return kMaxTotalBytes;
    char* end = nullptr;
    errno     = 0;
    long long v = std::strtoll(env, &end, 10);
    if (end == env || *end != '\0' || errno == ERANGE || v <= 0) {
        LOG_ERROR("WEKDE_MAX_TEX_BYTES=\"%s\" is not a positive byte count, "
                  "keeping the %lld-byte compile-time default",
                  env, (long long)kMaxTotalBytes);
        return kMaxTotalBytes;
    }
    return (i64)v;
}

void WPTexImageParser::RegisterImage(const std::string& key, std::shared_ptr<Image> img) {
    std::lock_guard<std::mutex> lock(m_registered_mutex);
    m_registered[key] = std::move(img);
}

std::shared_ptr<Image> WPTexImageParser::Parse(const std::string& name) {
    WEK_PROFILE_SCOPE("WPTexImageParser::Parse");
    {
        std::lock_guard<std::mutex> lock(m_registered_mutex);
        if (auto it = m_registered.find(name); it != m_registered.end()) {
            return it->second;
        }
    }
    std::string path = "/assets/materials/" + name + ".tex";
    if (IsAliasTexture(name) && ! m_vfs->Contains(path)) {
        LOG_INFO("using fallback 1x1 white texture for \"%s\"", name.c_str());
        return MakeFallbackImage(name);
    }
    std::shared_ptr<Image> img_ptr = std::make_shared<Image>();
    auto&                  img     = *img_ptr;
    img.key                        = name;
    auto pfile                     = m_vfs->Open(path);
    if (! pfile) return nullptr;
    auto& file     = *pfile;
    auto  startpos = file.Tell();
    if (! LoadHeader(file, img.header)) return nullptr;
    const i32 variant = texvariant::SelectVariant(img.header.variants, m_variantSelector);
    if (variant != 0)
        LOG_INFO("tex '%s': user properties select variant %d", name.c_str(), variant);

    {
        LOG_INFO("tex '%s': %dx%d fmt=%s sprite=%d count=%d",
                 name.c_str(),
                 img.header.width,
                 img.header.height,
                 ToString(img.header.format).c_str(),
                 (int)img.header.isSprite,
                 img.header.count);
    }

    // image
    i32 _image_count = img.header.count;
    if (_image_count < 0) return nullptr;
    usize image_count = (usize)_image_count;

    if (image_count > kMaxImageCount) {
        LOG_INFO("tex '%s': image_count %zu exceeds plausibility cap %zu",
                 name.c_str(), image_count, kMaxImageCount);
        return nullptr;
    }
    if (! CountFitsStream(file, image_count)) {
        LOG_ERROR("tex '%s': image_count %zu exceeds stream", name.c_str(), image_count);
        return nullptr;
    }
    img.slots.resize(image_count);

    // Cumulative byte budget across every mip in every slot.  Caps the total
    // RSS a single Parse() can request — a per-allocation cap alone leaves the
    // door open to N slots × M mips × cap accumulating without bound.
    i64 total_bytes = 0;
    for (usize i_image = 0; i_image < image_count; i_image++) {
        auto& img_slot = img.slots[i_image];
        auto& mipmaps  = img_slot.mipmaps;

        usize mipmap_count = (usize)std::max<i32>(file.ReadInt32(), 0);
        if (mipmap_count > kMaxMipmapCount) {
            LOG_INFO("tex '%s' slot[%zu]: mipmap_count %zu exceeds plausibility cap %zu",
                     name.c_str(), i_image, mipmap_count, kMaxMipmapCount);
            return nullptr;
        }
        if (! CountFitsStream(file, mipmap_count)) {
            LOG_ERROR("tex '%s': mipmap_count %zu exceeds stream", name.c_str(), mipmap_count);
            return nullptr;
        }
        mipmaps.resize(mipmap_count);
        // load image
        for (usize i_mipmap = 0; i_mipmap < mipmap_count; i_mipmap++) {
            auto& mipmap  = mipmaps.at(i_mipmap);
            mipmap.width  = file.ReadInt32();
            mipmap.height = file.ReadInt32();
            if (i_mipmap == 0) {
                img_slot.width  = mipmap.width;
                img_slot.height = mipmap.height;
                SetHeaderPow2(img.header, mipmap.width, mipmap.height);
            }

            bool    LZ4_compressed    = false;
            int32_t decompressed_size = 0;
            // check compress
            if (img.header.extraHeader["texb"].val > 1) {
                LZ4_compressed    = file.ReadInt32() == 1;
                decompressed_size = file.ReadInt32();
            }

            i32 src_size = file.ReadInt32();
            if (src_size <= 0 || mipmap.width <= 0 || mipmap.height <= 0 || decompressed_size < 0)
                return nullptr;

            // Per-axis plausibility cap.  Real WP textures top out at 4K per
            // side; 16K leaves room for future engine bumps while rejecting
            // the INT32_MAX class of fuzz inputs.
            if (mipmap.width > kMaxMipmapDim || mipmap.height > kMaxMipmapDim) {
                LOG_INFO("tex '%s' mip[%zu]: dimensions %dx%d exceed plausibility cap %d",
                         name.c_str(), i_mipmap,
                         mipmap.width, mipmap.height, kMaxMipmapDim);
                return nullptr;
            }

            // Cap any single-allocation byte count parsed from the .tex
            // header — both decompressed_size below (Lz4Decompress) and
            // raw_size in the MP4-placeholder path further down call
            // std::vector / std::make_unique with this value, and
            // libFuzzer's -malloc_limit_mb=512 trips on multi-hundred-MB
            // allocations.  256 MB sits well above any legitimate single
            // mip (8K × 8K × RGBA32F = 256 MB) and below the fuzz limit.
            // Surfaced by fuzz_WPTexImageParser OOM artifacts:
            //   oom-f282830d880e0ebc5ae123ee52c5fe2a20c1d163  (LZ4 path)
            //   oom-aa47057a0c3b665efa41381957e7a441c40a2fda  (MP4-fallback path)
            constexpr i64 kMaxTexAllocBytes = 256 * 1024 * 1024;
            if ((i64)decompressed_size > kMaxTexAllocBytes) {
                LOG_ERROR("tex '%s': decompressed_size %d exceeds %lld-byte cap",
                          name.c_str(),
                          decompressed_size,
                          (long long)kMaxTexAllocBytes);
                return nullptr;
            }

            if (! CountFitsStream(file, (usize)src_size)) {
                LOG_ERROR("tex '%s': src_size %d exceeds stream", name.c_str(), src_size);
                return nullptr;
            }
            std::vector<char> result((usize)src_size);
            file.Read(result.data(), (usize)src_size);

            std::vector<MipVariantPatch> variant_patches;
            if (HasVariantTrailers(img.header) &&
                ! ReadMipVariantTrailer(file, name, i_mipmap, variant, variant_patches))
                return nullptr;

            // is LZ4 compress
            if (LZ4_compressed) {
                auto decompressed = Lz4Decompress(result.data(), src_size, decompressed_size);
                if (! decompressed.empty()) {
                    src_size = decompressed_size;
                    result   = std::move(decompressed);
                } else {
                    LOG_ERROR("lz4 decompress failed");
                    return nullptr;
                }
            }

            // `result` now holds exactly what this mip keeps if it takes the
            // raw-copy branch below: unchanged src_size if it wasn't
            // LZ4-compressed, or the reassigned src_size (== decompressed_size)
            // if it was -- the compressed buffer itself is gone, freed by the
            // std::move above. The embedded-image branch further down retains
            // stbi's own output buffer instead, so it gates on a different
            // value; the cumulative-budget check happens per-branch below
            // rather than once here, so a mip that's about to be re-decoded
            // into a smaller buffer doesn't get rejected for the container
            // bytes it's about to discard.
            i64 mip_bytes = (i64)src_size;

            // Detect MP4 video data misidentified as raw texture (isVideoMp4 flag not set).
            // MP4 containers start with a size field + "ftyp" signature.
            if (src_size > 8 && result.size() >= 8 &&
                std::memcmp(result.data() + 4, "ftyp", 4) == 0) {
                // Extract MP4 to a private file for the video decoder
                std::string safeName = name;
                for (char& c : safeName) c = SanitizePathSeparatorChar(c);
                std::string why;
                std::string videoPath = ExtractVideoPayload(
                    m_cachePath, safeName, result.data(), (size_t)src_size, why);
                if (videoPath.empty()) {
                    LOG_ERROR("tex '%s': failed to write video payload: %s",
                              name.c_str(),
                              why.c_str());
                } else {
                    LOG_INFO("tex '%s' mip[%zu]: extracted MP4 video (%d bytes) to %s",
                             name.c_str(),
                             i_mipmap,
                             src_size,
                             videoPath.c_str());
                }
                if (! variant_patches.empty())
                    LOG_INFO("tex '%s' mip[%zu]: variant patches do not apply to a video",
                             name.c_str(),
                             i_mipmap);
                img.header.isVideoTexture = true;
                img.header.videoFilePath  = videoPath;

                // Use black placeholder for initial texture upload
                i64 raw_size = Rgba8ByteSize(mipmap.width, mipmap.height);
                if (raw_size < 0) {
                    LOG_ERROR("tex '%s': mipmap dimensions %dx%d unsupported",
                              name.c_str(), mipmap.width, mipmap.height);
                    return nullptr;
                }
                if (raw_size > kMaxTexAllocBytes) {
                    LOG_ERROR("tex '%s': mp4 placeholder raw_size %lld (%dx%d) exceeds %lld-byte cap",
                              name.c_str(),
                              (long long)raw_size,
                              mipmap.width, mipmap.height,
                              (long long)kMaxTexAllocBytes);
                    return nullptr;
                }
                // The placeholder buffer is retained in mipmap.data exactly
                // like any other mip's, so it counts against the cumulative
                // budget the same way the raw-copy and stbi branches do below.
                if (total_bytes + raw_size > m_maxTotalBytes) {
                    LOG_INFO("tex '%s' mip[%zu]: cumulative retained bytes %lld + %lld "
                             "exceeds %lld-byte cap",
                             name.c_str(), i_mipmap,
                             (long long)total_bytes, (long long)raw_size,
                             (long long)m_maxTotalBytes);
                    return nullptr;
                }
                total_bytes += raw_size;

                auto buf = std::make_unique<uint8_t[]>((usize)raw_size);
                std::memset(buf.get(), 0, (usize)raw_size);
                mipmap.data = ImageDataPtr(buf.release(), [](uint8_t* p) {
                    delete[] p;
                });
                mipmap.size = raw_size;
                continue;
            }
            // is image container
            if (img.header.extraHeader["texb"].val >= 3 && img.header.type != ImageType::UNKNOWN) {
                if (! variant_patches.empty())
                    LOG_INFO("tex '%s' mip[%zu]: variant patches do not apply to an embedded "
                             "image",
                             name.c_str(),
                             i_mipmap);
                // Pre-validate the embedded image's declared dimensions before
                // calling stbi_load_from_memory.  stbi allocates its output
                // buffer up front from the decoded image header (TGA/PNG/JPEG);
                // a hostile 10K×10K TGA inside an otherwise-empty .tex causes
                // ~716MB RSS + 7s of CPU before stbi errors on truncated
                // pixels.  Reject at the parser boundary instead.
                //
                // Well-formed WP textures store the embedded image at the same
                // dimensions as the mip container declared (mipmap.width/height)
                // — the parser later overwrites mipmap.size with w*h*4 from
                // stbi's output.  Reject if the embedded dims exceed the mip
                // container's, since that's the upper bound the parser would
                // honour anyway, or if either side exceeds the plausibility cap.
                int32_t info_w = 0, info_h = 0, info_n = 0;
                if (! stbi_info_from_memory((const unsigned char*)result.data(),
                                            src_size, &info_w, &info_h, &info_n) ||
                    info_w <= 0 || info_h <= 0 ||
                    info_w > kMaxEmbeddedDim || info_h > kMaxEmbeddedDim ||
                    info_w > mipmap.width || info_h > mipmap.height) {
                    LOG_INFO("tex '%s' mip[%zu]: embedded image dims %dx%d "
                             "outside mip container %dx%d / plausibility cap %d",
                             name.c_str(), i_mipmap,
                             info_w, info_h,
                             mipmap.width, mipmap.height,
                             kMaxEmbeddedDim);
                    return nullptr;
                }
                // This mip keeps stbi's own decoded buffer below, not
                // `result` (the container bytes get freed once stbi has its
                // own copy) -- gate on stbi's output size, not the container
                // size in mip_bytes, so a small image inside a padded/oversized
                // container isn't charged for bytes it doesn't keep.
                i64 stbi_out = (i64)info_w * info_h * 4;
                if (total_bytes + stbi_out > m_maxTotalBytes) {
                    LOG_INFO("tex '%s' mip[%zu]: stbi output %lld for %dx%d "
                             "exceeds cumulative cap %lld",
                             name.c_str(), i_mipmap,
                             (long long)stbi_out, info_w, info_h,
                             (long long)m_maxTotalBytes);
                    return nullptr;
                }
                total_bytes += stbi_out;

                int32_t w = 0, h = 0, n = 0;
                auto*   data = stbi_load_from_memory(
                    (const unsigned char*)result.data(), src_size, &w, &h, &n, 4);
                // stbi_info above only parses the container header, so it accepts
                // an image whose pixel stream is truncated or corrupt -- exactly
                // what a partially-downloaded workshop item carries.  The load can
                // still fail, and on failure stbi leaves w/h/n untouched, so
                // discarding this NULL stored a mip with no data and a size read
                // from uninitialised stack.  The Vulkan staging memcpy dereferenced
                // it later, far from the cause.
                if (data == nullptr) {
                    LOG_ERROR("tex '%s' mip[%zu]: embedded image failed to decode: %s",
                              name.c_str(),
                              i_mipmap,
                              stbi_failure_reason());
                    return nullptr;
                }
                mipmap.data = ImageDataPtr((uint8_t*)data, [](uint8_t* data) {
                    stbi_image_free((unsigned char*)data);
                });
                src_size    = w * h * 4;
            } else {
                // Plain raw-copy path: `result` (mip_bytes) is exactly what
                // gets retained in mipmap.data, so gate on it directly here,
                // before the allocation below.
                if (total_bytes + mip_bytes > m_maxTotalBytes) {
                    LOG_INFO("tex '%s' mip[%zu]: cumulative retained bytes %lld + %lld "
                             "exceeds %lld-byte cap",
                             name.c_str(), i_mipmap,
                             (long long)total_bytes, (long long)mip_bytes,
                             (long long)m_maxTotalBytes);
                    return nullptr;
                }
                total_bytes += mip_bytes;

                for (const auto& patch : variant_patches)
                    ApplyMipVariantPatch(name,
                                         i_mipmap,
                                         img.header.format,
                                         result,
                                         mipmap.width,
                                         mipmap.height,
                                         patch);

                auto buf = std::make_unique<uint8_t[]>((usize)src_size);
                std::copy(result.data(), result.data() + src_size, buf.get());
                mipmap.data = ImageDataPtr(buf.release(), [](uint8_t* p) {
                    delete[] p;
                });
            }
            mipmap.size = src_size;
        }
    }
    // Self-cache the parsed image.  Without this every subsequent Parse(name)
    // re-opens the .tex file, re-decompresses all mipmaps, and (worst case
    // for video textures) re-writes the full MP4 payload to disk.
    // On Nightingale 3276911872 the same 19MB MP4 was being dumped 9+ times
    // during init, blocking the render thread long enough that the compositor
    // gave up and showed a black desktop.
    {
        std::lock_guard<std::mutex> lock(m_registered_mutex);
        m_registered[name] = img_ptr;
    }
    return img_ptr;
}

ImageHeader WPTexImageParser::ParseHeader(const std::string& name) {
    {
        std::lock_guard<std::mutex> lock(m_registered_mutex);
        if (auto it = m_registered.find(name); it != m_registered.end()) {
            return it->second->header;
        }
    }
    // Header-only cache: serves repeated ParseHeader calls on the same instance
    // without re-opening the .tex file (e.g. multiple WPSceneParser sites
    // querying the same autosize texture during one scene load).
    if (auto it = m_headerCache.find(name); it != m_headerCache.end()) {
        return it->second;
    }
    ImageHeader header;
    std::string path = "/assets/materials/" + name + ".tex";
    if (IsAliasTexture(name) && ! m_vfs->Contains(path)) {
        return MakeFallbackHeader();
    }
    auto pfile = m_vfs->Open(path);
    if (! pfile) return header;
    auto& file = *pfile;

    if (! LoadHeader(file, header)) return header;
    if (header.count < 0) return header;

    usize image_count = (usize)header.count;

    // load sprite info
    if (header.isSprite) {
        // Every count below comes from the file. Unbounded, a short file
        // allocated per image and looped for billions of iterations reading
        // zeros past the end (fuzz timeout); the same caps Parse() applies.
        auto notASprite = [&header]() {
            header.isSprite = false;
            return header;
        };
        if (image_count > kMaxImageCount || ! CountFitsStream(file, image_count, 4))
            return notASprite();
        // bypass image data, store width and height
        std::vector<std::vector<float>> imageDatas(image_count);
        for (usize i_image = 0; i_image < image_count; i_image++) {
            int mipmap_count = file.ReadInt32();
            if (mipmap_count < 0 || (usize)mipmap_count > kMaxMipmapCount ||
                ! CountFitsStream(file, (usize)mipmap_count, 12))
                return notASprite();
            for (int32_t i_mipmap = 0; i_mipmap < mipmap_count; i_mipmap++) {
                int32_t width  = file.ReadInt32();
                int32_t height = file.ReadInt32();
                if (i_mipmap == 0) {
                    imageDatas.at(i_image) = { (float)width, (float)height };
                    header.mipmap_pow2     = algorism::IsPowOfTwo((u32)((i64)width * height));
                    // The full Parse() path calls SetHeaderPow2() per slot, which
                    // also derives mipmap_larger (mip0 area > map area).  The
                    // header-only path here forgot to, leaving mipmap_larger at
                    // its default false for sprite textures.  That matters for
                    // pictures stored as a single sprite frame inside a larger
                    // power-of-two container (mapWidth/mapHeight < tex size):
                    // WPSceneParser keys g_Texture0Resolution off mipmap_larger,
                    // and a false value collapses the image's UV mapRate to
                    // {1,1}, so the content only fills the map/tex fraction of
                    // the quad (Tomb Raider 1179142239: 3500x2188 image in a
                    // 4096x4096 .tex rendered into the top-left ~85%x53%).
                    // Real animated sprite sheets store map == atlas, so this
                    // stays false for them — only padded pictures flip true.
                    header.mipmap_larger = static_cast<i64>(width) * height >
                                           static_cast<i64>(header.mapWidth) * header.mapHeight;
                }
                if (header.extraHeader["texb"].val > 1) {
                    int32_t LZ4_compressed    = file.ReadInt32();
                    int32_t decompressed_size = file.ReadInt32();
                    (void)LZ4_compressed;
                    (void)decompressed_size;
                }
                long src_size = file.ReadInt32();
                file.SeekCur(src_size);
                std::vector<MipVariantPatch> none;
                if (HasVariantTrailers(header) &&
                    ! ReadMipVariantTrailer(file, name, (usize)i_mipmap, 0, none)) {
                    // No frame table follows a broken trailer; a sprite with
                    // no frames would index an empty animation later.
                    return notASprite();
                }
            }
        }
        // sprite pos
        int32_t texs       = ReadTexVesion(file);
        int32_t framecount = file.ReadInt32();
        // A frame is at least an image id and seven floats.
        if (framecount < 0 || ! CountFitsStream(file, (usize)framecount, 32)) return notASprite();
        if (texs > 3) {
            LOG_ERROR("Unkown texs version");
        }
        if (texs == 3) {
            i32 width  = file.ReadInt32();
            i32 height = file.ReadInt32();
            (void)width;
            (void)height;
        }

        for (int32_t i = 0; i < framecount; i++) {
            SpriteFrame sf;
            sf.imageId = file.ReadInt32();
            // The imageId range check alone is not enough: a slot whose declared
            // mipmap_count was 0 never had its {width,height} pair written, so it
            // is still an empty vector even though its index is in range.  Reading
            // [0]/[1] off it is an out-of-bounds access on a valid-looking id.
            if (sf.imageId < 0 || (usize)sf.imageId >= imageDatas.size() ||
                imageDatas.at((usize)sf.imageId).size() < 2) {
                LOG_ERROR("invalid sprite imageId %d (image_count=%zu, slot has %zu dims), "
                          "skipping sprite",
                          sf.imageId,
                          imageDatas.size(),
                          (usize)sf.imageId < imageDatas.size()
                              ? imageDatas.at((usize)sf.imageId).size()
                              : (usize)0);
                header.isSprite = false;
                break;
            }
            float spriteWidth  = imageDatas.at((usize)sf.imageId)[0];
            float spriteHeight = imageDatas.at((usize)sf.imageId)[1];

            sf.frametime = file.ReadFloat();
            if (texs == 1) {
                sf.x        = (float)file.ReadInt32() / spriteWidth;
                sf.y        = (float)file.ReadInt32() / spriteHeight;
                sf.xAxis[0] = (float)file.ReadInt32();
                sf.xAxis[1] = (float)file.ReadInt32();
                sf.yAxis[0] = (float)file.ReadInt32();
                sf.yAxis[1] = (float)file.ReadInt32();
            } else {
                sf.x        = file.ReadFloat() / spriteWidth;
                sf.y        = file.ReadFloat() / spriteHeight;
                sf.xAxis[0] = file.ReadFloat();
                sf.xAxis[1] = file.ReadFloat();
                sf.yAxis[0] = file.ReadFloat();
                sf.yAxis[1] = file.ReadFloat();
            }
            sf.width  = (float)std::sqrt(std::pow(sf.xAxis[0], 2) + std::pow(sf.xAxis[1], 2));
            sf.height = (float)std::sqrt(std::pow(sf.yAxis[0], 2) + std::pow(sf.yAxis[1], 2));
            sf.xAxis[0] /= spriteWidth;
            sf.xAxis[1] /= spriteWidth;
            sf.yAxis[0] /= spriteHeight;
            sf.yAxis[1] /= spriteHeight;
            sf.rate = sf.height / sf.width;
            header.spriteAnim.AppendFrame(sf);
        }
    } else {
        i32 mipmap_count = file.ReadInt32();
        (void)mipmap_count;
        i32 width  = file.ReadInt32();
        i32 height = file.ReadInt32();
        SetHeaderPow2(header, width, height);
    }
    // Diagnostic: surfaces atlas/content mismatches (mipmap_larger) and sprite
    // vs picture classification — the inputs to the g_Texture0Resolution /
    // image UV mapRate decision in WPSceneParser.  Kept for future audits of
    // padded-picture textures (see Tomb Raider 1179142239 background fix).
    LOG_INFO("TEXHDR '%s' sprite=%d tex=%dx%d map=%dx%d mipmap_larger=%d frames=%zu",
             name.c_str(),
             (int)header.isSprite,
             header.width,
             header.height,
             header.mapWidth,
             header.mapHeight,
             (int)header.mipmap_larger,
             header.spriteAnim.numFrames());
    // Cache the successfully-parsed header so subsequent ParseHeader calls for
    // the same name on this instance skip the file open + parse.
    m_headerCache[name] = header;
    return header;
}

void wallpaper::PrefetchTextures(WPTexImageParser& parser, std::span<const std::string> names,
                                 unsigned worker_count) {
    if (names.empty()) return;
    worker_count = std::max(1u, std::min(worker_count, static_cast<unsigned>(names.size())));

    std::atomic<usize> next { 0 };
    auto               claim_and_parse = [&]() {
        for (;;) {
            usize i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= names.size()) break;
            // Parse() throws on hostile .tex content (resizes and .at() lookups
            // sized from untrusted header counts).  Escaping this lambda is
            // std::terminate -- directly on a worker thread, and via the still
            // joinable workers when it happens on the calling thread's own
            // share -- which takes plasmashell down over one bad file.  Isolate
            // each texture and keep decoding the rest of the batch; the failed
            // name stays out of the cache because Parse's error path returns
            // before the registry write.  Same catch idiom as Looper::loop().
            try {
                parser.Parse(names[i]);
            } catch (const std::exception& e) {
                LOG_ERROR("prefetch of texture '%s' failed: %s", names[i].c_str(), e.what());
            } catch (...) {
                LOG_ERROR("prefetch of texture '%s' failed (non-std exception)", names[i].c_str());
            }
        }
    };

    // worker_count - 1 helper threads plus this thread's own share -- the
    // calling thread (the render thread, in production) does real work
    // too instead of just waiting on the pool.
    std::vector<std::thread> workers;
    workers.reserve(worker_count - 1);
    for (unsigned w = 1; w < worker_count; w++) workers.emplace_back(claim_and_parse);
    claim_and_parse();
    for (auto& t : workers) t.join();
}
