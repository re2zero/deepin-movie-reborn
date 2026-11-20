// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_AUDIO_OUTPUT_H
#define DMR_MEDIA_AUDIO_OUTPUT_H

#include <QByteArray>
#include <QMutex>

typedef struct pa_simple pa_simple;

namespace dmr {
namespace media {

// PulseAudio output with a media clock. Falls back to a silent, wall-clock
// paced sink when no PulseAudio server is available.
class AudioOutput
{
public:
    AudioOutput();
    ~AudioOutput();

    bool open(int sampleRate = 48000, int channels = 2);
    void close();
    bool isOpen() const { return m_open; }
    bool isSilent() const { return m_silent; }

    // Blocking write of S16LE stereo samples. mediaEndUs is the media
    // timestamp just after the last sample in the buffer.
    bool write(const QByteArray &s16, qint64 mediaEndUs, double speed);

    void flush(qint64 mediaUs);
    void reset(qint64 mediaUs);

    // Current media clock position in microseconds.
    qint64 clockUs() const;

    // Media timestamp of the end of the last buffer handed to the sink.
    qint64 writtenEndUs() const;

private:
    pa_simple *m_pa = nullptr;
    bool m_open = false;
    bool m_silent = false;
    int m_rate = 48000;
    int m_channels = 2;
    mutable QMutex m_lock;
    qint64 m_mediaUs = 0;
    qint64 m_writtenFrames = 0;
    double m_speed = 1.0;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_AUDIO_OUTPUT_H
