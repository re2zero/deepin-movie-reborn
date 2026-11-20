// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_TS_DEMUXER_H
#define DMR_MEDIA_TS_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QMap>
#include <QVector>

namespace dmr {
namespace media {

class TsDemuxer : public MediaSource
{
public:
    ~TsDemuxer() override;

    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override;
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("MPEG-TS"); }
    QMap<QString, QString> metadata() const override { return m_metadata; }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct IndexEntry {
        qint64 offset = 0;  // file offset of the TS packet
        qint64 pts = 0;     // normalized
        bool key = false;
        int pid = -1;
    };
    struct PesBuffer {
        QByteArray data;
        int pid = -1;
        bool active = false;
    };

    bool detectPacketSize();
    bool scanForPrograms(qint64 from, qint64 to);
    void parsePat(const uchar *payload, int size);
    void parsePmt(const uchar *payload, int size);
    void parsePsiSection(const uchar *data, int size);
    bool scanIndex(qint64 from, qint64 to);
    void parsePesHeader(const QByteArray &data, int pid, qint64 *pts, qint64 *dts,
                        int *payloadOffset);
    bool readTsPacket(QByteArray &packet);
    void selectDefaultStreams();
    qint64 unwrapPts(qint64 raw, int pid);
    qint64 normalizePts(qint64 raw) const { return raw - m_startPts; }

    FileReader m_file;
    qint64 m_fileSize = 0;
    int m_packetSize = 188;
    int m_syncOffset = 0;
    int m_pmtPid = -1;
    QMap<int, StreamInfo> m_streams; // by PID
    QVector<IndexEntry> m_index;
    qint64 m_startPts = -1;
    qint64 m_maxPts = -1;
    qint64 m_durationUs = 0;
    QString m_error;
    QMap<QString, QString> m_metadata;

    // Playback state.
    qint64 m_readPos = 0;
    QByteArray m_chunk;
    int m_chunkPos = 0;
    qint64 m_chunkStart = 0;
    QMap<int, PesBuffer> m_pes;
    QMap<int, qint64> m_lastRawPts;
    int m_indexCursor = 0;
    bool m_eof = false;
    bool m_scanDone = false;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_TS_DEMUXER_H
