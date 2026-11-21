// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dvbsubdecoder.h"

#include <QtGlobal>

#include <cstring>

namespace dmr {
namespace media {

namespace {

const int kPageSegment = 0x10;
const int kRegionSegment = 0x11;
const int kClutSegment = 0x12;
const int kObjectSegment = 0x13;
const int kDisplayDefinitionSegment = 0x14;
const int kEndSegment = 0x80;

const int kSegmentHeaderSize = 6;
const int kMaxCanvasSize = 4096;
const int kMaxBufferSize = 8 * 1024 * 1024;
const int kMaxRegionPixels = 4096 * 4096;

inline int clamp8(double value)
{
    return value < 0.0 ? 0 : (value > 255.0 ? 255 : int(value + 0.5));
}

inline bool isKnownSegmentType(int type)
{
    return type == kPageSegment || type == kRegionSegment ||
           type == kClutSegment || type == kObjectSegment ||
           type == kDisplayDefinitionSegment || type == kEndSegment;
}

// MSB-first bit reader. Reads past the end as zero, matching the padding
// behaviour of DVB pixel strings.
class BitReader
{
public:
    BitReader(const uchar *data, int size)
        : m_data(data), m_bits(size * 8)
    {
    }

    int read(int count)
    {
        int value = 0;
        for (int i = 0; i < count; ++i) {
            value <<= 1;
            if (m_pos < m_bits)
                value |= (m_data[m_pos >> 3] >> (7 - (m_pos & 7))) & 1;
            ++m_pos;
        }
        return value;
    }

    int bitsLeft() const { return m_bits - m_pos; }
    int bytesConsumed() const { return (m_pos + 7) >> 3; }

private:
    const uchar *m_data = nullptr;
    int m_bits = 0;
    int m_pos = 0;
};

inline int map2BitValue(int depth, int code, const quint8 map2to4[4],
                        const quint8 map2to8[4])
{
    if (depth == 2)
        return code & 3;
    if (depth == 4)
        return map2to4[code & 3];
    if (depth == 8)
        return map2to8[code & 3];
    return -1;
}

inline int map4BitValue(int depth, int code, const quint8 map4to8[16])
{
    if (depth == 4)
        return code & 15;
    if (depth == 8)
        return map4to8[code & 15];
    return -1;
}

inline void writePixel(uchar *row, int width, int x, int value)
{
    if (row && value >= 0 && x >= 0 && x < width)
        row[x] = uchar(value);
}

inline void writeRun(uchar *row, int width, int x, int run, int value)
{
    if (!row || value < 0 || run <= 0)
        return;
    const int start = qBound(0, x, width);
    const int end = qBound(start, x + run, width);
    if (end > start)
        memset(row + start, uchar(value), end - start);
}

} // namespace

void DvbSubDecoder::reset()
{
    m_buffer.clear();
    // m_fallbackCanvas is a configuration, not stream state; keep it across
    // seeks so pages without a display definition keep the video geometry.
    m_displayDefinition = DisplayDefinition();
    m_cluts.clear();
    m_regions.clear();
    m_objects.clear();
    m_pageRegions.clear();
    m_pageTimeout = 0;
    m_pageVersion = -1;
    m_pagePending = false;
    m_feedPtsUs = 0;
}

void DvbSubDecoder::setFallbackCanvasSize(const QSize &size)
{
    m_fallbackCanvas = size;
}

QVector<BitmapSubtitleFrame> DvbSubDecoder::feed(const QByteArray &data,
                                                 qint64 packetPtsUs)
{
    QVector<BitmapSubtitleFrame> frames;
    if (data.isEmpty())
        return frames;
    m_feedPtsUs = packetPtsUs;

    // Each PES packet starts with the data_identifier. Only drop it when a
    // segment sync byte follows, so continued segment data is not damaged.
    const int skip = data.size() >= 2 &&
                             (quint8(data.at(0)) == 0x20 || quint8(data.at(0)) == 0x21) &&
                             quint8(data.at(1)) == 0x0f
                     ? 1
                     : 0;
    m_buffer.append(data.mid(skip));
    parseBuffered(&frames);
    return frames;
}

void DvbSubDecoder::parseBuffered(QVector<BitmapSubtitleFrame> *frames)
{
    while (!m_buffer.isEmpty()) {
        if (m_buffer.size() > kMaxBufferSize || quint8(m_buffer.at(0)) != 0x0f) {
            // Corrupt length or a lost sync; look for the next segment header.
            m_buffer.remove(0, 1);
            continue;
        }
        if (m_buffer.size() < kSegmentHeaderSize)
            return;

        const int type = quint8(m_buffer.at(1));
        const int length = readBe16(m_buffer, 4);
        if (!isKnownSegmentType(type) || length > kMaxBufferSize) {
            m_buffer.remove(0, 1);
            continue;
        }
        if (m_buffer.size() < kSegmentHeaderSize + length)
            return;

        const QByteArray payload = m_buffer.mid(kSegmentHeaderSize, length);
        m_buffer.remove(0, kSegmentHeaderSize + length);
        handleSegment(type, payload, frames);
    }
}

void DvbSubDecoder::handleSegment(int type, const QByteArray &payload,
                                  QVector<BitmapSubtitleFrame> *frames)
{
    switch (type) {
    case kPageSegment:
        parsePage(payload);
        break;
    case kRegionSegment:
        parseRegion(payload);
        break;
    case kClutSegment:
        parseClut(payload);
        break;
    case kObjectSegment:
        parseObject(payload);
        break;
    case kDisplayDefinitionSegment:
        parseDisplayDefinition(payload);
        break;
    case kEndSegment:
        endDisplaySet(frames);
        break;
    default:
        break;
    }
}

void DvbSubDecoder::parsePage(const QByteArray &payload)
{
    if (payload.size() < 2)
        return;
    const int timeout = quint8(payload.at(0));
    const int version = (quint8(payload.at(1)) >> 4) & 0x0f;
    const int state = (quint8(payload.at(1)) >> 2) & 3;

    // A page version only changes when its composition changes. The same
    // version can still carry object or CLUT updates, so keep the page
    // pending and let the end-of-display-set re-render it.
    if (m_pageVersion == version) {
        m_pagePending = true;
        return;
    }
    m_pageVersion = version;
    m_pageTimeout = timeout;

    if (state != 0) {
        m_regions.clear();
        m_objects.clear();
        m_cluts.clear();
    }

    m_pageRegions.clear();
    int pos = 2;
    while (pos + 6 <= payload.size()) {
        PageRegion region;
        region.regionId = quint8(payload.at(pos));
        region.x = readBe16(payload, pos + 2);
        region.y = readBe16(payload, pos + 4);
        pos += 6;
        m_pageRegions.append(region);
    }
    m_pagePending = true;
}

void DvbSubDecoder::parseRegion(const QByteArray &payload)
{
    if (payload.size() < 10)
        return;

    const int id = quint8(payload.at(0));
    const bool fill = (quint8(payload.at(1)) & 0x08) != 0;
    const int width = readBe16(payload, 2);
    const int height = readBe16(payload, 4);
    if (width <= 0 || height <= 0 || width > kMaxCanvasSize ||
        height > kMaxCanvasSize || width * height > kMaxRegionPixels) {
        return;
    }

    int depth = 1 << ((quint8(payload.at(6)) >> 2) & 7);
    if (depth < 2 || depth > 8)
        depth = 4;
    const int clutId = quint8(payload.at(7));
    int background = 0;
    if (depth == 8)
        background = quint8(payload.at(8));
    else if (depth == 4)
        background = (quint8(payload.at(9)) >> 4) & 0x0f;
    else
        background = (quint8(payload.at(9)) >> 2) & 0x03;

    Region &region = m_regions[id];
    const bool sizeChanged = region.width != width || region.height != height;
    region.width = width;
    region.height = height;
    region.depth = depth;
    region.clutId = clutId;
    region.background = background;
    if (sizeChanged || region.pixels.size() != width * height) {
        region.pixels = QByteArray(width * height, char(background));
    } else if (fill) {
        region.pixels.fill(char(background));
    }

    region.displays.clear();
    int pos = 10;
    while (pos + 6 <= payload.size()) {
        ObjectDisplay display;
        display.objectId = readBe16(payload, pos);
        const int typeByte = quint8(payload.at(pos + 2));
        const int objectType = typeByte >> 6;
        display.x = readBe16(payload, pos + 2) & 0x0fff;
        display.y = readBe16(payload, pos + 4) & 0x0fff;
        pos += 6;
        if (objectType == 1 || objectType == 2) {
            if (pos + 2 > payload.size())
                break;
            pos += 2; // foreground/background pixel codes; not needed here
        }
        if (display.x >= width || display.y >= height)
            continue;
        region.displays.append(display);

        // Object data may have arrived before the region definition.
        auto object = m_objects.constFind(display.objectId);
        if (object != m_objects.constEnd()) {
            decodeObject(object->topField, 0, display, &region,
                         object->nonModifying);
            decodeObject(object->bottomField, 1, display, &region,
                         object->nonModifying);
        }
    }
}

void DvbSubDecoder::parseClut(const QByteArray &payload)
{
    if (payload.size() < 2)
        return;
    const int id = quint8(payload.at(0));
    Clut &clut = m_cluts[id];

    int pos = 2;
    while (pos + 2 <= payload.size()) {
        const int entry = quint8(payload.at(pos++));
        const int depthByte = quint8(payload.at(pos++));
        const int depth = depthByte & 0xe0;
        int y = 0;
        int cr = 0;
        int cb = 0;
        int transparency = 255;
        if (depthByte & 1) {
            if (pos + 4 > payload.size())
                break;
            y = quint8(payload.at(pos));
            cr = quint8(payload.at(pos + 1));
            cb = quint8(payload.at(pos + 2));
            transparency = quint8(payload.at(pos + 3));
            pos += 4;
        } else {
            if (pos + 2 > payload.size())
                break;
            const int first = quint8(payload.at(pos));
            const int second = quint8(payload.at(pos + 1));
            y = first & 0xfc;
            cr = (((first & 3) << 2) | ((second >> 6) & 3)) << 4;
            cb = (second << 2) & 0xf0;
            transparency = (second << 6) & 0xc0;
            pos += 2;
        }

        const QRgb color = paletteColor(y, cr, cb, transparency);
        if ((depth & 0x80) && entry < 4)
            clut.entries4.insert(entry, color);
        else if ((depth & 0x40) && entry < 16)
            clut.entries16.insert(entry, color);
        else if (depth & 0x20)
            clut.entries256.insert(entry, color);
    }
}

void DvbSubDecoder::parseObject(const QByteArray &payload)
{
    if (payload.size() < 7)
        return;
    const int id = readBe16(payload, 0);
    const int codingMethod = (quint8(payload.at(2)) >> 2) & 3;
    const bool nonModifying = (quint8(payload.at(2)) & 0x02) != 0;
    if (codingMethod != 0)
        return; // character and progressive coding are not used in broadcast

    const int topLength = readBe16(payload, 3);
    const int bottomLength = readBe16(payload, 5);
    if (topLength > payload.size() - 7 ||
        bottomLength > payload.size() - 7 - topLength) {
        return;
    }

    ObjectData object;
    object.nonModifying = nonModifying;
    object.topField = payload.mid(7, topLength);
    object.bottomField = bottomLength > 0
            ? payload.mid(7 + topLength, bottomLength)
            : object.topField;
    m_objects.insert(id, object);

    for (auto regionIt = m_regions.begin(); regionIt != m_regions.end(); ++regionIt) {
        Region &region = regionIt.value();
        for (const ObjectDisplay &display : regionIt->displays) {
            if (display.objectId != id)
                continue;
            decodeObject(object.topField, 0, display, &region, nonModifying);
            decodeObject(object.bottomField, 1, display, &region, nonModifying);
        }
    }
}

void DvbSubDecoder::parseDisplayDefinition(const QByteArray &payload)
{
    if (payload.size() < 5)
        return;
    DisplayDefinition definition;
    definition.valid = true;
    definition.x = 0;
    definition.y = 0;
    definition.width = readBe16(payload, 1);
    definition.height = readBe16(payload, 3);
    if (quint8(payload.at(0)) & 0x08) {
        if (payload.size() < 13)
            return;
        definition.x = readBe16(payload, 5);
        definition.width = readBe16(payload, 7) - definition.x + 1;
        definition.y = readBe16(payload, 9);
        definition.height = readBe16(payload, 11) - definition.y + 1;
    }
    definition.width = qMax(0, definition.width);
    definition.height = qMax(0, definition.height);
    m_displayDefinition = definition;
}

void DvbSubDecoder::endDisplaySet(QVector<BitmapSubtitleFrame> *frames)
{
    if (!m_pagePending)
        return;

    BitmapSubtitleFrame frame;
    frame.ptsUs = m_feedPtsUs;
    frame.endUs = m_pageTimeout > 0
            ? m_feedPtsUs + qint64(m_pageTimeout) * 1000000
            : 0;
    if (!m_pageRegions.isEmpty()) {
        frame.image = renderPage();
        frame.canvasWidth = frame.image.width();
        frame.canvasHeight = frame.image.height();
    }
    frames->append(frame);
    m_pagePending = false;
}

void DvbSubDecoder::decodeObject(const QByteArray &field, int rowOffset,
                                 const ObjectDisplay &display, Region *region,
                                 bool nonModifying) const
{
    if (!region || field.isEmpty())
        return;
    int x = display.x;
    int y = display.y + rowOffset;
    int pos = 0;
    quint8 map2to4[4] = {0x0, 0x7, 0x8, 0xf};
    quint8 map2to8[4] = {0x00, 0x77, 0x88, 0xff};
    quint8 map4to8[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                          0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    const uchar *data = reinterpret_cast<const uchar *>(field.constData());
    const int size = field.size();

    uchar *row = (y >= 0 && y < region->height)
            ? reinterpret_cast<uchar *>(region->pixels.data()) + y * region->width
            : nullptr;

    while (pos < size) {
        const int block = data[pos++];
        switch (block) {
        case 0x10:
            x = decode2Bit(data, size, &pos, row, region->width, region->depth,
                           x, nonModifying, map2to4, map2to8);
            break;
        case 0x11:
            x = decode4Bit(data, size, &pos, row, region->width, region->depth,
                           x, nonModifying, map4to8);
            break;
        case 0x12:
            x = decode8Bit(data, size, &pos, row, region->width,
                           region->depth, x, nonModifying);
            break;
        case 0x20:
            if (pos + 2 > size)
                return;
            map2to4[0] = data[pos] >> 4;
            map2to4[1] = data[pos] & 0x0f;
            map2to4[2] = data[pos + 1] >> 4;
            map2to4[3] = data[pos + 1] & 0x0f;
            pos += 2;
            break;
        case 0x21:
            if (pos + 4 > size)
                return;
            memcpy(map2to8, data + pos, 4);
            pos += 4;
            break;
        case 0x22:
            if (pos + 16 > size)
                return;
            memcpy(map4to8, data + pos, 16);
            pos += 16;
            break;
        case 0xf0:
            x = display.x;
            y += 2;
            row = (y >= 0 && y < region->height)
                    ? reinterpret_cast<uchar *>(region->pixels.data()) +
                            y * region->width
                    : nullptr;
            break;
        default:
            return;
        }
    }
}

int DvbSubDecoder::decode2Bit(const uchar *data, int size, int *pos, uchar *row,
                              int width, int depth, int x, bool nonModifying,
                              const quint8 map2to4[4], const quint8 map2to8[4])
{
    BitReader reader(data + *pos, size - *pos);
    while (reader.bitsLeft() > 0 && x < width) {
        const int code = reader.read(2);
        if (code != 0) {
            if (!(nonModifying && code == 1))
                writePixel(row, width, x,
                           map2BitValue(depth, code, map2to4, map2to8));
            ++x;
        } else if (reader.read(1)) {
            const int run = reader.read(3) + 3;
            const int color = reader.read(2);
            if (!(nonModifying && color == 1)) {
                writeRun(row, width, x, run,
                         map2BitValue(depth, color, map2to4, map2to8));
            }
            x += run;
        } else if (reader.read(1) == 0) {
            const int kind = reader.read(2);
            if (kind == 2 || kind == 3) {
                const int run = kind == 2 ? reader.read(4) + 12
                                          : reader.read(8) + 29;
                const int color = reader.read(2);
                if (!(nonModifying && color == 1)) {
                    writeRun(row, width, x, run,
                             map2BitValue(depth, color, map2to4, map2to8));
                }
                x += run;
            } else if (kind == 1) {
                writeRun(row, width, x, 2,
                         map2BitValue(depth, 0, map2to4, map2to8));
                x += 2;
            } else {
                *pos += reader.bytesConsumed();
                return x;
            }
        } else {
            writePixel(row, width, x,
                       map2BitValue(depth, 0, map2to4, map2to8));
            ++x;
        }
    }

    reader.read(6); // line overflow padding
    *pos += reader.bytesConsumed();
    return x;
}

int DvbSubDecoder::decode4Bit(const uchar *data, int size, int *pos, uchar *row,
                              int width, int depth, int x, bool nonModifying,
                              const quint8 map4to8[16])
{
    BitReader reader(data + *pos, size - *pos);
    while (reader.bitsLeft() > 0 && x < width) {
        const int code = reader.read(4);
        if (code != 0) {
            if (!(nonModifying && code == 1))
                writePixel(row, width, x, map4BitValue(depth, code, map4to8));
            ++x;
        } else if (reader.read(1) == 0) {
            int run = reader.read(3);
            if (run == 0) {
                *pos += reader.bytesConsumed();
                return x;
            }
            run += 2;
            writeRun(row, width, x, run, map4BitValue(depth, 0, map4to8));
            x += run;
        } else if (reader.read(1) == 0) {
            const int run = reader.read(2) + 4;
            const int color = reader.read(4);
            if (!(nonModifying && color == 1))
                writeRun(row, width, x, run, map4BitValue(depth, color, map4to8));
            x += run;
        } else {
            const int kind = reader.read(2);
            if (kind == 2 || kind == 3) {
                const int run = kind == 2 ? reader.read(4) + 9
                                          : reader.read(8) + 25;
                const int color = reader.read(4);
                if (!(nonModifying && color == 1)) {
                    writeRun(row, width, x, run,
                             map4BitValue(depth, color, map4to8));
                }
                x += run;
            } else if (kind == 1) {
                writeRun(row, width, x, 2, map4BitValue(depth, 0, map4to8));
                x += 2;
            } else {
                writePixel(row, width, x, map4BitValue(depth, 0, map4to8));
                ++x;
            }
        }
    }

    reader.read(8); // line overflow padding
    *pos += reader.bytesConsumed();
    return x;
}

int DvbSubDecoder::decode8Bit(const uchar *data, int size, int *pos, uchar *row,
                              int width, int depth, int x, bool nonModifying)
{
    int cursor = *pos;
    while (cursor < size && x < width) {
        const int code = data[cursor++];
        if (code != 0) {
            if (!(nonModifying && code == 1))
                writePixel(row, width, x, depth == 8 ? code : -1);
            ++x;
            continue;
        }

        if (cursor >= size)
            break;
        const int flags = data[cursor++];
        const int run = flags & 0x7f;
        int color = 0;
        if (!(flags & 0x80)) {
            if (run == 0) {
                *pos = cursor;
                return x;
            }
        } else {
            if (cursor >= size) {
                *pos = cursor;
                return x;
            }
            color = data[cursor++];
        }
        if (!(nonModifying && color == 1))
            writeRun(row, width, x, run, depth == 8 ? color : -1);
        x += run;
    }

    // Line overflow byte, plus the padding byte emitted by some encoders.
    if (cursor < size)
        ++cursor;
    if (cursor < size && data[cursor] == 0)
        ++cursor;
    *pos = cursor;
    return x;
}

QImage DvbSubDecoder::renderPage() const
{
    int canvasWidth = m_fallbackCanvas.width();
    int canvasHeight = m_fallbackCanvas.height();
    int offsetX = 0;
    int offsetY = 0;
    if (m_displayDefinition.valid) {
        offsetX = m_displayDefinition.x;
        offsetY = m_displayDefinition.y;
        canvasWidth = qMax(canvasWidth,
                           m_displayDefinition.x + m_displayDefinition.width);
        canvasHeight = qMax(canvasHeight,
                            m_displayDefinition.y + m_displayDefinition.height);
    }

    for (const PageRegion &pageRegion : m_pageRegions) {
        auto it = m_regions.constFind(pageRegion.regionId);
        if (it == m_regions.constEnd())
            continue;
        canvasWidth = qMax(canvasWidth, pageRegion.x + offsetX + it->width);
        canvasHeight = qMax(canvasHeight, pageRegion.y + offsetY + it->height);
    }
    canvasWidth = qBound(1, canvasWidth, kMaxCanvasSize);
    canvasHeight = qBound(1, canvasHeight, kMaxCanvasSize);

    QImage image(canvasWidth, canvasHeight, QImage::Format_ARGB32);
    image.fill(Qt::transparent);

    for (const PageRegion &pageRegion : m_pageRegions) {
        auto it = m_regions.constFind(pageRegion.regionId);
        if (it == m_regions.constEnd())
            continue;
        const Region &region = *it;
        if (region.width <= 0 || region.height <= 0 ||
            region.pixels.size() < region.width * region.height) {
            continue;
        }

        auto clutIt = m_cluts.constFind(region.clutId);
        Clut emptyClut;
        const Clut &clut = clutIt == m_cluts.constEnd() ? emptyClut : *clutIt;
        QRgb palette[256];
        for (int i = 0; i < 256; ++i)
            palette[i] = clutColor(clut, region.depth, i);

        const int destX = pageRegion.x + offsetX;
        const int destY = pageRegion.y + offsetY;
        const uchar *src = reinterpret_cast<const uchar *>(region.pixels.constData());
        for (int row = 0; row < region.height; ++row) {
            const int y = destY + row;
            if (y < 0 || y >= canvasHeight)
                continue;
            QRgb *dst = reinterpret_cast<QRgb *>(image.scanLine(y));
            const uchar *line = src + row * region.width;
            for (int col = 0; col < region.width; ++col) {
                const int x = destX + col;
                if (x < 0 || x >= canvasWidth)
                    continue;
                const QRgb color = palette[line[col]];
                if (qAlpha(color) == 0)
                    continue;
                blendPixel(&dst[x], color);
            }
        }
    }
    return image;
}

QRgb DvbSubDecoder::paletteColor(int y, int cr, int cb, int transparency)
{
    // HDMV/DVB CLUT entries use YCbCr (BT.601) with Y=0 reserved for
    // transparent pixels. T is transparency: 0 opaque, 255 transparent.
    if (y == 0)
        return 0;
    const double yy = qMax(0, y - 16) * 1.164;
    const double r = yy + 1.402 * (cr - 128);
    const double g = yy - 0.34414 * (cb - 128) - 0.71414 * (cr - 128);
    const double b = yy + 1.772 * (cb - 128);
    return qRgba(clamp8(r), clamp8(g), clamp8(b),
                 qBound(0, 255 - transparency, 255));
}

QRgb DvbSubDecoder::clutColor(const Clut &clut, int depth, int index)
{
    if (depth == 2)
        return clut.entries4.value(index, 0);
    if (depth == 4)
        return clut.entries16.value(index, 0);
    if (depth == 8)
        return clut.entries256.value(index, 0);
    return 0;
}

void DvbSubDecoder::blendPixel(QRgb *dst, QRgb src)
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
    const int r = (qRed(src) * sa + qRed(*dst) * da * (255 - sa) / 255) / outA;
    const int g = (qGreen(src) * sa + qGreen(*dst) * da * (255 - sa) / 255) / outA;
    const int b = (qBlue(src) * sa + qBlue(*dst) * da * (255 - sa) / 255) / outA;
    *dst = qRgba(r, g, b, outA);
}

int DvbSubDecoder::readBe16(const QByteArray &data, int pos)
{
    return (quint8(data.at(pos)) << 8) | quint8(data.at(pos + 1));
}

} // namespace media
} // namespace dmr
