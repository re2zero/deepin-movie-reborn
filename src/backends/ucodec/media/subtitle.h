// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_SUBTITLE_H
#define DMR_MEDIA_SUBTITLE_H

#include <QByteArray>
#include <QString>
#include <QVector>

namespace dmr {
namespace media {

struct SubtitleStyleRun {
    int start = 0;      // character offset in SubtitleCue::text
    int length = 0;
    bool bold = false;
    bool italic = false;
    bool hasColor = false;
    quint32 color = 0;  // 0xRRGGBB

    bool operator==(const SubtitleStyleRun &other) const
    {
        return start == other.start && length == other.length &&
               bold == other.bold && italic == other.italic &&
               hasColor == other.hasColor && color == other.color;
    }
};

struct SubtitleCue {
    qint64 startUs = 0;
    qint64 endUs = 0;
    QString text;
    int alignment = 2; // ASS numpad alignment (2 = bottom center)
    int marginV = 0;
    QVector<SubtitleStyleRun> runs;
};

class SubtitleParser
{
public:
    static bool loadFile(const QString &path, QVector<SubtitleCue> *cues,
                         QString *format = nullptr,
                         const QString &codepage = QStringLiteral("auto"));
    static bool parseSrt(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseAss(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseWebVtt(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseMicroDvd(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseSami(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseSubViewer(const QString &text, QVector<SubtitleCue> *cues);

    // Embedded Matroska/MP4 text packet (S_TEXT/UTF8, S_TEXT/ASS, tx3g).
    static SubtitleCue makePacketCue(const QByteArray &payload, const QString &format,
                                     qint64 ptsUs, qint64 durationUs,
                                     const QString &codepage = QStringLiteral("auto"));

    static QString decodeBytes(const QByteArray &raw, const QString &codepage = QStringLiteral("auto"));
    static void sortCues(QVector<SubtitleCue> *cues);
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_SUBTITLE_H
