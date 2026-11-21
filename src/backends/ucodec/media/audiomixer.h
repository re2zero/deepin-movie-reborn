// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_AUDIO_MIXER_H
#define DMR_MEDIA_AUDIO_MIXER_H

#include <QByteArray>

struct SRC_STATE_tag;

namespace dmr {
namespace media {

// Converts decoded float PCM (any rate/channel count) to 48 kHz stereo
// signed 16-bit, applying playback speed, volume and the left/right sound
// mode. Uses libsamplerate for rate conversion.
class AudioMixer
{
public:
    enum SoundMode { Stereo = 0, Left = 1, Right = 2 };

    AudioMixer();
    ~AudioMixer();

    void setSpeed(double speed);
    void setVolume(int volume);          // 0..200, 100 = normal
    void setSoundMode(SoundMode mode);
    void reset();

    // Appends S16LE 48 kHz stereo samples to out. channelOrder optionally maps
    // WAV channel indices to the decoder's native interleaved order.
    bool process(const QByteArray &floatPcm, int sampleRate, int channels,
                 QByteArray &out, const int *channelOrder = nullptr);

private:
    void closeSource();
    void downmix(const float *src, int frames, int channels, const int *channelOrder,
                 float *stereo) const;

    SRC_STATE_tag *m_src = nullptr;
    int m_inRate = 0;
    int m_inChannels = 0;
    double m_speed = 1.0;
    int m_volume = 100;
    SoundMode m_mode = Stereo;
    int m_srcError = 0;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_AUDIO_MIXER_H
