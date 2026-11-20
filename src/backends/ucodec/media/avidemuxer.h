// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_AVI_DEMUXER_H
#define DMR_MEDIA_AVI_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QVector>

namespace dmr {
namespace media {

class AviDemuxer : public MediaSource
{
public:
    ~AviDemuxer() override;

    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override;
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("AVI"); }
    QMap<QString, QString> metadata() const override { return m_metadata; }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Stream {
        StreamInfo info;
        int index = 0;
        quint32 type = 0;      // vids/auds/txts
        quint32 handler = 0;
        quint32 scale = 0;
        quint32 rate = 0;
        quint32 sampleSize = 0;
        quint32 length = 0;
        qint64 frameDurationUs = 0;
        qint64 avgBytesPerSec = 0;
        qint64 frameCount = 0;
        qint64 bytesSoFar = 0;
        QByteArray extradata;   // avcC / hvcC / audio config
        QByteArray paramSets;
        int nalLengthSize = 4;
        bool annexB = false;
    };
    struct Entry {
        qint64 offset = 0;
        quint32 size = 0;
        int stream = -1;
        bool key = false;
        qint64 pts = 0;
    };

    bool parseHdrl(const QByteArray &data);
    bool parseStrl(const QByteArray &data, qint64 begin, qint64 end);
    bool parseIdx1(const QByteArray &data);
    void scanMovi(qint64 start, qint64 end);
    void assignTimestamps();
    void selectDefaultStreams();
    bool chunkIdFor(const QByteArray &chunk, int *streamIndex, bool *video) const;

    FileReader m_file;
    QVector<Stream> m_streams;
    QVector<Entry> m_index;
    QVector<int> m_videoKeys;
    int m_cursor = 0;
    qint64 m_moviListPos = -1;
    qint64 m_moviDataPos = -1;
    qint64 m_durationUs = 0;
    QString m_error;
    QMap<QString, QString> m_metadata;
    bool m_eof = false;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_AVI_DEMUXER_H
