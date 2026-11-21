// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_MP4_DEMUXER_H
#define DMR_MEDIA_MP4_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QVector>

namespace dmr {
namespace media {

// ISO BMFF / QuickTime demuxer (progressive MP4/MOV/M4V, 3GP).
class Mp4Demuxer : public MediaSource
{
public:
    ~Mp4Demuxer() override;

    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override;
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return m_formatName; }
    QMap<QString, QString> metadata() const override { return m_metadata; }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Sample {
        qint64 offset = 0;
        int size = 0;
        qint64 dts = 0;   // us
        qint64 pts = 0;   // us
        qint64 duration = 0;
        bool key = false;
        bool keyKnown = false;
    };
    struct Track {
        StreamInfo info;
        QVector<Sample> samples;
        QVector<int> keyFrames;   // sample indices
        int cursor = 0;
        qint64 editOffsetUs = 0;
        qint64 timescale = 0;
        bool needParams = true;
        quint32 trackId = 0;
        int tkhdWidth = 0;
        int tkhdHeight = 0;
        qint64 fragmentDecodeUs = 0;
        qint64 fragmentDecodeRaw = 0;
        QByteArray paramSets;
    };
    struct TrexDefaults {
        qint64 duration = 0;
        quint32 size = 0;
        quint32 flags = 0;
    };

    bool parseMoov(const QByteArray &moov, QString *error);
    bool parseMoof(const QByteArray &moof, qint64 fileOffset);
    bool parseTrak(const QByteArray &moov, qint64 begin, qint64 end, QString *error);
    bool parseStbl(Track &track, const QByteArray &data, qint64 begin, qint64 end,
                   QString *error);
    bool parseStsd(Track &track, const QByteArray &data, qint64 begin, qint64 end,
                   QString *error);
    void parseAudioSampleEntry(Track &track, const QByteArray &entry, qint64 payload,
                               qint64 end);
    void parseVisualSampleEntry(Track &track, const QByteArray &entry, qint64 payload,
                                qint64 end);
    void parseSubtitleSampleEntry(Track &track, const QByteArray &entry, qint64 payload,
                                  qint64 end);
    void buildSampleTable(Track &track, const QByteArray &stbl, qint64 begin, qint64 end);
    void buildKeyFrames(Track &track);
    int findSampleAt(Track &track, qint64 targetUs, bool key, bool preferBefore) const;
    void selectDefaultStreams();

    FileReader m_file;
    QList<Track> m_tracks;
    QMap<quint32, TrexDefaults> m_trex;
    QMap<quint32, int> m_trackIndexById;
    qint64 m_movieTimescale = 1000;
    bool m_fragmented = false;
    qint64 m_durationUs = 0;
    QString m_formatName = QStringLiteral("MPEG-4");
    QString m_error;
    QMap<QString, QString> m_metadata;
    bool m_eof = false;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_MP4_DEMUXER_H
