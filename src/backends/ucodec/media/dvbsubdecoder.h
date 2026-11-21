// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_DVBSUBDECODER_H
#define DMR_MEDIA_DVBSUBDECODER_H

#include "bitmapframe.h"

#include <QByteArray>
#include <QMap>
#include <QSize>
#include <QVector>

namespace dmr {
namespace media {

// Decoder for DVB bitmap subtitles (EN 300 743) as carried in MPEG-TS PES
// packets (stream type 0x06 with the subtitling descriptor). Segments split
// across PES packets are buffered internally.
class DvbSubDecoder
{
public:
    void reset();

    // Used as the presentation canvas when the stream has no display
    // definition segment. It is normally the video frame size.
    void setFallbackCanvasSize(const QSize &size);

    // packetPtsUs is the presentation time of the display set completed in
    // this packet. page_time_out becomes BitmapSubtitleFrame::endUs.
    QVector<BitmapSubtitleFrame> feed(const QByteArray &data, qint64 packetPtsUs);

private:
    struct Clut {
        QMap<int, QRgb> entries4;
        QMap<int, QRgb> entries16;
        QMap<int, QRgb> entries256;
    };
    struct ObjectDisplay {
        int objectId = 0;
        int x = 0;
        int y = 0;
    };
    struct Region {
        int width = 0;
        int height = 0;
        int depth = 4;
        int clutId = 0;
        int background = 0;
        QByteArray pixels;
        QVector<ObjectDisplay> displays;
    };
    struct ObjectData {
        bool nonModifying = false;
        QByteArray topField;
        QByteArray bottomField;
    };
    struct PageRegion {
        int regionId = 0;
        int x = 0;
        int y = 0;
    };
    struct DisplayDefinition {
        bool valid = false;
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
    };

    void parseBuffered(QVector<BitmapSubtitleFrame> *frames);
    void handleSegment(int type, const QByteArray &payload,
                       QVector<BitmapSubtitleFrame> *frames);
    void parsePage(const QByteArray &payload);
    void parseRegion(const QByteArray &payload);
    void parseClut(const QByteArray &payload);
    void parseObject(const QByteArray &payload);
    void parseDisplayDefinition(const QByteArray &payload);
    void endDisplaySet(QVector<BitmapSubtitleFrame> *frames);

    void decodeObject(const QByteArray &field, int rowOffset,
                      const ObjectDisplay &display, Region *region,
                      bool nonModifying) const;
    static int decode2Bit(const uchar *data, int size, int *pos, uchar *row,
                          int width, int depth, int x, bool nonModifying,
                          const quint8 map2to4[4], const quint8 map2to8[4]);
    static int decode4Bit(const uchar *data, int size, int *pos, uchar *row,
                          int width, int depth, int x, bool nonModifying,
                          const quint8 map4to8[16]);
    static int decode8Bit(const uchar *data, int size, int *pos, uchar *row,
                          int width, int depth, int x, bool nonModifying);
    QImage renderPage() const;

    static QRgb paletteColor(int y, int cr, int cb, int transparency);
    static QRgb clutColor(const Clut &clut, int depth, int index);
    static void blendPixel(QRgb *dst, QRgb src);
    static int readBe16(const QByteArray &data, int pos);

    QByteArray m_buffer;
    QSize m_fallbackCanvas;
    DisplayDefinition m_displayDefinition;
    QMap<int, Clut> m_cluts;
    QMap<int, Region> m_regions;
    QMap<int, ObjectData> m_objects;
    QVector<PageRegion> m_pageRegions;
    int m_pageTimeout = 0;
    int m_pageVersion = -1;
    bool m_pagePending = false;
    qint64 m_feedPtsUs = 0;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_DVBSUBDECODER_H
