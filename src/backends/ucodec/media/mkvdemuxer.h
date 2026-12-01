// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_MKV_DEMUXER_H
#define DMR_MEDIA_MKV_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QHash>
#include <QMap>
#include <QSet>
#include <QVector>

namespace dmr {
namespace media {

class MkvDemuxer : public MediaSource
{
public:
    ~MkvDemuxer() override;

    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override;
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return m_formatName; }
    QMap<QString, QString> metadata() const override { return m_metadata; }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Track {
        StreamInfo info;
        quint64 number = 0;
        qint64 defaultDurationNs = 0;
        qint64 frameDurationUs = 0;
        QByteArray codecPrivate;
        QByteArray paramSets;
        int displayWidth = 0;
        int displayHeight = 0;
        int displayUnit = 0;
        bool needParams = true;
    };
    struct Cluster {
        qint64 offset = 0;
        qint64 dataStart = 0;
        qint64 size = 0;
        qint64 timecode = 0; // in timecode-scale units
    };

    bool parseSegment(qint64 start, qint64 end, QString *error);
    bool parseInfo(const QByteArray &data);
    bool parseTracks(const QByteArray &data);
    void parseTrackEntry(const QByteArray &data, qint64 begin, qint64 end);
    void parseVideo(const QByteArray &data, qint64 begin, qint64 end, Track &track);
    void parseAudio(const QByteArray &data, qint64 begin, qint64 end, Track &track);
    void finalizeTrack(Track &track);
    static void parseBlock(MkvDemuxer *self, const QByteArray &data, qint64 clusterTc,
                           bool simple, bool key, qint64 durationTc = 0);
    bool loadCluster(int index);
    void selectDefaultStreams();
    qint64 timecodeToUs(qint64 timecode) const;

    // Matroska only records cluster start times. A cluster may begin in the
    // middle of a GOP (screen recorders do this), so seeking to the cluster
    // start feeds non-key frames to a freshly created decoder. Scan block
    // headers (without reading frame payloads) to find the video keyframes
    // that precede the requested timestamp.
    const QVector<qint64> &clusterKeyframes(int index);
    static bool readBlockHeader(const QByteArray &data, int *pos, quint64 *track,
                                qint16 *relTimecode, quint8 *flags);

    FileReader m_file;
    QMap<quint64, Track> m_tracks;
    QVector<Cluster> m_clusters;
    QVector<Packet> m_packets;
    int m_packetCursor = 0;
    int m_clusterIndex = 0;
    // Cached video keyframe timestamps per cluster (empty: scanned, no key).
    QHash<int, QVector<qint64>> m_clusterKeys;
    QSet<int> m_scannedClusters;
    // After a seek: timestamp the next loaded cluster must start from.
    qint64 m_pendingSeekPts = -1;
    qint64 m_timecodeScaleNs = 1000000; // 1 ms
    qint64 m_durationUs = 0;
    QString m_formatName = QStringLiteral("Matroska");
    QString m_error;
    QMap<QString, QString> m_metadata;
    bool m_eof = false;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_MKV_DEMUXER_H
