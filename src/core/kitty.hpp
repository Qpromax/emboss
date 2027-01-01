#pragma once

#include "core/terminal.hpp"
#include "emboss/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace emboss {

// Draws frames as a grid of kitty graphics images, one image per tile. A tile's
// image id is stable for the lifetime of a geometry, so updates replace only
// the pixels of tiles that actually changed. Frames are never sent whole except
// for the first frame after a geometry change.
class KittyPresenter {
public:
    KittyPresenter(Terminal& terminal, bool useShm);
    ~KittyPresenter();
    KittyPresenter(const KittyPresenter&) = delete;
    KittyPresenter& operator=(const KittyPresenter&) = delete;

    void reset(const Geometry& geometry);
    void render(const Frame& frame);
    void shutdown();

private:
    struct Tile {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        uint32_t id = 0;
        int row = 0;  // 1-based cell position
        int col = 0;
        bool needsSend = false;  // a previous encode/send failed; retry next frame
        std::vector<uint8_t> pixels;
    };

    // Each sender appends its escape sequence to out; nothing is written until the
    // whole frame has been assembled (one write syscall per frame).
    bool send_shm(const Tile& tile, const uint8_t* pixels, std::string& out);
    bool send_inline(const Tile& tile, const uint8_t* pixels, std::string& out);
    bool send_tile(const Tile& tile, const uint8_t* pixels, std::string& out);

    Terminal& term_;
    bool useShm_ = false;
    Geometry geom_{};
    bool haveGeometry_ = false;
    bool firstFrame_ = true;
    int tilesX_ = 0;
    int tilesY_ = 0;
    std::vector<Tile> tiles_;
    std::vector<size_t> changed_;
    std::string output_;
    std::vector<uint8_t> compressed_;
    uint64_t shmCounter_ = 0;
    uint64_t framesDrawn_ = 0;
    int pid_ = 0;
};

}  // namespace emboss
