// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audiooutput.h"

#include <QMutexLocker>
#include <QThread>
#include <QtGlobal>

#include <pulse/error.h>
#include <pulse/simple.h>

namespace dmr {
namespace media {

AudioOutput::AudioOutput() = default;

AudioOutput::~AudioOutput()
{
    close();
}

bool AudioOutput::open(int sampleRate, int channels)
{
    close();
    m_rate = sampleRate > 0 ? sampleRate : 48000;
    m_channels = channels > 0 ? channels : 2;
    m_open = true;

    pa_sample_spec spec;
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = quint32(m_rate);
    spec.channels = quint8(m_channels);

    // Keep the sink buffer short: seek/pause must take effect immediately and
    // the media clock must not lag seconds behind the picture.
    pa_buffer_attr attr;
    attr.maxlength = uint32_t(-1);
    attr.tlength = pa_usec_to_bytes(200000, &spec);
    attr.prebuf = pa_usec_to_bytes(100000, &spec);
    attr.minreq = pa_usec_to_bytes(20000, &spec);
    attr.fragsize = uint32_t(-1);

    int error = 0;
    m_pa = pa_simple_new(nullptr, "deepin-movie", PA_STREAM_PLAYBACK, nullptr, "playback",
                         &spec, nullptr, &attr, &error);
    if (!m_pa) {
        qWarning("AudioOutput: PulseAudio unavailable (%s), using silent clock",
                 pa_strerror(error));
        m_silent = true;
    } else {
        m_silent = false;
    }
    return true;
}

void AudioOutput::close()
{
    QMutexLocker lock(&m_lock);
    if (m_pa) {
        pa_simple_free(m_pa);
        m_pa = nullptr;
    }
    m_open = false;
    m_silent = false;
    m_writtenFrames = 0;
}

bool AudioOutput::write(const QByteArray &s16, qint64 mediaEndUs, double speed)
{
    if (!m_open || s16.isEmpty())
        return true;
    const int frameBytes = int(sizeof(qint16)) * m_channels;
    if (frameBytes <= 0 || s16.size() % frameBytes != 0)
        return false;
    const qint64 frames = s16.size() / frameBytes;

    if (m_silent) {
        // No sink: pace at the output rate so video sync still works.
        const qint64 sleepUs = frames * 1000000LL / qMax(1, m_rate);
        if (speed > 0.01)
            QThread::usleep(static_cast<unsigned long>(sleepUs));
    } else {
        int error = 0;
        if (pa_simple_write(m_pa, s16.constData(), size_t(s16.size()), &error) < 0) {
            qWarning("AudioOutput: write failed (%s), switching to silent clock",
                     pa_strerror(error));
            pa_simple_free(m_pa);
            m_pa = nullptr;
            m_silent = true;
        }
    }

    QMutexLocker lock(&m_lock);
    m_mediaUs = mediaEndUs;
    m_writtenFrames += frames;
    m_speed = speed > 0.01 ? speed : 1.0;
    return true;
}

void AudioOutput::flush(qint64 mediaUs)
{
    QMutexLocker lock(&m_lock);
    if (m_pa)
        pa_simple_flush(m_pa, nullptr);
    m_mediaUs = mediaUs;
    m_writtenFrames = 0;
}

void AudioOutput::reset(qint64 mediaUs)
{
    flush(mediaUs);
}

qint64 AudioOutput::clockUs() const
{
    QMutexLocker lock(&m_lock);
    qint64 base = m_mediaUs;
    double speed = m_speed;
    if (m_pa && !m_silent) {
        int error = 0;
        pa_usec_t latency = pa_simple_get_latency(m_pa, &error);
        if (error == 0)
            base -= qint64(double(latency) * speed);
    }
    return qMax<qint64>(0, base);
}

qint64 AudioOutput::writtenEndUs() const
{
    QMutexLocker lock(&m_lock);
    return m_mediaUs;
}

} // namespace media
} // namespace dmr
