// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_FLV_DEMUXER_H
#define DMR_MEDIA_FLV_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QVector>

namespace dmr {
namespace media {

class FlvDemuxer : public MediaSource
{
public:
    ~FlvDemuxer() override;

    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override;
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("FLV"); }
    QMap<QString, QString> metadata() const override { return m_metadata; }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct TagHeader {
        int type = 0;
        int dataSize = 0;
        quint32 timestampMs = 0;
        qint64 dataOffset = 0;
        qint64 nextOffset = 0;
    };
    struct SeekPoint {
        qint64 pts = 0;
        qint64 pos = 0;
        bool key = false;
    };

    bool readTagHeader(TagHeader &tag);
    bool readTagHeaderAt(qint64 pos, TagHeader &tag);
    void ensureSeekIndex(qint64 targetUs);
    bool parseScriptTag(const TagHeader &tag);
    bool parseVideoConfig(const QByteArray &data);
    bool parseAudioConfig(const QByteArray &data);
    void addSeekPoint(qint64 pts, qint64 pos, bool key);
    qint64 findSeekPos(qint64 targetUs) const;
    void selectDefaultStreams();

    FileReader m_file;
    qint64 m_dataStart = 0;
    qint64 m_pos = 0;
    qint64 m_durationUs = 0;
    QString m_error;
    QMap<QString, QString> m_metadata;

    StreamInfo m_video;
    StreamInfo m_audio;
    QByteArray m_videoParams;
    QByteArray m_audioExtra;
    bool m_hasVideo = false;
    bool m_hasAudio = false;
    QVector<SeekPoint> m_seekPoints;
    qint64 m_indexScanPos = 0;
    qint64 m_indexScannedUs = -1;
    qint64 m_lastAudioIndexPts = -10000000;
    bool m_indexComplete = false;
    bool m_metadataIndex = false;
    bool m_eof = false;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_FLV_DEMUXER_H
