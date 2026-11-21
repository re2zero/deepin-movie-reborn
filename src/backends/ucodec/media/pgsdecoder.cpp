// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pgsdecoder.h"

#include <QtGlobal>

namespace dmr {
namespace media {

namespace {

const int kPaletteSegment = 0x14;
const int kObjectSegment = 0x15;
const int kPresentationSegment = 0x16;
const int kWindowSegment = 0x17;
const int kDisplaySegment = 0x80;

const int kMaxCanvasSize = 4096;
const int kMaxCompositionObjects = 64;

inline int readBe16(const QByteArray &data, int pos)
{
    return (quint8(data.at(pos)) << 8) | quint8(data.at(pos + 1));
}

inline quint32 readBe32(const QByteArray &data, int pos)
{
    return (quint32(quint8(data.at(pos))) << 24) |
           (quint32(quint8(data.at(pos + 1))) << 16) |
           (quint32(quint8(data.at(pos + 2))) << 8) |
           quint32(quint8(data.at(pos + 3)));
}

inline bool isSegmentType(int type)
{
    return type == kPaletteSegment || type == kObjectSegment ||
           type == kPresentationSegment || type == kWindowSegment ||
           type == kDisplaySegment;
}

inline int clamp8(double value)
{
    return value < 0.0 ? 0 : (value > 255.0 ? 255 : int(value + 0.5));
}

void blendPixel(QRgb *dst, QRgb src)
{
    const int sa = qAlpha(src);
    if (sa == 0)
        return;
    if (sa == 255) {
        *dst = src;
        return;
    }
    const int da = qAlpha(*dst);
    if (da == 0) {
        *dst = src;
        return;
    }
    const int outA = sa + da * (255 - sa) / 255;
    if (outA <= 0) {
        *dst = 0;
        return;
    }
    const int sr = qRed(src), sg = qGreen(src), sb = qBlue(src);
    const int dr = qRed(*dst), dg = qGreen(*dst), db = qBlue(*dst);
    const int r = (sr * sa + dr * da * (255 - sa) / 255) / outA;
    const int g = (sg * sa + dg * da * (255 - sa) / 255) / outA;
    const int b = (sb * sa + db * da * (255 - sa) / 255) / outA;
    *dst = qRgba(r, g, b, outA);
}

} // namespace

void PgsDecoder::reset()
{
    m_buffer.clear();
    m_format = UnknownFormat;
    m_palettes.clear();
    m_objects.clear();
    m_composition = Composition();
    m_feedPtsUs = 0;
    m_pendingPtsUs = 0;
    m_pending = false;
}

QVector<BitmapSubtitleFrame> PgsDecoder::feed(const QByteArray &data, qint64 packetPtsUs)
{
    QVector<BitmapSubtitleFrame> frames;
    if (data.isEmpty())
        return frames;
    m_feedPtsUs = packetPtsUs;
    m_buffer.append(data);
    parseBuffered(&frames);
    return frames;
}

void PgsDecoder::parseBuffered(QVector<BitmapSubtitleFrame> *frames)
{
    while (!m_buffer.isEmpty()) {
        if (m_buffer.size() > 8 * 1024 * 1024) {
            // A corrupt length must not make the buffer grow without bound.
            m_buffer.remove(0, 1);
            continue;
        }
        if (m_format == UnknownFormat) {
            if (m_buffer.size() >= 2 &&
                m_buffer.at(0) == 'P' && m_buffer.at(1) == 'G') {
                m_format = SupFormat;
            } else if (m_buffer.size() >= 3) {
                m_format = SegmentFormat;
            } else {
                return;
            }
        }

        int type = 0;
        int length = 0;
        int header = 0;
        qint64 segmentPtsUs = -1;
        if (m_format == SupFormat) {
            if (m_buffer.size() < 13) {
                // Seek may land mid-segment; drop until the next "PG" magic.
                if (m_buffer.size() >= 2 &&
                    !(m_buffer.at(0) == 'P' && m_buffer.at(1) == 'G')) {
                    m_buffer.remove(0, 1);
                    continue;
                }
                return;
            }
            if (m_buffer.at(0) != 'P' || m_buffer.at(1) != 'G') {
                m_buffer.remove(0, 1);
                continue;
            }
            type = quint8(m_buffer.at(10));
            length = readBe16(m_buffer, 11);
            header = 13;
            // The ".sup"/M2TS header carries the display set PTS in 90 kHz
            // units; it is authoritative for standalone .sup playback.
            const quint32 pts90k = readBe32(m_buffer, 2);
            if (pts90k != 0xffffffffu)
                segmentPtsUs = qint64(pts90k) * 100 / 9;
        } else {
            if (m_buffer.size() < 3)
                return;
            type = quint8(m_buffer.at(0));
            if (!isSegmentType(type)) {
                m_buffer.remove(0, 1);
                continue;
            }
            length = readBe16(m_buffer, 1);
            header = 3;
        }

        if (m_buffer.size() < header + length)
            return;
        const QByteArray payload = m_buffer.mid(header, length);
        m_buffer.remove(0, header + length);
        handleSegment(type, payload, segmentPtsUs, frames);
    }
}

void PgsDecoder::handleSegment(int type, const QByteArray &payload,
                               qint64 segmentPtsUs,
                               QVector<BitmapSubtitleFrame> *frames)
{
    switch (type) {
    case kPaletteSegment:
        parsePalette(payload);
        break;
    case kObjectSegment:
        parseObject(payload);
        break;
    case kPresentationSegment:
        parseComposition(payload, segmentPtsUs);
        break;
    case kWindowSegment:
        // Window rectangles are only a rendering optimisation; composition
        // coordinates are already absolute canvas coordinates.
        break;
    case kDisplaySegment:
        endDisplaySet(frames);
        break;
    default:
        break;
    }
}

void PgsDecoder::parsePalette(const QByteArray &payload)
{
    if (payload.size() < 2)
        return;
    const int id = quint8(payload.at(0));
    QMap<int, QRgb> palette;
    const int height = m_composition.height;
    for (int pos = 2; pos + 5 <= payload.size(); pos += 5) {
        const int index = quint8(payload.at(pos));
        const int y = quint8(payload.at(pos + 1));
        const int cr = quint8(payload.at(pos + 2));
        const int cb = quint8(payload.at(pos + 3));
        const int alpha = quint8(payload.at(pos + 4));
        palette.insert(index, paletteColor(y, cr, cb, alpha, height));
    }
    m_palettes.insert(id, palette);
}

void PgsDecoder::parseObject(const QByteArray &payload)
{
    if (payload.size() < 4)
        return;
    const int id = readBe16(payload, 0);
    const int sequence = quint8(payload.at(3));

    if (sequence & 0x80) {
        // Start of an object: 3-byte data length, then padded width/height
        // followed by the RLE stream.
        if (payload.size() < 11)
            return;
        const int bodyPos = 7;
        const int width = readBe16(payload, bodyPos);
        const int height = readBe16(payload, bodyPos + 2);
        const int canvasWidth = m_composition.width;
        const int canvasHeight = m_composition.height;
        if (width <= 0 || height <= 0 ||
            (canvasWidth > 0 && width > canvasWidth) ||
            (canvasHeight > 0 && height > canvasHeight) ||
            width > kMaxCanvasSize || height > kMaxCanvasSize) {
            m_objects.remove(id);
            return;
        }
        Object object;
        object.width = width;
        object.height = height;
        object.rle = payload.mid(bodyPos + 4);
        object.complete = (sequence & 0x40) != 0;
        m_objects.insert(id, object);
    } else {
        auto it = m_objects.find(id);
        if (it == m_objects.end())
            return;
        it->rle.append(payload.mid(4));
        if (sequence & 0x40)
            it->complete = true;
    }
}

void PgsDecoder::parseComposition(const QByteArray &payload, qint64 segmentPtsUs)
{
    if (payload.size() < 11)
        return;
    const int width = readBe16(payload, 0);
    const int height = readBe16(payload, 2);
    if (width <= 0 || height <= 0 ||
        width > kMaxCanvasSize || height > kMaxCanvasSize) {
        return;
    }

    const int state = quint8(payload.at(7)) >> 6;
    const bool paletteUpdate = (quint8(payload.at(8)) & 0x80) != 0;
    const int paletteId = quint8(payload.at(9));
    const int count = quint8(payload.at(10));

    // Epoch boundaries invalidate palettes and objects from the previous
    // epoch. Acquisition points also carry fresh definitions.
    if (state != 0) {
        m_palettes.clear();
        m_objects.clear();
    }

    m_composition = Composition();
    m_composition.width = width;
    m_composition.height = height;
    m_composition.paletteId = paletteId;
    m_composition.paletteUpdate = paletteUpdate;
    m_composition.valid = true;
    m_pendingPtsUs = segmentPtsUs >= 0 ? segmentPtsUs : m_feedPtsUs;
    m_pending = true;

    int pos = 11;
    for (int i = 0; i < count && i < kMaxCompositionObjects; ++i) {
        if (pos + 8 > payload.size())
            break;
        CompositionObject object;
        object.id = readBe16(payload, pos);
        object.x = readBe16(payload, pos + 4);
        object.y = readBe16(payload, pos + 6);
        const int flags = quint8(payload.at(pos + 3));
        object.cropped = (flags & 0x80) != 0;
        pos += 8;
        if (object.cropped) {
            if (pos + 8 > payload.size())
                break;
            object.cropX = readBe16(payload, pos);
            object.cropY = readBe16(payload, pos + 2);
            object.cropW = readBe16(payload, pos + 4);
            object.cropH = readBe16(payload, pos + 6);
            pos += 8;
        }
        m_composition.objects.append(object);
    }
}

void PgsDecoder::endDisplaySet(QVector<BitmapSubtitleFrame> *frames)
{
    if (!m_pending)
        return;
    BitmapSubtitleFrame frame;
    frame.ptsUs = m_pendingPtsUs;
    frame.canvasWidth = m_composition.width;
    frame.canvasHeight = m_composition.height;
    if (!m_composition.objects.isEmpty())
        frame.image = renderComposition();
    frames->append(frame);
    m_pending = false;
}

QImage PgsDecoder::renderComposition() const
{
    const int width = m_composition.width;
    const int height = m_composition.height;
    if (width <= 0 || height <= 0 ||
        width > kMaxCanvasSize || height > kMaxCanvasSize) {
        return QImage();
    }

    QImage image(width, height, QImage::Format_ARGB32);
    image.fill(Qt::transparent);

    auto paletteIt = m_palettes.constFind(m_composition.paletteId);
    if (paletteIt == m_palettes.constEnd())
        return image;

    QRgb palette[256];
    bool hasColor[256];
    for (int i = 0; i < 256; ++i) {
        palette[i] = 0;
        hasColor[i] = false;
    }
    for (auto it = paletteIt->constBegin(); it != paletteIt->constEnd(); ++it) {
        if (it.key() >= 0 && it.key() < 256) {
            palette[it.key()] = it.value();
            hasColor[it.key()] = true;
        }
    }

    for (const CompositionObject &object : m_composition.objects) {
        auto it = m_objects.constFind(object.id);
        if (it == m_objects.constEnd() || !it->complete || it->rle.isEmpty())
            continue;
        const int objectWidth = it->width;
        const int objectHeight = it->height;
        if (objectWidth <= 0 || objectHeight <= 0)
            continue;

        const QByteArray indices =
                decodeRle(it->rle, objectWidth, objectHeight);
        if (indices.size() != objectWidth * objectHeight)
            continue;

        int srcX = 0;
        int srcY = 0;
        int srcW = objectWidth;
        int srcH = objectHeight;
        if (object.cropped) {
            srcX = qBound(0, object.cropX, objectWidth);
            srcY = qBound(0, object.cropY, objectHeight);
            srcW = qBound(0, object.cropW, objectWidth - srcX);
            srcH = qBound(0, object.cropH, objectHeight - srcY);
        }
        if (srcW <= 0 || srcH <= 0)
            continue;

        for (int row = 0; row < srcH; ++row) {
            const int dstY = object.y + row;
            if (dstY < 0 || dstY >= height)
                continue;
            QRgb *dst = reinterpret_cast<QRgb *>(image.scanLine(dstY));
            const uchar *src =
                    reinterpret_cast<const uchar *>(indices.constData()) +
                    (srcY + row) * objectWidth + srcX;
            for (int col = 0; col < srcW; ++col) {
                const int dstX = object.x + col;
                if (dstX < 0 || dstX >= width)
                    continue;
                const int index = src[col];
                if (!hasColor[index])
                    continue;
                blendPixel(&dst[dstX], palette[index]);
            }
        }
    }
    return image;
}

QRgb PgsDecoder::paletteColor(int y, int cr, int cb, int alpha, int height)
{
    // HDMV palettes are limited-range YCbCr. SD uses BT.601, HD BT.709.
    const double yy = (y - 16) * 255.0 / 219.0;
    const double cbv = (cb - 128) * 255.0 / 224.0;
    const double crv = (cr - 128) * 255.0 / 224.0;
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    if (height > 0 && height <= 576) {
        r = yy + 1.40200 * crv;
        g = yy - 0.34414 * cbv - 0.71414 * crv;
        b = yy + 1.77200 * cbv;
    } else {
        r = yy + 1.5747 * crv;
        g = yy - 0.1873 * cbv - 0.4682 * crv;
        b = yy + 1.8556 * cbv;
    }
    return qRgba(clamp8(r), clamp8(g), clamp8(b), qBound(0, alpha, 255));
}

QByteArray PgsDecoder::decodeRle(const QByteArray &rle, int width, int height)
{
    QByteArray bitmap(width * height, '\0');
    if (width <= 0 || height <= 0)
        return bitmap;

    int pixel = 0;
    int line = 0;
    int pos = 0;
    const int total = width * height;
    while (pos < rle.size() && line < height) {
        int color = quint8(rle.at(pos++));
        int run = 1;
        if (color == 0) {
            if (pos >= rle.size())
                break;
            const int flags = quint8(rle.at(pos++));
            run = flags & 0x3f;
            if (flags & 0x40) {
                if (pos >= rle.size())
                    break;
                run = (run << 8) + quint8(rle.at(pos++));
            }
            color = (flags & 0x80) && pos < rle.size()
                    ? quint8(rle.at(pos++)) : 0;
        }

        if (run > 0) {
            if (pixel + run <= total) {
                memset(bitmap.data() + pixel, color, run);
                pixel += run;
            }
        } else {
            ++line;
        }
    }
    return bitmap;
}

} // namespace media
} // namespace dmr
