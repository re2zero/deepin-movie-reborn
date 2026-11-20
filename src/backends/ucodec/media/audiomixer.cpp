// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audiomixer.h"

#include <QVector>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstring>

#include <samplerate.h>

namespace dmr {
namespace media {

namespace {
const int kOutRate = 48000;
}

AudioMixer::AudioMixer() = default;

AudioMixer::~AudioMixer()
{
    closeSource();
}

void AudioMixer::closeSource()
{
    if (m_src)
        src_delete(m_src);
    m_src = nullptr;
    m_inRate = 0;
    m_inChannels = 0;
}

void AudioMixer::setSpeed(double speed)
{
    if (speed < 0.25)
        speed = 0.25;
    if (speed > 4.0)
        speed = 4.0;
    m_speed = speed;
}

void AudioMixer::setVolume(int volume)
{
    m_volume = qBound(0, volume, 200);
}

void AudioMixer::setSoundMode(SoundMode mode)
{
    m_mode = mode;
}

void AudioMixer::reset()
{
    if (m_src)
        src_reset(m_src);
}

void AudioMixer::downmix(const float *src, int frames, int channels, float *stereo) const
{
    for (int i = 0; i < frames; ++i) {
        const float *s = src + i * channels;
        float l = 0.0f, r = 0.0f;
        if (channels == 1) {
            l = r = s[0];
        } else if (channels >= 2) {
            float fl = s[0], fr = s[1];
            float c = 0, lfe = 0, bl = 0, br = 0, sl = 0, sr = 0;
            if (channels >= 3)
                c = s[2];
            if (channels == 4) {
                bl = s[2];
                br = s[3];
            } else if (channels == 5) {
                bl = s[3];
                br = s[4];
            } else if (channels == 6) {
                lfe = s[3];
                bl = s[4];
                br = s[5];
            } else if (channels >= 7) {
                lfe = s[3];
                bl = s[4];
                br = s[5];
                sl = s[6];
                if (channels >= 8)
                    sr = s[7];
            }
            l = fl + 0.707f * c + 0.707f * bl + 0.707f * sl + 0.5f * lfe;
            r = fr + 0.707f * c + 0.707f * br + 0.707f * sr + 0.5f * lfe;
        }
        stereo[i * 2] = l;
        stereo[i * 2 + 1] = r;
    }
}

bool AudioMixer::process(const QByteArray &floatPcm, int sampleRate, int channels,
                         QByteArray &out)
{
    if (floatPcm.isEmpty() || sampleRate <= 0 || channels <= 0)
        return true;
    if (floatPcm.size() % (int(sizeof(float)) * channels) != 0)
        return false;
    const int frames = floatPcm.size() / (int(sizeof(float)) * channels);
    if (frames <= 0)
        return true;

    if (sampleRate != m_inRate || channels != m_inChannels) {
        closeSource();
        m_inRate = sampleRate;
        m_inChannels = channels;
    }
    if (!m_src) {
        m_srcError = 0;
        m_src = src_new(SRC_SINC_FASTEST, 2, &m_srcError);
        if (!m_src)
            return false;
    }

    QVector<float> stereo(frames * 2);
    downmix(reinterpret_cast<const float *>(floatPcm.constData()), frames, channels,
            stereo.data());

    const double ratio = (double(kOutRate) / double(sampleRate)) * m_speed;
    int outCap = int(std::ceil(double(frames) * ratio)) + 4096;
    if (outCap < 64)
        outCap = 64;
    QVector<float> converted(outCap * 2);

    SRC_DATA data;
    std::memset(&data, 0, sizeof(data));
    data.data_in = stereo.data();
    data.input_frames = frames;
    data.data_out = converted.data();
    data.output_frames = outCap;
    data.src_ratio = ratio;
    data.end_of_input = 0;
    int rc = src_process(m_src, &data);
    if (rc != 0)
        return false;

    const int outFrames = int(data.output_frames_gen);
    if (outFrames <= 0)
        return true;

    const int oldSize = out.size();
    out.resize(oldSize + outFrames * 2 * int(sizeof(qint16)));
    qint16 *dst = reinterpret_cast<qint16 *>(out.data() + oldSize);
    const float gain = float(m_volume) / 100.0f;
    for (int i = 0; i < outFrames; ++i) {
        float l = converted[i * 2] * gain;
        float r = converted[i * 2 + 1] * gain;
        if (m_mode == Left)
            r = 0.0f;
        else if (m_mode == Right)
            l = 0.0f;
        l = qBound(-1.0f, l, 1.0f);
        r = qBound(-1.0f, r, 1.0f);
        dst[i * 2] = qToLittleEndian<qint16>(qint16(l * 32767.0f));
        dst[i * 2 + 1] = qToLittleEndian<qint16>(qint16(r * 32767.0f));
    }
    return true;
}

} // namespace media
} // namespace dmr
