// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_AUDIO_DECODER_H
#define DMR_MEDIA_AUDIO_DECODER_H

#include "mediatypes.h"

#include <QByteArray>
#include <QString>

namespace dmr {
namespace media {

// Decodes one compressed audio stream to interleaved float32 PCM.
// Implementations dlopen their codec libraries on demand: no FFmpeg.
class AudioDecoder
{
public:
    virtual ~AudioDecoder() = default;

    virtual bool open(const AudioInfo &info, QString *error = nullptr) = 0;

    // Appends decoded samples (float32 interleaved) to pcm. Returns false on
    // a fatal decoder error. An empty result is valid (e.g. decoder priming).
    virtual bool decode(const QByteArray &packet, QByteArray &pcm, int *sampleRate,
                        int *channels) = 0;

    virtual void flush(QByteArray &pcm, int *sampleRate, int *channels)
    {
        Q_UNUSED(pcm)
        Q_UNUSED(sampleRate)
        Q_UNUSED(channels)
    }

    virtual int sampleRate() const = 0;
    virtual int channels() const = 0;

    // Optional channel permutation. order[wavChannel] is the index of that
    // channel in the interleaved decoder output. nullptr means the output is
    // already in WAV order (FL, FR, FC, LFE, BL, BR, ...). The returned array
    // has at least channels() entries and stays valid until the next decode().
    virtual const int *channelOrder() const { return nullptr; }

    static AudioDecoder *create(Codec codec);
    static bool isSupported(Codec codec);
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_AUDIO_DECODER_H
