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
    // Keep this in sync with UcodecProxy::setPlaySpeed(); otherwise the clock
    // and the resampler disagree at the low end of the range.
    if (speed < 0.1)
        speed = 0.1;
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

void AudioMixer::downmix(const float *src, int frames, int channels,
                         const int *channelOrder, float *stereo) const
{
    // The mixer consumes WAV channel order:
    //   1: FC
    //   2: FL, FR
    //   3: FL, FR, FC
    //   4: FL, FR, BL, BR
    //   5: FL, FR, FC, BL, BR
    //   6: FL, FR, FC, LFE, BL, BR
    //   7: FL, FR, FC, LFE, BC, SL, SR (6.1)
    //   8: FL, FR, FC, LFE, BL, BR, SL, SR (7.1)
    // channelOrder remaps decoders that emit another order (AAC/Vorbis/Opus).
    for (int i = 0; i < frames; ++i) {
        const float *s = src + i * channels;
        auto ch = [s, channels, channelOrder](int index) -> float {
            const int srcIndex = channelOrder ? channelOrder[index] : index;
            return (srcIndex >= 0 && srcIndex < channels) ? s[srcIndex] : 0.0f;
        };

        float l = 0.0f, r = 0.0f;
        float fl = 0.0f, fr = 0.0f, c = 0.0f, lfe = 0.0f;
        float bl = 0.0f, br = 0.0f, sl = 0.0f, sr = 0.0f, bc = 0.0f;

        switch (channels) {
        case 1:
            fl = fr = ch(0);
            break;
        case 2:
            fl = ch(0);
            fr = ch(1);
            break;
        case 3:
            fl = ch(0);
            fr = ch(1);
            c = ch(2);
            break;
        case 4:
            fl = ch(0);
            fr = ch(1);
            bl = ch(2);
            br = ch(3);
            break;
        case 5:
            fl = ch(0);
            fr = ch(1);
            c = ch(2);
            bl = ch(3);
            br = ch(4);
            break;
        case 6:
            fl = ch(0);
            fr = ch(1);
            c = ch(2);
            lfe = ch(3);
            bl = ch(4);
            br = ch(5);
            break;
        case 7:
            fl = ch(0);
            fr = ch(1);
            c = ch(2);
            lfe = ch(3);
            bc = ch(4);
            sl = ch(5);
            sr = ch(6);
            break;
        default: // 8 or more: ignore channels beyond 7.1
            fl = ch(0);
            fr = ch(1);
            c = ch(2);
            lfe = ch(3);
            bl = ch(4);
            br = ch(5);
            sl = ch(6);
            sr = ch(7);
            break;
        }

        l = fl + 0.707f * c + 0.707f * bl + 0.707f * sl + 0.707f * bc + 0.5f * lfe;
        r = fr + 0.707f * c + 0.707f * br + 0.707f * sr + 0.707f * bc + 0.5f * lfe;
        stereo[i * 2] = l;
        stereo[i * 2 + 1] = r;
    }
}

bool AudioMixer::process(const QByteArray &floatPcm, int sampleRate, int channels,
                         QByteArray &out, const int *channelOrder)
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
            channelOrder, stereo.data());

    // src_ratio is output/input frames. Playback at speed S must consume S
    // input seconds per wall-clock second, so the output frame count is
    // divided by the speed, not multiplied by it.
    const double ratio = (double(kOutRate) / double(sampleRate)) / m_speed;
    const bool bypass = qFuzzyCompare(ratio, 1.0) &&
            sampleRate == kOutRate && qFuzzyCompare(m_speed, 1.0);

    const float *samples = stereo.constData();
    int outFrames = frames;
    QVector<float> converted;

    if (!bypass) {
        if (!m_src) {
            m_srcError = 0;
            m_src = src_new(SRC_SINC_FASTEST, 2, &m_srcError);
            if (!m_src)
                return false;
        }

        int outCap = int(std::ceil(double(frames) * ratio)) + 4096;
        if (outCap < 64)
            outCap = 64;
        converted.resize(outCap * 2);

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

        outFrames = int(data.output_frames_gen);
        samples = converted.constData();
    }

    if (outFrames <= 0)
        return true;

    const int oldSize = out.size();
    out.resize(oldSize + outFrames * 2 * int(sizeof(qint16)));
    qint16 *dst = reinterpret_cast<qint16 *>(out.data() + oldSize);
    const float gain = float(m_volume) / 100.0f;
    for (int i = 0; i < outFrames; ++i) {
        float l = samples[i * 2] * gain;
        float r = samples[i * 2 + 1] * gain;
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
