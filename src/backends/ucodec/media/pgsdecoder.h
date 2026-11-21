// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_PGSDECODER_H
#define DMR_MEDIA_PGSDECODER_H

#include <QByteArray>
#include <QImage>
#include <QMap>
#include <QVector>

namespace dmr {
namespace media {

// One PGS display set. image is the full presentation canvas in ARGB32 and is
// null when the display set clears the screen (zero composition objects).
struct PgsFrame {
    qint64 ptsUs = 0;
    int canvasWidth = 0;
    int canvasHeight = 0;
    QImage image;
};

// Decoder for HDMV Presentation Graphic Stream subtitles. Input packets may
// carry either Matroska-style segment headers (type + 16-bit length) or the
// ".sup"/M2TS form with the 13-byte "PG" header; segments split across packets
// are buffered internally.
class PgsDecoder
{
public:
    void reset();

    // packetPtsUs is used as the display time of a composition whose
    // presentation segment starts in this packet.
    QVector<PgsFrame> feed(const QByteArray &data, qint64 packetPtsUs);

private:
    struct Object {
        int width = 0;
        int height = 0;
        QByteArray rle;
        bool complete = false;
    };
    struct CompositionObject {
        int id = 0;
        int x = 0;
        int y = 0;
        bool cropped = false;
        int cropX = 0;
        int cropY = 0;
        int cropW = 0;
        int cropH = 0;
    };
    struct Composition {
        int width = 0;
        int height = 0;
        int paletteId = 0;
        bool paletteUpdate = false;
        bool valid = false;
        QVector<CompositionObject> objects;
    };
    enum StreamFormat { UnknownFormat, SegmentFormat, SupFormat };

    void parseBuffered(QVector<PgsFrame> *frames);
    void handleSegment(int type, const QByteArray &payload,
                       QVector<PgsFrame> *frames);
    void parsePalette(const QByteArray &payload);
    void parseObject(const QByteArray &payload);
    void parseComposition(const QByteArray &payload);
    void endDisplaySet(QVector<PgsFrame> *frames);
    QImage renderComposition() const;
    static QRgb paletteColor(int y, int cr, int cb, int alpha, int height);
    static QByteArray decodeRle(const QByteArray &rle, int width, int height);

    QByteArray m_buffer;
    StreamFormat m_format = UnknownFormat;
    QMap<int, QMap<int, QRgb>> m_palettes;
    QMap<int, Object> m_objects;
    Composition m_composition;
    qint64 m_feedPtsUs = 0;
    qint64 m_pendingPtsUs = 0;
    bool m_pending = false;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_PGSDECODER_H
