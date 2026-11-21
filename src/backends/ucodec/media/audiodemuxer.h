// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_AUDIO_DEMUXER_H
#define DMR_MEDIA_AUDIO_DEMUXER_H

#include "bytes.h"
#include "mediasource.h"

#include <QByteArray>
#include <QVector>

namespace dmr {
namespace media {

// WAV / RIFF (PCM, IEEE float, A-law, mu-law).
class WavDemuxer : public MediaSource
{
public:
    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override { return m_streams; }
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("WAV"); }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    FileReader m_file;
    QList<StreamInfo> m_streams;
    qint64 m_dataStart = 0;
    qint64 m_dataSize = 0;
    qint64 m_durationUs = 0;
    qint64 m_position = 0;
    qint64 m_framesRead = 0;
    int m_rate = 0;
    int m_channels = 0;
    int m_blockAlign = 0;
    int m_byteRate = 0;
    int m_streamIndex = 0;
    QString m_error;
};

// MPEG audio (MP1/MP2/MP3) with ID3v2/ID3v1 skipping and a frame index.
class Mp3Demuxer : public MediaSource
{
public:
    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override { return m_streams; }
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("MPEG audio"); }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Frame {
        qint64 offset = 0;
        qint64 ptsUs = 0;
        qint64 durationUs = 0;
        int size = 0;
    };

    FileReader m_file;
    QList<StreamInfo> m_streams;
    QVector<Frame> m_frames;
    qint64 m_durationUs = 0;
    int m_cursor = 0;
    int m_streamIndex = 0;
    QString m_error;
};

// Raw ADTS AAC / AC-3 / DTS elementary streams with a frame index.
class ElementaryAudioDemuxer : public MediaSource
{
public:
    enum Kind {
        Adts, // AAC with ADTS headers
        Ac3,  // AC-3 syncframes
        Dts,  // DTS core syncframes (16-bit big/little endian)
    };

    explicit ElementaryAudioDemuxer(Kind kind) : m_kind(kind) {}

    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override { return m_streams; }
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override
    {
        return m_kind == Adts ? QStringLiteral("AAC (ADTS)")
                : m_kind == Ac3 ? QStringLiteral("AC-3")
                                : QStringLiteral("DTS");
    }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Frame {
        qint64 offset = 0;
        qint64 ptsUs = 0;
        qint64 durationUs = 0;
        int size = 0;
    };

    FileReader m_file;
    QList<StreamInfo> m_streams;
    QVector<Frame> m_frames;
    Kind m_kind = Adts;
    qint64 m_durationUs = 0;
    int m_cursor = 0;
    int m_streamIndex = 0;
    QString m_error;
};

// Native FLAC: STREAMINFO plus a frame index for accurate seeking.
class FlacDemuxer : public MediaSource
{
public:
    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override { return m_streams; }
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("FLAC"); }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Frame {
        qint64 offset = 0;
        qint64 ptsUs = 0;
        qint64 durationUs = 0;
        int size = 0;
    };

    FileReader m_file;
    QList<StreamInfo> m_streams;
    QVector<Frame> m_frames;
    qint64 m_durationUs = 0;
    int m_cursor = 0;
    int m_streamIndex = 0;
    QString m_error;
};

// Ogg (Vorbis / Opus) with page-level seeking.
class OggDemuxer : public MediaSource
{
public:
    bool open(const QString &path, QString *error = nullptr) override;
    QList<StreamInfo> streams() const override { return m_streams; }
    qint64 durationUs() const override { return m_durationUs; }
    QString formatName() const override { return QStringLiteral("Ogg"); }
    bool readPacket(Packet &packet) override;
    bool seek(qint64 targetUs) override;
    QString lastError() const override { return m_error; }

private:
    struct Page {
        qint64 offset = 0;
        qint64 granule = -1;
        int headerSize = 0;
        int bodySize = 0;
        int segments = 0;
        bool continued = false;
    };

    struct PageHeader {
        qint64 offset = 0;
        qint64 nextOffset = 0;
        qint64 granule = -1;
        quint32 serial = 0;
        quint32 sequence = 0;
        quint8 headerType = 0;
        int segments = 0;
        int headerSize = 0;
        int bodySize = 0;
    };

    bool readPageHeader(qint64 offset, PageHeader *header);
    bool readPageBody(const Page &page, QByteArray *body);
    bool loadPage(int index, QByteArray *body);
    qint64 granuleToUs(qint64 granule) const;
    void buildExtradata(const QVector<QByteArray> &headers);
    void queuePagePackets(const QByteArray &body, const Page &page);

    FileReader m_file;
    QList<StreamInfo> m_streams;
    QVector<Page> m_pages;
    QVector<Packet> m_pending;
    QByteArray m_partial;
    qint64 m_durationUs = 0;
    qint64 m_nextPtsUs = 0;
    qint64 m_fileSize = 0;
    quint32 m_serial = 0;
    int m_codec = -1;
    int m_rate = 48000;
    int m_channels = 2;
    int m_preSkip = 0;
    int m_pageCursor = 0;
    int m_headerPackets = 0;
    int m_headerCount = 0;
    int m_headerPages = 0;
    int m_streamIndex = 0;
    QString m_error;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_AUDIO_DEMUXER_H
