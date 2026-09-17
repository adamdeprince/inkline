#ifndef RMT_DJVU_IMAGE_HPP
#define RMT_DJVU_IMAGE_HPP
#include <QByteArray>
#include <QByteArrayView>
#include <QImage>

namespace rmt {
enum class DjvuCodec : unsigned char { Invalid = 0, Jb2 = 1, Iw44 = 2, Jb2Planes = 3 };

struct DjvuImage {
    QByteArray data;
    DjvuCodec codec = DjvuCodec::Invalid;
    int width = 0;
    int height = 0;
};

// Quantizes after compositing alpha over paper white. The result is always a
// tightly packed Grayscale8 image containing at most the eight e-paper levels.
QImage quantize_epaper(const QImage &source);

// Encodes entirely in memory. Bilevel input uses one lossless JB2 plane;
// three-to-eight-level input first tries three lossless JB2 bitplanes. A poor
// bitplane result switches to IW44.
DjvuImage encode_djvu(const QImage &source);
QImage decode_djvu(QByteArrayView encoded);
DjvuCodec djvu_codec(QByteArrayView encoded);
}
#endif
