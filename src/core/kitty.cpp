#include "core/kitty.hpp"

#include "core/base64.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <zlib.h>

namespace emboss {
namespace {

constexpr int kTargetTileW = 128;
constexpr int kTargetTileH = 128;
constexpr size_t kInlineChunkRaw = 3072;  // 4096 base64 characters

}  // namespace

KittyPresenter::KittyPresenter(Terminal& terminal, bool useShm)
    : term_(terminal), useShm_(useShm), pid_(int(getpid())) {}

KittyPresenter::~KittyPresenter() = default;

void KittyPresenter::reset(const Geometry& geometry) {
    if (haveGeometry_) {
        // Remove old images and clear the alternate screen before rebuilding the grid.
        term_.write("\x1b_Ga=d,d=A,q=2\x1b\\\x1b[2J\x1b[H");
    }
    geom_ = geometry;
    haveGeometry_ = true;
    firstFrame_ = true;
    tiles_.clear();
    changed_.clear();
    tilesX_ = 0;
    tilesY_ = 0;
    if (geometry.cols <= 0 || geometry.rows <= 0 || geometry.cellW <= 0 ||
        geometry.cellH <= 0) {
        return;
    }

    const int tileCols = std::clamp((kTargetTileW + geometry.cellW / 2) / geometry.cellW,
                                    1, geometry.cols);
    const int tileRows = std::clamp((kTargetTileH + geometry.cellH / 2) / geometry.cellH,
                                    1, geometry.rows);
    tilesX_ = (geometry.cols + tileCols - 1) / tileCols;
    tilesY_ = (geometry.rows + tileRows - 1) / tileRows;
    tiles_.reserve(size_t(tilesX_ * tilesY_));
    for (int ty = 0; ty < tilesY_; ++ty) {
        for (int tx = 0; tx < tilesX_; ++tx) {
            Tile tile;
            const int col = tx * tileCols;
            const int row = ty * tileRows;
            const int cellsW = std::min(tileCols, geometry.cols - col);
            const int cellsH = std::min(tileRows, geometry.rows - row);
            tile.x = col * geometry.cellW;
            tile.y = row * geometry.cellH;
            tile.w = cellsW * geometry.cellW;
            tile.h = cellsH * geometry.cellH;
            tile.id = uint32_t(1 + ty * tilesX_ + tx);
            tile.row = row + 1;
            tile.col = col + 1;
            tile.pixels.assign(size_t(tile.w * tile.h * 4), 0);
            tiles_.push_back(std::move(tile));
        }
    }
    log_line("presenter grid %dx%d tiles (%zu images), cell=%dx%d px", tilesX_, tilesY_,
             tiles_.size(), geometry.cellW, geometry.cellH);
}

void KittyPresenter::render(const Frame& frame) {
    if (!haveGeometry_ || tiles_.empty()) return;
    if (!frame.rgba || frame.width != geom_.pxW || frame.height != geom_.pxH) return;
    const std::vector<uint8_t>& pixels = *frame.rgba;
    const size_t frameRowBytes = size_t(frame.width) * 4;
    if (pixels.size() < frameRowBytes * size_t(frame.height)) return;

    changed_.clear();
    for (size_t i = 0; i < tiles_.size(); ++i) {
        Tile& tile = tiles_[i];
        bool candidate = firstFrame_ || tile.needsSend || frame.damage.empty();
        if (!candidate) {
            for (const Rect& d : frame.damage) {
                if (d.w <= 0 || d.h <= 0) continue;
                if (d.x < tile.x + tile.w && d.x + d.w > tile.x && d.y < tile.y + tile.h &&
                    d.y + d.h > tile.y) {
                    candidate = true;
                    break;
                }
            }
        }
        if (!candidate) continue;

        bool different = firstFrame_ || tile.needsSend;
        if (!different) {
            for (int row = 0; row < tile.h && !different; ++row) {
                const uint8_t* src =
                    pixels.data() + size_t(tile.y + row) * frameRowBytes + size_t(tile.x) * 4;
                const uint8_t* prev = tile.pixels.data() + size_t(row) * size_t(tile.w) * 4;
                if (std::memcmp(src, prev, size_t(tile.w) * 4) != 0) different = true;
            }
        }
        if (different) changed_.push_back(i);
    }

    if (changed_.empty()) {
        firstFrame_ = false;
        return;
    }

    // Assemble the whole frame update, then emit it with one write. This avoids a
    // write syscall per tile and makes the synchronized-output block contiguous.
    output_.clear();
    const size_t estimate = changed_.size() * 256 + 16;
    if (output_.capacity() < estimate) output_.reserve(estimate);
    output_.append("\x1b[?2026h");
    for (size_t index : changed_) {
        Tile& tile = tiles_[index];
        // Copy into the tile's tightly packed cache first. The frame itself is wider
        // than a tile, so the send path must not use tile width as its source stride;
        // doing that shifts every row after the first and produces horizontal bands.
        const size_t rowBytes = size_t(tile.w) * 4;
        for (int row = 0; row < tile.h; ++row) {
            std::memcpy(tile.pixels.data() + size_t(row) * rowBytes,
                        pixels.data() + size_t(tile.y + row) * frameRowBytes +
                            size_t(tile.x) * 4,
                        rowBytes);
        }
        // The cache already matches the current frame. If encoding/upload fails,
        // remember that this tile still has to be sent even if its pixels do not
        // change again.
        tile.needsSend = !send_tile(tile, tile.pixels.data(), output_);
    }
    output_.append("\x1b[?2026l");
    term_.write(output_);
    ++framesDrawn_;
    if (framesDrawn_ <= 3 || framesDrawn_ % 300 == 0) {
        log_line("presenter draw #%llu sent=%zu/%zu tiles(%s)", framesDrawn_, changed_.size(),
                 tiles_.size(), useShm_ ? "shm" : "inline");
    }
    firstFrame_ = false;
}

bool KittyPresenter::send_tile(const Tile& tile, const uint8_t* pixels, std::string& out) {
    if (useShm_ && send_shm(tile, pixels, out)) return true;
    return send_inline(tile, pixels, out);
}

bool KittyPresenter::send_shm(const Tile& tile, const uint8_t* pixels, std::string& out) {
    const size_t size = size_t(tile.w) * size_t(tile.h) * 4;
    char name[64];
    const int nameLength = std::snprintf(name, sizeof(name), "/emboss_%d_%llu", pid_,
                                         static_cast<unsigned long long>(++shmCounter_));
    if (nameLength <= 0 || size_t(nameLength) >= sizeof(name)) return false;
    const int fd = ::shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return false;
    if (::ftruncate(fd, off_t(size)) != 0) {
        ::close(fd);
        ::shm_unlink(name);
        return false;
    }
    void* map = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED) {
        ::shm_unlink(name);
        return false;
    }
    const size_t rowBytes = size_t(tile.w) * 4;
    for (int row = 0; row < tile.h; ++row) {
        std::memcpy(static_cast<uint8_t*>(map) + size_t(row) * rowBytes,
                    pixels + size_t(row) * rowBytes, rowBytes);
    }
    ::munmap(map, size);
    // Ownership of the shm object passes to the terminal, which unlinks it after reading.

    char header[256];
    const int headerLength = std::snprintf(
        header, sizeof(header),
        "\x1b[%d;%dH\x1b_Ga=T,f=32,s=%d,v=%d,i=%u,p=1,z=0,q=2,C=1,t=s,S=%zu;", tile.row,
        tile.col, tile.w, tile.h, tile.id, size);
    if (headerLength <= 0 || size_t(headerLength) >= sizeof(header)) return false;
    out.append(header, size_t(headerLength));
    base64_encode_append(out, reinterpret_cast<const uint8_t*>(name), size_t(nameLength));
    out.append("\x1b\\");
    return true;
}

bool KittyPresenter::send_inline(const Tile& tile, const uint8_t* pixels, std::string& out) {
    const size_t size = size_t(tile.w) * size_t(tile.h) * 4;
    const uLongf bound = compressBound(uLong(size));
    if (compressed_.size() < size_t(bound)) compressed_.resize(size_t(bound));
    uLongf compressedSize = bound;
    if (compress2(compressed_.data(), &compressedSize, pixels, uLong(size), Z_BEST_SPEED) !=
        Z_OK) {
        return false;
    }

    size_t offset = 0;
    bool first = true;
    char header[256];
    while (offset < compressedSize) {
        const size_t chunk = std::min(kInlineChunkRaw, size_t(compressedSize) - offset);
        const bool more = offset + chunk < size_t(compressedSize);
        int headerLength;
        if (first) {
            headerLength = std::snprintf(
                header, sizeof(header),
                "\x1b[%d;%dH\x1b_Ga=T,f=32,s=%d,v=%d,i=%u,p=1,z=0,q=2,C=1,o=z,m=%d;",
                tile.row, tile.col, tile.w, tile.h, tile.id, more ? 1 : 0);
            first = false;
        } else {
            headerLength = std::snprintf(header, sizeof(header), "\x1b_Gm=%d;", more ? 1 : 0);
        }
        if (headerLength <= 0 || size_t(headerLength) >= sizeof(header)) return false;
        out.append(header, size_t(headerLength));
        base64_encode_append(out, compressed_.data() + offset, chunk);
        out.append("\x1b\\");
        offset += chunk;
    }
    return true;
}

void KittyPresenter::shutdown() {
    if (haveGeometry_) {
        term_.write("\x1b_Ga=d,d=A,q=2\x1b\\");
    }
    tiles_.clear();
    haveGeometry_ = false;
    firstFrame_ = true;
}

}  // namespace emboss
