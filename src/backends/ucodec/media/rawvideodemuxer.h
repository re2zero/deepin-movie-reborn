// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_RAW_VIDEO_DEMUXER_H
#define DMR_MEDIA_RAW_VIDEO_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QByteArray>
#include <QVector>

namespace dmr {
namespace media {

// Detects the codec of an Annex-B elementary stream from its parameter sets.
// The path suffix (h264/avc, h265/hevc) is used only when the header does not
// contain a parseable SPS.
Codec detectRawVideoCodec(const QByteArray &head, const QString &path = QString());

// Raw H.264 / HEVC Annex-B streams. The whole file is scanned once to index
// access units, so seeking can restart at the preceding IDR/IRAP frame.
// Timestamps come from the SPS VUI timing info; streams without it use 25 fps,
// matching ffplay's default for elementary video streams.
class RawVideoDemuxer : public MediaSource
{
public:
    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override { return m_streams; }
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override
    {
        return m_codec == Codec::HEVC ? QStringLiteral("raw HEVC")
                                      : QStringLiteral("raw H.264");
    }
    bool isRaw() const override { return true; }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct AccessUnit {
        qint64 offset = 0;
        qint64 ptsUs = 0;
        qint64 durationUs = 0;
        int size = 0;
        bool key = false;
    };

    bool buildIndex(const QString &path);

    FileReader m_file;
    QList<StreamInfo> m_streams;
    QVector<AccessUnit> m_units;
    QByteArray m_paramData; // Annex-B VPS/SPS/PPS, prepended to keyframes
    Codec m_codec = Codec::H264;
    double m_fps = 25.0;
    qint64 m_durationUs = 0;
    int m_cursor = 0;
    int m_streamIndex = 0;
    QString m_error;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_RAW_VIDEO_DEMUXER_H
