// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_SOURCE_H
#define DMR_MEDIA_SOURCE_H

#include "mediatypes.h"

#include <QString>

namespace dmr {
namespace media {

// Demuxer interface. All timestamps are microseconds, stream indices are
// private to the demuxer and stable for the lifetime of the object.
class MediaSource
{
public:
    virtual ~MediaSource() = default;

    virtual bool open(const QString &path, QString *error = nullptr) = 0;
    virtual QList<StreamInfo> streams() const = 0;
    virtual qint64 durationUs() const = 0;
    virtual QString formatName() const = 0;
    virtual QMap<QString, QString> metadata() const { return QMap<QString, QString>(); }
    virtual bool isRaw() const { return false; }

    // Reads the next packet in interleaved (dts) order. Returns false at EOF
    // or on unrecoverable parse error (check lastError()).
    virtual bool readPacket(Packet &packet) = 0;

    // Seeks so the next packets cover targetUs. Video decoders restart from
    // the preceding keyframe. Returns false if target is out of range.
    virtual bool seek(qint64 targetUs) = 0;

    virtual QString lastError() const { return QString(); }

    int videoStream() const { return m_videoStream; }
    int audioStream() const { return m_audioStream; }
    int subtitleStream() const { return m_subtitleStream; }

    // Chooses the stream used by readPacket(); -1 disables that kind.
    // Demuxers read every stream but callers usually keep one of each.
    virtual void selectStreams(int videoIndex, int audioIndex, int subtitleIndex)
    {
        m_videoStream = videoIndex;
        m_audioStream = audioIndex;
        m_subtitleStream = subtitleIndex;
    }

    // True when the source only contains audio (no video stream).
    bool isAudioOnly() const { return m_videoStream < 0; }

protected:
    int m_videoStream = -1;
    int m_audioStream = -1;
    int m_subtitleStream = -1;
};

// Content based factory. Returns nullptr and sets *error on failure.
MediaSource *createMediaSource(const QString &path, QString *error = nullptr);

// Sniffing helper exposed for the file filter and tests.
QString sniffFormatName(const QString &path);

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_SOURCE_H
