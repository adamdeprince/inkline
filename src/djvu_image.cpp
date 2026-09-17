#include "rmt/djvu_image.hpp"
#include <ByteStream.h>
#include <GBitmap.h>
#include <GException.h>
#include <IFFByteStream.h>
#include <IW44Image.h>
#include <JB2Image.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace rmt {
namespace {
using namespace DJVU;
constexpr int header_size = 16;
constexpr std::array<unsigned char, 4> magic{{'I', 'K', 'D', 'J'}};

void append_u32(QByteArray &out, uint32_t value) {
    for (int shift = 0; shift != 32; shift += 8) out.append(char((value >> shift) & 0xff));
}
uint32_t read_u32(QByteArrayView value, int offset) {
    uint32_t result = 0;
    for (int i = 0; i != 4; ++i) result |= uint32_t(static_cast<unsigned char>(value[offset + i])) << (8 * i);
    return result;
}
QByteArray stream_bytes(const GP<ByteStream> &stream) {
    const long length = stream->size();
    if (length < 0 || uint64_t(length) > uint64_t(std::numeric_limits<int>::max()))
        throw std::runtime_error("DjVu output is too large");
    QByteArray result(int(length), Qt::Uninitialized);
    stream->seek(0);
    if (length && stream->readall(result.data(), size_t(length)) != size_t(length))
        throw std::runtime_error("Cannot read DjVu memory stream");
    return result;
}
QByteArray make_header(DjvuCodec codec, unsigned mask, int width, int height) {
    QByteArray result;
    result.reserve(header_size);
    result.append(reinterpret_cast<const char *>(magic.data()), int(magic.size()));
    result.append(char(1));
    result.append(char(codec));
    result.append(char(mask));
    result.append(char(0));
    append_u32(result, uint32_t(width));
    append_u32(result, uint32_t(height));
    return result;
}
unsigned palette_mask(const QImage &image) {
    unsigned mask = 0;
    for (int y = 0; y < image.height(); ++y) {
        const auto *row = image.constScanLine(y);
        for (int x = 0; x < image.width(); ++x)
            mask |= 1u << unsigned(std::clamp((int(row[x]) * 7 + 127) / 255, 0, 7));
    }
    return mask;
}
int nearest_level(int gray, unsigned mask) {
    int best = 0, distance = std::numeric_limits<int>::max();
    for (int level = 0; level != 8; ++level) if (mask & (1u << unsigned(level))) {
        const int value = (level * 255 + 3) / 7;
        const int candidate = std::abs(gray - value);
        if (candidate < distance) { best = value; distance = candidate; }
    }
    return best;
}
QByteArray encode_jb2_plane(const QImage &image, int bit, bool palette_pair) {
    GP<JB2Image> jb2 = JB2Image::create();
    jb2->set_dimension(image.width(), image.height());
    bool any = false;
    GP<GBitmap> bitmap = GBitmap::create(image.height(), image.width());
    bitmap->set_grays(2);
    int first_level = -1;
    if (palette_pair) {
        const unsigned mask = palette_mask(image);
        for (int i = 0; i != 8; ++i) if (mask & (1u << unsigned(i))) { first_level = i; break; }
    }
    for (int y = 0; y < image.height(); ++y) {
        const auto *source = image.constScanLine(y);
        auto *target = (*bitmap)[image.height() - y - 1];
        for (int x = 0; x < image.width(); ++x) {
            const int level = (int(source[x]) * 7 + 127) / 255;
            target[x] = palette_pair ? level == first_level : (level >> bit) & 1;
            any = any || target[x];
        }
    }
    if (any) {
        JB2Shape shape;
        shape.parent = -1;
        shape.bits = bitmap;
        shape.userdata = 0;
        JB2Blit blit{};
        blit.shapeno = unsigned(jb2->add_shape(shape));
        blit.left = 0;
        blit.bottom = 0;
        jb2->add_blit(blit);
    }
    GP<ByteStream> stream = ByteStream::create();
    jb2->encode(stream);
    return stream_bytes(stream);
}
QByteArray encode_jb2_planes(const QImage &image) {
    std::array<QByteArray, 3> planes;
    QByteArray result;
    for (int bit = 0; bit != 3; ++bit) planes[size_t(bit)] = encode_jb2_plane(image, bit, false);
    for (const auto &plane : planes) append_u32(result, uint32_t(plane.size()));
    for (const auto &plane : planes) result += plane;
    return result;
}
QByteArray encode_iw44(const QImage &image) {
    GP<GBitmap> bitmap = GBitmap::create(image.height(), image.width());
    bitmap->set_grays(8);
    for (int y = 0; y < image.height(); ++y) {
        const auto *source = image.constScanLine(y);
        auto *target = (*bitmap)[image.height() - y - 1];
        for (int x = 0; x < image.width(); ++x)
            target[x] = static_cast<unsigned char>(7 - (int(source[x]) * 7 + 127) / 255);
    }
    GP<IW44Image> iw = IW44Image::create_encode(*bitmap);
    GP<ByteStream> stream = ByteStream::create();
    GP<IFFByteStream> iff = IFFByteStream::create(stream);
    IWEncoderParms parameters;
    parameters.decibels = 50.0f;
    iw->encode_iff(*iff, 1, &parameters);
    return stream_bytes(stream);
}
void validate(QByteArrayView encoded, DjvuCodec &codec, unsigned &mask, int &width, int &height) {
    if (encoded.size() < header_size ||
        std::memcmp(encoded.data(), magic.data(), magic.size()) != 0 ||
        static_cast<unsigned char>(encoded[4]) != 1)
        throw std::runtime_error("Invalid Inkline DjVu image");
    codec = DjvuCodec(static_cast<unsigned char>(encoded[5]));
    mask = static_cast<unsigned char>(encoded[6]);
    width = int(read_u32(encoded, 8));
    height = int(read_u32(encoded, 12));
    if ((codec != DjvuCodec::Jb2 && codec != DjvuCodec::Iw44 && codec != DjvuCodec::Jb2Planes) || !mask ||
        width <= 0 || height <= 0 || width > 10000 || height > 10000 ||
        uint64_t(width) * uint64_t(height) > 100000000)
        throw std::runtime_error("Invalid Inkline DjVu image metadata");
}
}

QImage quantize_epaper(const QImage &source) {
    if (source.isNull() || source.width() <= 0 || source.height() <= 0)
        throw std::invalid_argument("Cannot encode an empty image");
    QImage result(source.size(), QImage::Format_Grayscale8);
    if (result.isNull()) throw std::bad_alloc();
    for (int y = 0; y < source.height(); ++y) {
        auto *target = result.scanLine(y);
        for (int x = 0; x < source.width(); ++x) {
            const QRgb pixel = source.pixel(x, y);
            const int alpha = qAlpha(pixel);
            const int on_paper = (qGray(pixel) * alpha + 255 * (255 - alpha) + 127) / 255;
            const int level = (on_paper * 7 + 127) / 255;
            target[x] = static_cast<unsigned char>((level * 255 + 3) / 7);
        }
    }
    return result;
}

DjvuImage encode_djvu(const QImage &source) {
    try {
        const QImage image = quantize_epaper(source);
        const unsigned mask = palette_mask(image);
        const int levels = __builtin_popcount(mask);
        DjvuCodec codec = levels <= 2 ? DjvuCodec::Jb2 : DjvuCodec::Jb2Planes;
        QByteArray payload = codec == DjvuCodec::Jb2
            ? encode_jb2_plane(image, 0, true)
            : encode_jb2_planes(image);
        // Over 0.5 bit/pixel for one plane or 1.5 bits/pixel for three is a
        // poor terminal-image result. Only then pay for an IW44 trial.
        const uint64_t threshold = uint64_t(image.width()) * image.height() * (codec == DjvuCodec::Jb2 ? 1 : 3);
        if (uint64_t(payload.size()) * 16 > threshold) {
            payload = encode_iw44(image);
            codec = DjvuCodec::Iw44;
        }
        QByteArray data = make_header(codec, mask, image.width(), image.height());
        data += payload;
        return {std::move(data), codec, image.width(), image.height()};
    } catch (const GException &) {
        throw std::runtime_error("DjVuLibre could not encode the image");
    }
}

QImage decode_djvu(QByteArrayView encoded) {
    try {
        DjvuCodec codec{}; unsigned mask = 0; int width = 0, height = 0;
        validate(encoded, codec, mask, width, height);
        const auto payload = encoded.sliced(header_size);
        GP<ByteStream> stream = ByteStream::create_static(payload.data(), size_t(payload.size()));
        GP<GBitmap> bitmap;
        if (codec == DjvuCodec::Jb2) {
            GP<JB2Image> jb2 = JB2Image::create();
            jb2->decode(stream);
            if (jb2->get_width() != width || jb2->get_height() != height)
                throw std::runtime_error("DjVu dimensions changed");
            bitmap = jb2->get_bitmap();
        } else if (codec == DjvuCodec::Iw44) {
            GP<IFFByteStream> iff = IFFByteStream::create(stream);
            GP<IW44Image> iw = IW44Image::create_decode(IW44Image::GRAY);
            iw->decode_iff(*iff);
            if (iw->get_width() != width || iw->get_height() != height)
                throw std::runtime_error("DjVu dimensions changed");
            bitmap = iw->get_bitmap();
        }
        QImage result(width, height, QImage::Format_Grayscale8);
        if (result.isNull()) throw std::bad_alloc();
        if (codec == DjvuCodec::Jb2Planes) {
            if (payload.size() < 12) throw std::runtime_error("Invalid JB2 plane table");
            size_t offset = 12;
            result.fill(0);
            for (int bit = 0; bit != 3; ++bit) {
                const uint32_t length = read_u32(payload, 4 * bit);
                if (length > size_t(payload.size()) - offset) throw std::runtime_error("Invalid JB2 plane length");
                GP<ByteStream> plane_stream = ByteStream::create_static(payload.data() + offset, length);
                GP<JB2Image> plane = JB2Image::create(); plane->decode(plane_stream);
                if (plane->get_width() != width || plane->get_height() != height) throw std::runtime_error("JB2 plane dimensions changed");
                const GP<GBitmap> bits = plane->get_bitmap();
                for (int y = 0; y < height; ++y) {
                    const auto *source = (*bits)[height - y - 1]; auto *target = result.scanLine(y);
                    for (int x = 0; x < width; ++x) if (source[x]) target[x] |= uchar(1 << bit);
                }
                offset += length;
            }
            for (int y = 0; y < height; ++y) {
                auto *target = result.scanLine(y);
                for (int x = 0; x < width; ++x) target[x] = uchar((int(target[x]) * 255 + 3) / 7);
            }
            return result;
        }
        if (!bitmap || int(bitmap->columns()) != width || int(bitmap->rows()) != height)
            throw std::runtime_error("DjVu bitmap dimensions are invalid for codec " +
                std::to_string(int(codec)) + ": expected " + std::to_string(width) + "x" +
                std::to_string(height) + ", got " +
                (bitmap ? std::to_string(bitmap->columns()) + "x" + std::to_string(bitmap->rows()) : "no bitmap"));
        const int grays = std::max(2, bitmap->get_grays());
        for (int y = 0; y < height; ++y) {
            const auto *source = (*bitmap)[height - y - 1];
            auto *target = result.scanLine(y);
            for (int x = 0; x < width; ++x) {
                const int gray = 255 - (int(source[x]) * 255 + (grays - 2) / 2) / (grays - 1);
                target[x] = static_cast<unsigned char>(nearest_level(gray, mask));
            }
        }
        return result;
    } catch (const GException &) {
        throw std::runtime_error("DjVuLibre could not decode the image");
    }
}

DjvuCodec djvu_codec(QByteArrayView encoded) {
    DjvuCodec codec{}; unsigned mask = 0; int width = 0, height = 0;
    try { validate(encoded, codec, mask, width, height); }
    catch (...) { return DjvuCodec::Invalid; }
    return codec;
}
}
