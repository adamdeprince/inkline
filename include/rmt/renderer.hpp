#ifndef RMT_RENDERER_HPP
#define RMT_RENDERER_HPP
#include "rmt/core.h"
#include "rmt/image_arena.hpp"
#include "rmt/sixel.hpp"
#include <QFont>
#include <QImage>
#include <QPainter>
#include <deque>
#include <array>
#include <string_view>
#include <unordered_map>

namespace rmt {
// All terminal access and drawing occur on the GUI thread. Images are RAM only.
class Renderer {
public:
    explicit Renderer(RmtCore &core, int font_pixels = 26);
    ~Renderer();
    Renderer(const Renderer &) = delete;
    Renderer &operator=(const Renderer &) = delete;
    void resize(int width, int height);
    void set_font_size(int pixels);
    void set_text_darkness(int value);
    void set_minimum_contrast(int value);
    QRect render();
    const QImage &image() const { return surface_; }
    QImage frame();
    void sixel(sixel::Bitmap &&bitmap);
    void clear_sixel();
    // Observe complete CSI/RIS before the stream sends it to the terminal.
    void control(std::string_view sequence);
    void reclaim(bool memory_pressure);
    void hibernate();
    void resume();
    int cell_width() const { return cw_; }
    int cell_height() const { return ch_; }
    uint16_t cols() const { return cols_; }
    uint16_t rows() const { return rows_; }
    size_t sixel_bytes() const { return sixel_bytes_; }
private:
    struct Overlay {
        ImageArena::Handle image;
        size_t bytes = 0;
        int width = 0, height = 0;
        GhosttyTrackedGridRef anchor = nullptr;
        GhosttyTerminalScreen screen{};
    };
    struct KittyImage { uint64_t generation = 0; ImageArena::Handle image; };
    RmtCore &core_;
    GhosttyTerminal terminal_;
    GhosttyRenderState render_ = nullptr;
    GhosttyRenderStateRowIterator row_ = nullptr;
    GhosttyRenderStateRowCells cells_ = nullptr;
    GhosttyKittyGraphicsPlacementIterator placements_ = nullptr;
    QFont font_;
    int darkness_ = 50;
    int minimum_contrast_ = 35;
    std::array<uchar, 256> coverage_{};
    int cw_, ch_, ascent_;
    uint16_t cols_ = 80, rows_ = 24;
    QImage surface_;
    ImageArena::Handle sleeping_surface_;
    uint64_t kitty_generation_ = 0;
    std::unordered_map<uint32_t, KittyImage> kitty_images_;
    std::deque<Overlay> sixels_;
    size_t sixel_bytes_ = 0;
    void cells(QPainter &p, const GhosttyRenderStateColors &colors, bool backgrounds);
    void invalidate();
    QColor text_color(GhosttyColorRgb foreground, GhosttyColorRgb background) const;
    void kitty(QPainter &p, GhosttyKittyPlacementLayer layer);
    QImage kitty_image(GhosttyKittyGraphics graphics, GhosttyKittyGraphicsImage image, uint32_t id);
    void reap_kitty(GhosttyKittyGraphics graphics);
    void drop_sixel(std::deque<Overlay>::iterator it);
    bool visible(const Overlay &overlay) const;
};
}
#endif
