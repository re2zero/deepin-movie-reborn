// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_TYPES_H
#define DMR_MEDIA_TYPES_H

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <cstdint>

namespace dmr {
namespace media {

// Codec identifiers. Values intentionally match FFmpeg's AVCodecID for the
// codecs the UI already knows about (utils::videoIndex2str/audioIndex2str),
// so MovieInfo keeps working without libav* headers.
enum class Codec : int {
    Unknown = -1,

    H264 = 27,
    HEVC = 173,

    MP2 = 0x15000,   // 86016
    MP3 = 0x15001,   // 86017
    AAC = 0x15002,   // 86018
    AC3 = 0x15003,   // 86019
    DTS = 0x15004,   // 86020
    VORBIS = 0x15005,// 86021
    FLAC = 0x1500C,  // 86028
    ALAC = 0x15010,  // 86032
    EAC3 = 0x15028,  // 86056
    OPUS = 0x1503C,  // 86076

    PCM_S16LE = 0x10000,
    PCM_S16BE = 0x10001,
    PCM_U16LE = 0x10002,
    PCM_U16BE = 0x10003,
    PCM_S8 = 0x10004,
    PCM_U8 = 0x10005,
    PCM_MULAW = 0x10006,
    PCM_ALAW = 0x10007,
    PCM_S32LE = 0x10008,
    PCM_S32BE = 0x10009,
    PCM_U32LE = 0x1000A,
    PCM_U32BE = 0x1000B,
    PCM_S24LE = 0x1000C,
    PCM_S24BE = 0x1000D,
    PCM_U24LE = 0x1000E,
    PCM_U24BE = 0x1000F,
    PCM_S24DAUD = 0x10010,
    PCM_F32LE = 0x10016,
    PCM_F32BE = 0x10017,
    PCM_F64LE = 0x10018,
    PCM_F64BE = 0x10019,
};

enum class ColorSpace {
    BT601,
    BT709,
    BT2020,
};

struct VideoInfo {
    Codec codec = Codec::Unknown;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    int nalLengthSize = 4;      // AVC/HEVC length-prefixed NAL units
    QByteArray extradata;       // avcC / hvcC payload (not the box header)
    int rotation = 0;           // 0/90/180/270 clockwise
    ColorSpace color = ColorSpace::BT709;
    bool fullRange = false;
    qint64 bitrate = 0;
    QString codecName;
};

struct AudioInfo {
    Codec codec = Codec::Unknown;
    int sampleRate = 0;
    int channels = 0;
    int bitsPerSample = 0;
    int channelMask = 0;
    QByteArray extradata;       // AudioSpecificConfig / OpusHead / STREAMINFO / ...
    qint64 bitrate = 0;
    QString codecName;
};

struct SubtitleInfo {
    Codec codec = Codec::Unknown;  // Unknown: text (SRT/ASS), no bitmap support
    QByteArray extradata;
    QString format;                // "srt", "ass", "tx3g", "webvtt"
};

struct StreamInfo {
    enum Type { Video = 0, Audio = 1, Subtitle = 2 };

    Type type = Video;
    int index = -1;              // demuxer stream id
    VideoInfo video;
    AudioInfo audio;
    SubtitleInfo subtitle;
    QString language;
    QString title;
    qint64 bitrate = 0;
    bool defaultStream = true;
};

struct Packet {
    int stream = -1;
    qint64 pts = 0;              // microseconds
    qint64 dts = 0;              // microseconds
    qint64 duration = 0;         // microseconds (0 if unknown)
    bool key = false;
    QByteArray data;
};

inline bool isVideoCodec(Codec c)
{
    return c == Codec::H264 || c == Codec::HEVC;
}

inline bool isPcmCodec(Codec c)
{
    return static_cast<int>(c) >= 0x10000 && static_cast<int>(c) < 0x15000;
}

inline const char *codecName(Codec c)
{
    switch (c) {
    case Codec::H264: return "h264";
    case Codec::HEVC: return "hevc";
    case Codec::MP2: return "mp2";
    case Codec::MP3: return "mp3";
    case Codec::AAC: return "aac";
    case Codec::AC3: return "ac3";
    case Codec::DTS: return "dts";
    case Codec::VORBIS: return "vorbis";
    case Codec::FLAC: return "flac";
    case Codec::ALAC: return "alac";
    case Codec::EAC3: return "eac3";
    case Codec::OPUS: return "opus";
    default:
        if (isPcmCodec(c))
            return "pcm";
        return "unknown";
    }
}

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_TYPES_H
