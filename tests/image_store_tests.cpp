#include "rmt/djvu_image.hpp"
#include "rmt/image_arena.hpp"
#include <QGuiApplication>
#include <QImage>
#include <cstdlib>
#include <iostream>
#include <set>

#define CHECK(value) do { if (!(value)) { std::cerr << "FAIL line " << __LINE__ << ": " #value "\n"; return 1; } } while (0)

int main(int argc, char **argv) {
    QGuiApplication application(argc, argv);
    QImage text(800, 600, QImage::Format_Grayscale8);
    text.fill(255);
    for (int y = 30; y < 570; y += 30)
        for (int x = 20; x < 700; ++x) if ((x / 7 + y / 30) % 5) text.scanLine(y)[x] = 0;
    const auto jb2 = rmt::encode_djvu(text);
    CHECK(jb2.codec == rmt::DjvuCodec::Jb2);
    CHECK(rmt::decode_djvu(jb2.data) == text);
    CHECK(jb2.data.size() < text.sizeInBytes() / 16);

    QImage shaded_text(800, 600, QImage::Format_Grayscale8); shaded_text.fill(255);
    for (int level = 0; level != 8; ++level)
        for (int y = 20 + level * 35; y < 24 + level * 35; ++y)
            for (int x = 30; x < 730; ++x) shaded_text.scanLine(y)[x] = uchar((level * 255 + 3) / 7);
    const auto planes = rmt::encode_djvu(shaded_text);
    CHECK(planes.codec == rmt::DjvuCodec::Jb2Planes);
    CHECK(rmt::decode_djvu(planes.data) == shaded_text);

    QImage noisy_bilevel(256, 128, QImage::Format_Grayscale8);
    unsigned binary_random = 7;
    for (int y = 0; y < noisy_bilevel.height(); ++y)
        for (int x = 0; x < noisy_bilevel.width(); ++x) {
            binary_random = binary_random * 1664525u + 1013904223u;
            noisy_bilevel.scanLine(y)[x] = binary_random & 0x80000000u ? 255 : 0;
        }
    const auto noisy_fallback = rmt::encode_djvu(noisy_bilevel);
    CHECK(noisy_fallback.codec == rmt::DjvuCodec::Iw44);

    QImage gray(256, 128, QImage::Format_Grayscale8);
    unsigned random = 1;
    for (int y = 0; y < gray.height(); ++y)
        for (int x = 0; x < gray.width(); ++x) {
            random = random * 1664525u + 1013904223u;
            gray.scanLine(y)[x] = uchar(((random >> 29) & 7) * 255 / 7);
        }
    const auto iw44 = rmt::encode_djvu(gray);
    CHECK(iw44.codec == rmt::DjvuCodec::Iw44);
    const auto restored = rmt::decode_djvu(iw44.data);
    CHECK(restored.size() == gray.size());
    std::set<int> levels;
    for (int y = 0; y < restored.height(); ++y)
        for (int x = 0; x < restored.width(); ++x) levels.insert(restored.constScanLine(y)[x]);
    CHECK(levels.size() <= 8);

    rmt::ImageArena arena(size_t(jb2.data.size() + iw44.data.size() + 64));
    const auto first = arena.store(jb2);
    const auto second = arena.store(iw44);
    CHECK(first && second && arena.contains(first) && arena.contains(second));
    arena.erase(first);
    arena.repack();
    CHECK(arena.contains(second));
    CHECK(arena.load(second).size() == gray.size());
    const auto third = arena.store(jb2);
    CHECK(third && arena.contains(third));
    CHECK(arena.allocated_bytes() <= arena.limit_bytes());
    arena.set_limit_bytes(jb2.data.size());
    CHECK(arena.live_bytes() <= arena.limit_bytes());
    arena.set_limit_bytes(jb2.data.size() + iw44.data.size() + 64);
    const auto resized = arena.store(iw44);
    CHECK(resized && arena.contains(resized));
    std::cout << "DjVu image store: JB2, IW44, eight-level decode, eviction and repacking passed.\n";
}
