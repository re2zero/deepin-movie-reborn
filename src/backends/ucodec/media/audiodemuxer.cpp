// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audiodemuxer.h"

#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dmr {
namespace media {

namespace {

quint16 le16(const uchar *p)
{
    return quint16(quint16(p[0]) | (quint16(p[1]) << 8));
}

quint32 le32(const uchar *p)
{
    return quint32(quint32(p[0]) | (quint32(p[1]) << 8) |
                   (quint32(p[2]) << 16) | (quint32(p[3]) << 24));
}

quint64 le64(const uchar *p)
{
    return quint64(le32(p)) | (quint64(le32(p + 4)) << 32);
}

quint16 be16(const uchar *p)
{
    return quint16((quint16(p[0]) << 8) | quint16(p[1]));
}

quint64 be64(const uchar *p)
{
    quint64 value = 0;
    for (int i = 0; i < 8; ++i)
        value = (value << 8) | quint64(p[i]);
    return value;
}

bool fourcc(const QByteArray &data, int offset, const char *tag)
{
    return offset >= 0 && offset + 4 <= data.size() &&
           std::memcmp(data.constData() + offset, tag, 4) == 0;
}

qint64 usFromFrames(qint64 frames, int rate)
{
    if (frames <= 0 || rate <= 0)
        return 0;
    return qint64(double(frames) * 1000000.0 / double(rate));
}

// ---------------------------------------------------------------------------
// WAV
// ---------------------------------------------------------------------------

} // namespace

bool WavDemuxer::open(const QString &path, QString *error)
{
    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }

    const qint64 fileSize = m_file.size();
    QByteArray header = m_file.readAt(0, 12);
    if (header.size() < 12 || !fourcc(header, 0, "RIFF") || !fourcc(header, 8, "WAVE")) {
        m_error = QStringLiteral("not a WAV file");
        if (error)
            *error = m_error;
        return false;
    }

    quint16 formatTag = 0;
    quint16 channels = 0;
    quint16 bitsPerSample = 0;
    quint16 blockAlign = 0;
    quint32 sampleRate = 0;
    quint32 byteRate = 0;
    bool haveFmt = false;

    qint64 pos = 12;
    while (pos + 8 <= fileSize) {
        const QByteArray chunkHeader = m_file.readAt(pos, 8);
        if (chunkHeader.size() < 8)
            break;
        const quint32 chunkSize = le32(reinterpret_cast<const uchar *>(chunkHeader.constData()) + 4);
        const qint64 payload = pos + 8;
        if (fourcc(chunkHeader, 0, "fmt ")) {
            const int want = int(qMin<qint64>(chunkSize, 64));
            const QByteArray fmt = m_file.readAt(payload, want);
            if (fmt.size() >= 16) {
                const uchar *p = reinterpret_cast<const uchar *>(fmt.constData());
                formatTag = le16(p);
                channels = le16(p + 2);
                sampleRate = le32(p + 4);
                byteRate = le32(p + 8);
                blockAlign = le16(p + 12);
                bitsPerSample = le16(p + 14);
                if (formatTag == 0xFFFE && fmt.size() >= 40) {
                    // WAVE_FORMAT_EXTENSIBLE: the real tag is the low word of
                    // the SubFormat GUID.
                    formatTag = le16(p + 24);
                }
                haveFmt = true;
            }
        } else if (fourcc(chunkHeader, 0, "data")) {
            m_dataStart = payload;
            qint64 size = chunkSize;
            if (size <= 0 || payload + size > fileSize)
                size = fileSize - payload;
            m_dataSize = qMax<qint64>(0, size);
            if (haveFmt)
                break;
        }
        pos = payload + chunkSize + (chunkSize & 1);
    }

    if (!haveFmt || sampleRate == 0 || channels == 0) {
        m_error = QStringLiteral("WAV: missing or invalid fmt/data chunk");
        if (error)
            *error = m_error;
        return false;
    }
    if (m_dataSize <= 0) {
        m_error = QStringLiteral("WAV: empty data chunk");
        if (error)
            *error = m_error;
        return false;
    }
    if (blockAlign <= 0)
        blockAlign = quint16((bitsPerSample + 7) / 8) * channels;
    if (blockAlign <= 0 || byteRate == 0)
        byteRate = sampleRate * quint32(blockAlign);
    if (byteRate == 0) {
        m_error = QStringLiteral("WAV: invalid byte rate");
        if (error)
            *error = m_error;
        return false;
    }

    Codec codec = Codec::Unknown;
    switch (formatTag) {
    case 1: // PCM
        switch (bitsPerSample) {
        case 8: codec = Codec::PCM_U8; break;
        case 16: codec = Codec::PCM_S16LE; break;
        case 24: codec = Codec::PCM_S24LE; break;
        case 32: codec = Codec::PCM_S32LE; break;
        default: break;
        }
        break;
    case 3: // IEEE float
        if (bitsPerSample == 32)
            codec = Codec::PCM_F32LE;
        else if (bitsPerSample == 64)
            codec = Codec::PCM_F64LE;
        break;
    case 6: codec = Codec::PCM_ALAW; break;
    case 7: codec = Codec::PCM_MULAW; break;
    default:
        break;
    }
    if (codec == Codec::Unknown) {
        m_error = QStringLiteral("WAV: unsupported format tag %1 / %2 bit")
                .arg(formatTag).arg(bitsPerSample);
        if (error)
            *error = m_error;
        return false;
    }

    m_rate = int(sampleRate);
    m_channels = int(channels);
    m_blockAlign = int(blockAlign);
    m_byteRate = int(byteRate);
    m_durationUs = usFromFrames(m_dataSize / m_blockAlign, m_rate);

    StreamInfo stream;
    stream.type = StreamInfo::Audio;
    stream.index = 0;
    stream.audio.codec = codec;
    stream.audio.sampleRate = m_rate;
    stream.audio.channels = m_channels;
    stream.audio.bitsPerSample = int(bitsPerSample);
    stream.audio.bitrate = qint64(byteRate) * 8;
    stream.audio.codecName = QString::fromLatin1(codecName(codec));
    m_streams.append(stream);
    m_streamIndex = 0;
    m_position = m_dataStart;
    m_framesRead = 0;
    selectStreams(-1, 0, -1);
    return true;
}

bool WavDemuxer::readPacket(Packet &packet)
{
    const qint64 remaining = m_dataStart + m_dataSize - m_position;
    if (remaining <= 0)
        return false;

    // Keep packets around 100 ms so seeks stay responsive and the audio
    // thread does not buffer huge chunks.
    const qint64 framesPerPacket = qMax<qint64>(1, m_rate / 10);
    const qint64 bytes = qMin(remaining, framesPerPacket * m_blockAlign);
    QByteArray data = m_file.readAt(m_position, bytes);
    const int frames = data.size() / m_blockAlign;
    if (frames <= 0)
        return false;

    packet.stream = m_streamIndex;
    packet.pts = usFromFrames(m_framesRead, m_rate);
    packet.dts = packet.pts;
    packet.duration = usFromFrames(frames, m_rate);
    packet.key = true;
    packet.data = data.left(frames * m_blockAlign);

    m_position += qint64(frames) * m_blockAlign;
    m_framesRead += frames;
    return true;
}

bool WavDemuxer::seek(qint64 targetUs)
{
    const qint64 totalFrames = m_dataSize / m_blockAlign;
    qint64 frame = qint64(double(qMax<qint64>(0, targetUs)) * m_rate / 1000000.0);
    frame = qBound<qint64>(0, frame, totalFrames);
    m_framesRead = frame;
    m_position = m_dataStart + frame * m_blockAlign;
    return true;
}

// ---------------------------------------------------------------------------
// MPEG audio (MP1/MP2/MP3)
// ---------------------------------------------------------------------------

namespace {

struct Mp3Header {
    int version = 0;   // 1, 2 or 25 (2.5)
    int layer = 0;     // 1, 2 or 3
    int bitrate = 0;   // bits/s
    int rate = 0;      // Hz
    int samples = 0;   // per frame
    int frameSize = 0; // bytes
    int channels = 2;
};

bool parseMp3Header(const uchar *h, int avail, Mp3Header *out)
{
    if (avail < 4 || h[0] != 0xFF || (h[1] & 0xE0) != 0xE0)
        return false;

    const int versionBits = (h[1] >> 3) & 0x03;
    const int layerBits = (h[1] >> 1) & 0x03;
    if (versionBits == 1 || layerBits == 0)
        return false;

    const int bitrateIndex = (h[2] >> 4) & 0x0F;
    const int rateIndex = (h[2] >> 2) & 0x03;
    if (bitrateIndex == 0 || bitrateIndex == 15 || rateIndex == 3)
        return false;

    int version = 0;
    if (versionBits == 3)
        version = 1;
    else if (versionBits == 2)
        version = 2;
    else
        version = 25;

    int layer = 4 - layerBits; // 1 -> III, 2 -> II, 3 -> I
    if (layer < 1 || layer > 3)
        return false;

    static const int bitratesV1[16] = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0
    };
    static const int bitratesV1L2[16] = {
        0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0
    };
    static const int bitratesV1L1[16] = {
        0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0
    };
    static const int bitratesV2[16] = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
    };
    static const int bitratesV2L1[16] = {
        0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0
    };

    int bitrateKbps = 0;
    if (version == 1) {
        if (layer == 1)
            bitrateKbps = bitratesV1L1[bitrateIndex];
        else if (layer == 2)
            bitrateKbps = bitratesV1L2[bitrateIndex];
        else
            bitrateKbps = bitratesV1[bitrateIndex];
    } else {
        if (layer == 1)
            bitrateKbps = bitratesV2L1[bitrateIndex];
        else
            bitrateKbps = bitratesV2[bitrateIndex];
    }
    if (bitrateKbps <= 0)
        return false;

    static const int ratesV1[4] = {44100, 48000, 32000, 0};
    static const int ratesV2[4] = {22050, 24000, 16000, 0};
    static const int ratesV25[4] = {11025, 12000, 8000, 0};
    int rate = 0;
    if (version == 1)
        rate = ratesV1[rateIndex];
    else if (version == 2)
        rate = ratesV2[rateIndex];
    else
        rate = ratesV25[rateIndex];
    if (rate <= 0)
        return false;

    int samples = 0;
    if (layer == 1)
        samples = 384;
    else if (layer == 2)
        samples = 1152;
    else
        samples = (version == 1) ? 1152 : 576;

    const int padding = (h[2] >> 1) & 0x01;
    int frameSize = 0;
    if (layer == 1)
        frameSize = (12 * bitrateKbps * 1000 / rate + padding) * 4;
    else if (layer == 3 && version != 1)
        frameSize = 72 * bitrateKbps * 1000 / rate + padding;
    else
        frameSize = 144 * bitrateKbps * 1000 / rate + padding;
    if (frameSize < 4)
        return false;

    out->version = version;
    out->layer = layer;
    out->bitrate = bitrateKbps * 1000;
    out->rate = rate;
    out->samples = samples;
    out->frameSize = frameSize;
    out->channels = (((h[3] >> 6) & 0x03) == 3) ? 1 : 2;
    return true;
}

qint64 skipId3v2(FileReader &file, qint64 fileSize)
{
    const QByteArray header = file.readAt(0, 10);
    if (header.size() < 10 || !fourcc(header, 0, "ID3"))
        return 0;
    const uchar *p = reinterpret_cast<const uchar *>(header.constData());
    if (p[3] == 0xFF || p[4] == 0xFF)
        return 0;
    qint64 size = (qint64(p[6] & 0x7F) << 21) | (qint64(p[7] & 0x7F) << 14) |
                  (qint64(p[8] & 0x7F) << 7) | qint64(p[9] & 0x7F);
    size += 10;
    if (p[5] & 0x10) // footer
        size += 10;
    return qBound<qint64>(0, size, fileSize);
}

} // namespace

bool Mp3Demuxer::open(const QString &path, QString *error)
{
    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }

    const qint64 fileSize = m_file.size();
    const qint64 audioStart = skipId3v2(m_file, fileSize);
    qint64 audioEnd = fileSize;
    if (fileSize >= 128) {
        const QByteArray tail = m_file.readAt(fileSize - 128, 3);
        if (tail == "TAG")
            audioEnd -= 128;
    }
    if (audioStart >= audioEnd) {
        m_error = QStringLiteral("MPEG audio: empty stream");
        if (error)
            *error = m_error;
        return false;
    }

    QByteArray buffer;
    qint64 bufferStart = -1;
    qint64 pos = audioStart;
    qint64 ptsUs = 0;
    int firstRate = 0;
    int firstChannels = 0;
    int firstBitrate = 0;
    bool first = true;

    while (pos + 4 <= audioEnd) {
        if (bufferStart < 0 || pos < bufferStart ||
                pos + 4 > bufferStart + buffer.size()) {
            bufferStart = pos;
            buffer = m_file.readAt(pos, 1 << 20);
            if (buffer.size() < 4)
                break;
        }
        const uchar *p = reinterpret_cast<const uchar *>(buffer.constData()) +
                         (pos - bufferStart);
        Mp3Header header;
        if (!parseMp3Header(p, 4, &header) || pos + header.frameSize > audioEnd) {
            ++pos;
            continue;
        }

        if (first) {
            firstRate = header.rate;
            firstChannels = header.channels;
            firstBitrate = header.bitrate;
            // A Xing/Info frame is metadata, not audio. Detect it so the
            // decoder does not emit a leading silent frame and the frame
            // count excludes it.
            const int sideInfo = (header.version == 1)
                    ? (header.channels == 1 ? 17 : 32)
                    : (header.channels == 1 ? 9 : 17);
            const QByteArray tag = m_file.readAt(pos + 4 + sideInfo, 4);
            const bool metadataFrame = (tag == "Xing" || tag == "Info" ||
                                        m_file.readAt(pos + 36, 4) == "VBRI");
            first = false;
            if (metadataFrame) {
                pos += header.frameSize;
                continue;
            }
        }

        Frame frame;
        frame.offset = pos;
        frame.ptsUs = ptsUs;
        frame.durationUs = usFromFrames(header.samples, header.rate);
        frame.size = header.frameSize;
        m_frames.append(frame);
        ptsUs += frame.durationUs;
        pos += header.frameSize;
    }

    if (m_frames.isEmpty() || firstRate <= 0) {
        m_error = QStringLiteral("MPEG audio: no frames found");
        if (error)
            *error = m_error;
        return false;
    }

    m_durationUs = ptsUs;

    StreamInfo stream;
    stream.type = StreamInfo::Audio;
    stream.index = 0;
    stream.audio.codec = Codec::MP3;
    stream.audio.sampleRate = firstRate;
    stream.audio.channels = firstChannels > 0 ? firstChannels : 2;
    stream.audio.bitrate = firstBitrate;
    stream.audio.codecName = QStringLiteral("MP3");
    m_streams.append(stream);
    m_streamIndex = 0;
    selectStreams(-1, 0, -1);
    return true;
}

bool Mp3Demuxer::readPacket(Packet &packet)
{
    if (m_cursor < 0 || m_cursor >= m_frames.size())
        return false;
    const Frame &frame = m_frames[m_cursor++];
    const QByteArray data = m_file.readAt(frame.offset, frame.size);
    if (data.size() != frame.size)
        return false;
    packet.stream = m_streamIndex;
    packet.pts = frame.ptsUs;
    packet.dts = frame.ptsUs;
    packet.duration = frame.durationUs;
    packet.key = true;
    packet.data = data;
    return true;
}

bool Mp3Demuxer::seek(qint64 targetUs)
{
    targetUs = qMax<qint64>(0, targetUs);
    int lo = 0, hi = m_frames.size() - 1;
    int chosen = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (m_frames[mid].ptsUs <= targetUs) {
            chosen = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    m_cursor = chosen;
    return true;
}

// ---------------------------------------------------------------------------
// Raw ADTS AAC / AC-3
// ---------------------------------------------------------------------------

namespace {

bool parseAdtsHeader(const uchar *h, int avail, int *headerSize, int *frameSize,
                     int *rate, int *channels, int *blocks)
{
    if (avail < 7 || h[0] != 0xFF || (h[1] & 0xF6) != 0xF0)
        return false;
    const int rateIndex = (h[2] >> 2) & 0x0F;
    static const int rates[13] = {96000, 88200, 64000, 48000, 44100, 32000,
                                  24000, 22050, 16000, 12000, 11025, 8000, 7350};
    if (rateIndex >= 13)
        return false;
    const int channelConfig = ((h[2] & 0x01) << 2) | ((h[3] >> 6) & 0x03);
    const int size = ((h[3] & 0x03) << 11) | (h[4] << 3) | ((h[5] >> 5) & 0x07);
    const int header = (h[1] & 0x01) ? 7 : 9;
    if (size < header)
        return false;
    if (headerSize)
        *headerSize = header;
    if (frameSize)
        *frameSize = size;
    if (rate)
        *rate = rates[rateIndex];
    if (channels) {
        *channels = channelConfig == 7 ? 8
                : (channelConfig >= 1 && channelConfig <= 6 ? channelConfig : 2);
    }
    if (blocks)
        *blocks = (h[6] & 0x03) + 1;
    return true;
}

bool parseDtsHeader(const uchar *h, int avail, int *frameSize, int *rate,
                    int *channels, int *blocks)
{
    if (avail < 14)
        return false;
    const quint32 sync = qFromBigEndian<quint32>(h);
    const bool littleEndian = sync == 0xFE7F0180u;
    if (!littleEndian && sync != 0x7FFE8001u)
        return false; // 14-bit core streams are not indexed by this demuxer

    // DTS packs header fields MSB-first into 16-bit words. Little-endian core
    // streams only swap the bytes inside each word.
    auto wordAt = [&](int index) -> quint32 {
        const uchar *p = h + index * 2;
        return littleEndian
                ? quint32(quint32(p[0]) | (quint32(p[1]) << 8))
                : quint32((quint32(p[0]) << 8) | quint32(p[1]));
    };
    int bitPos = 32;
    auto get = [&](int count) -> quint32 {
        quint32 value = 0;
        while (count-- > 0) {
            const int word = bitPos / 16;
            const int offset = bitPos % 16;
            value = (value << 1) | ((wordAt(word) >> (15 - offset)) & 1);
            ++bitPos;
        }
        return value;
    };

    const int frameType = int(get(1));
    get(5); // samples deficit
    get(1); // CRC present
    const int nblks = int(get(7)) + 1; // PCM blocks of 32 samples
    const int size = int(get(14)) + 1;
    const int amode = int(get(6));
    const int rateIndex = int(get(4));
    get(5); // bit rate index
    // downmix, dynrange, timestamp, aux_data, hdcd, ext_descr, ext_coding, aspf
    get(1 + 1 + 1 + 1 + 1 + 3 + 1 + 1);
    const int lfe = int(get(2));

    // DTS sample rate codes are not a contiguous table.
    static const int rates[16] = {
        0, 8000, 16000, 32000, 0, 0, 11025, 22050,
        44100, 0, 0, 12000, 24000, 48000, 96000, 192000,
    };
    static const quint8 channelCounts[16] = {
        1, 2, 2, 2, 2, 3, 3, 4, 4, 5, 6, 6, 6, 7, 8, 8,
    };
    if (frameType != 1 || size < 96 || size > 16384 || nblks < 1 || nblks > 128 ||
            rateIndex < 0 || rateIndex >= 16 || rates[rateIndex] == 0 ||
            amode < 0 || amode >= 16) {
        return false;
    }
    if (frameSize)
        *frameSize = size;
    if (rate)
        *rate = rates[rateIndex];
    if (channels)
        *channels = channelCounts[amode] + (lfe ? 1 : 0);
    if (blocks)
        *blocks = nblks;
    return true;
}

bool parseAc3Header(const uchar *h, int avail, int *frameSize, int *rate, int *channels)
{
    if (avail < 7 || h[0] != 0x0B || h[1] != 0x77)
        return false;
    const int fscod = (h[4] >> 6) & 0x03;
    const int frameSizeCode = h[4] & 0x3F;
    static const int rates[3] = {48000, 44100, 32000};
    // AC-3 frame sizes in 16-bit words, indexed by frmsizecod.
    static const int words[38] = {
        64, 64, 80, 80, 96, 96, 112, 112, 128, 128,
        160, 160, 192, 192, 224, 224, 256, 256, 320, 320,
        384, 384, 448, 448, 512, 512, 640, 640, 768, 768,
        896, 896, 1024, 1024, 1152, 1152, 1280, 1280,
    };
    if (fscod == 3 || frameSizeCode >= 38)
        return false;
    const int bsid = (h[5] >> 3) & 0x1F;
    if (bsid > 10) // E-AC-3 uses a different syncframe layout
        return false;
    const int acmod = (h[6] >> 5) & 0x07;
    static const int channelCounts[8] = {2, 1, 2, 3, 3, 4, 4, 5};
    if (frameSize)
        *frameSize = words[frameSizeCode] * 2;
    if (rate)
        *rate = rates[fscod];
    if (channels)
        *channels = channelCounts[acmod] + ((h[6] >> 3) & 0x01);
    return true;
}

} // namespace

bool ElementaryAudioDemuxer::open(const QString &path, QString *error)
{
    m_streams.clear();
    m_frames.clear();
    m_durationUs = 0;
    m_cursor = 0;
    m_streamIndex = 0;
    m_error.clear();

    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }

    const qint64 fileSize = m_file.size();
    const qint64 start = skipId3v2(m_file, fileSize);
    qint64 pos = start;
    qint64 ptsUs = 0;
    qint64 dtsSamples = 0;
    int firstRate = 0;
    int firstChannels = 0;
    int firstBitrate = 0;
    QByteArray buffer;
    qint64 bufferStart = -1;
    const int headerBytes = m_kind == Dts ? 14 : 7;

    while (pos + headerBytes <= fileSize) {
        if (bufferStart < 0 || pos < bufferStart ||
                pos + headerBytes > bufferStart + buffer.size()) {
            bufferStart = pos;
            buffer = m_file.readAt(pos, 1 << 20);
            if (buffer.size() < headerBytes)
                break;
        }
        const uchar *p = reinterpret_cast<const uchar *>(buffer.constData()) +
                         (pos - bufferStart);
        const int avail = buffer.size() - int(pos - bufferStart);
        int frameSize = 0;
        int rate = 0;
        int channels = 0;
        int blocks = 1;
        bool ok = false;
        if (m_kind == Adts) {
            int headerSize = 0;
            ok = parseAdtsHeader(p, avail, &headerSize, &frameSize, &rate,
                                 &channels, &blocks);
        } else if (m_kind == Ac3) {
            ok = parseAc3Header(p, avail, &frameSize, &rate, &channels);
        } else {
            ok = parseDtsHeader(p, avail, &frameSize, &rate, &channels, &blocks);
        }
        if (!ok || frameSize <= 0 || pos + frameSize > fileSize) {
            ++pos;
            continue;
        }

        qint64 durationUs = 0;
        qint64 framePtsUs = ptsUs;
        if (m_kind == Dts) {
            // DTS PTS must be derived from the cumulative sample count: the
            // per-frame duration is fractional at 48 kHz and would drift.
            const qint64 samples = qint64(blocks) * 32;
            framePtsUs = dtsSamples * 1000000LL / rate;
            durationUs = (dtsSamples + samples) * 1000000LL / rate - framePtsUs;
            dtsSamples += samples;
        } else {
            durationUs = m_kind == Adts
                    ? qint64(blocks) * 1024LL * 1000000LL / rate
                    : 1536LL * 1000000LL / rate;
            ptsUs += durationUs;
        }
        if (firstRate == 0) {
            firstRate = rate;
            firstChannels = channels;
            firstBitrate = durationUs > 0
                    ? qint64(double(frameSize) * 8.0 * 1000000.0 / double(durationUs))
                    : 0;
        }

        Frame frame;
        frame.offset = pos;
        frame.ptsUs = framePtsUs;
        frame.durationUs = durationUs;
        frame.size = frameSize;
        m_frames.append(frame);
        pos += frameSize;
    }

    if (m_frames.isEmpty() || firstRate <= 0) {
        m_error = m_kind == Adts ? QStringLiteral("AAC: no ADTS frames found")
                : m_kind == Ac3 ? QStringLiteral("AC-3: no syncframes found")
                                : QStringLiteral("DTS: no core frames found");
        if (error)
            *error = m_error;
        return false;
    }

    m_durationUs = m_frames.last().ptsUs + m_frames.last().durationUs;

    StreamInfo stream;
    stream.type = StreamInfo::Audio;
    stream.index = 0;
    stream.audio.codec = m_kind == Adts ? Codec::AAC
            : m_kind == Ac3 ? Codec::AC3 : Codec::DTS;
    stream.audio.sampleRate = firstRate;
    stream.audio.channels = firstChannels > 0 ? firstChannels : 2;
    stream.audio.bitrate = firstBitrate;
    stream.audio.codecName = m_kind == Adts ? QStringLiteral("AAC")
            : m_kind == Ac3 ? QStringLiteral("AC-3") : QStringLiteral("DTS");
    m_streams.append(stream);
    m_streamIndex = 0;
    selectStreams(-1, 0, -1);
    return true;
}

bool ElementaryAudioDemuxer::readPacket(Packet &packet)
{
    if (m_cursor < 0 || m_cursor >= m_frames.size())
        return false;
    const Frame &frame = m_frames[m_cursor++];
    const QByteArray data = m_file.readAt(frame.offset, frame.size);
    if (data.size() != frame.size)
        return false;
    packet.stream = m_streamIndex;
    packet.pts = frame.ptsUs;
    packet.dts = frame.ptsUs;
    packet.duration = frame.durationUs;
    packet.key = true;
    packet.data = data;
    return true;
}

bool ElementaryAudioDemuxer::seek(qint64 targetUs)
{
    targetUs = qMax<qint64>(0, targetUs);
    int lo = 0, hi = m_frames.size() - 1;
    int chosen = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (m_frames[mid].ptsUs <= targetUs) {
            chosen = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    m_cursor = chosen;
    return true;
}

// ---------------------------------------------------------------------------
// FLAC
// ---------------------------------------------------------------------------

namespace {

quint8 flacCrc8(const uchar *data, int length)
{
    quint8 crc = 0;
    for (int i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 0x80) ? quint8((crc << 1) ^ 0x07) : quint8(crc << 1);
    }
    return crc;
}

bool flacParseFrameHeader(const uchar *h, int avail, int *headerLen, int *blocksize)
{
    if (avail < 6 || h[0] != 0xFF || (h[1] & 0xFE) != 0xF8)
        return false;
    if (h[3] & 0x01) // reserved
        return false;

    const int blockCode = (h[2] >> 4) & 0x0F;
    const int rateCode = h[2] & 0x0F;
    const int channelCode = (h[3] >> 4) & 0x0F;
    const int sampleSizeCode = (h[3] >> 1) & 0x07;
    if (blockCode == 0 || rateCode == 0x0F || channelCode > 10 || sampleSizeCode == 3)
        return false;

    int pos = 4;
    const uchar first = h[pos];
    int numberBytes = 0;
    if (first < 0x80)
        numberBytes = 1;
    else if ((first & 0xE0) == 0xC0)
        numberBytes = 2;
    else if ((first & 0xF0) == 0xE0)
        numberBytes = 3;
    else if ((first & 0xF8) == 0xF0)
        numberBytes = 4;
    else if ((first & 0xFC) == 0xF8)
        numberBytes = 5;
    else if ((first & 0xFE) == 0xFC)
        numberBytes = 6;
    else
        return false;
    if (pos + numberBytes > avail || pos + numberBytes > 12)
        return false;
    for (int i = 1; i < numberBytes; ++i) {
        if ((h[pos + i] & 0xC0) != 0x80)
            return false;
    }
    pos += numberBytes;

    int block = 0;
    if (blockCode == 1) {
        block = 192;
    } else if (blockCode >= 2 && blockCode <= 5) {
        block = 576 << (blockCode - 2);
    } else if (blockCode == 6) {
        if (pos >= avail)
            return false;
        block = int(h[pos++]) + 1;
    } else if (blockCode == 7) {
        if (pos + 2 > avail)
            return false;
        block = (int(be16(h + pos)) & 0xFFFF) + 1;
        pos += 2;
    } else {
        block = 256 << (blockCode - 8);
    }
    if (block <= 0)
        return false;

    if (rateCode == 12) {
        pos += 1; // kHz
    } else if (rateCode == 13 || rateCode == 14) {
        pos += 2;
    }
    if (pos >= avail)
        return false;
    if (flacCrc8(h, pos) != h[pos])
        return false;

    *headerLen = pos + 1;
    *blocksize = block;
    return true;
}

} // namespace

bool FlacDemuxer::open(const QString &path, QString *error)
{
    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }

    const qint64 fileSize = m_file.size();
    QByteArray prefix = m_file.readAt(0, 42);
    if (prefix.size() < 42 || !fourcc(prefix, 0, "fLaC")) {
        m_error = QStringLiteral("not a FLAC file");
        if (error)
            *error = m_error;
        return false;
    }
    const uchar *pre = reinterpret_cast<const uchar *>(prefix.constData());
    if ((pre[4] & 0x7F) != 0 || pre[5] != 0 || pre[6] != 0 || pre[7] != 34) {
        m_error = QStringLiteral("FLAC: STREAMINFO is not the first metadata block");
        if (error)
            *error = m_error;
        return false;
    }

    const uchar *si = pre + 8;
    const quint64 info = be64(si + 10);
    const int rate = int(info >> 44);
    const int channels = int((info >> 41) & 0x07) + 1;
    const int bits = int((info >> 36) & 0x1F) + 1;
    const qint64 totalSamples = qint64(info & 0xFFFFFFFFFULL);
    if (rate <= 0 || channels <= 0) {
        m_error = QStringLiteral("FLAC: invalid STREAMINFO");
        if (error)
            *error = m_error;
        return false;
    }

    // Find the first audio frame after all metadata blocks.
    qint64 audioStart = 4;
    bool lastBlock = false;
    while (!lastBlock && audioStart + 4 <= fileSize) {
        const QByteArray blockHeader = m_file.readAt(audioStart, 4);
        if (blockHeader.size() < 4)
            break;
        const uchar *bh = reinterpret_cast<const uchar *>(blockHeader.constData());
        lastBlock = (bh[0] & 0x80) != 0;
        const int type = bh[0] & 0x7F;
        const int length = int(bh[1]) << 16 | int(bh[2]) << 8 | int(bh[3]);
        if (type == 127)
            break;
        audioStart += 4 + length;
        if (audioStart > fileSize || length < 0) {
            m_error = QStringLiteral("FLAC: corrupt metadata block");
            if (error)
                *error = m_error;
            return false;
        }
    }

    // Build a frame index by scanning for sync + CRC-valid frame headers.
    qint64 pendingStart = -1;
    int pendingBlocksize = 0;
    qint64 sampleCursor = 0;
    QByteArray buffer;
    qint64 bufferStart = -1;
    qint64 pos = audioStart;

    while (pos + 16 <= fileSize) {
        if (bufferStart < 0 || pos < bufferStart ||
                pos + 2 > bufferStart + buffer.size()) {
            bufferStart = pos;
            buffer = m_file.readAt(pos, 1 << 20);
            if (buffer.size() < 2)
                break;
        }
        const uchar *buf = reinterpret_cast<const uchar *>(buffer.constData());
        const int baseIndex = int(pos - bufferStart);
        int i = baseIndex;
        while (i + 1 < buffer.size() &&
               !(buf[i] == 0xFF && (buf[i + 1] & 0xFE) == 0xF8)) {
            ++i;
        }
        if (i + 1 >= buffer.size()) {
            // Keep the last byte: the next buffer may complete a sync.
            pos = bufferStart + buffer.size() - 1;
            continue;
        }
        const qint64 candidate = bufferStart + i;
        uchar header[18];
        int avail = 0;
        if (candidate + 18 <= bufferStart + buffer.size()) {
            std::memcpy(header, buf + i, 18);
            avail = 18;
        } else {
            const QByteArray more = m_file.readAt(candidate, 18);
            avail = more.size();
            std::memcpy(header, more.constData(), size_t(avail));
        }
        int headerLen = 0;
        int blocksize = 0;
        if (!flacParseFrameHeader(header, avail, &headerLen, &blocksize)) {
            pos = candidate + 1;
            continue;
        }
        if (pendingStart >= 0) {
            Frame frame;
            frame.offset = pendingStart;
            frame.ptsUs = usFromFrames(sampleCursor, rate);
            frame.durationUs = usFromFrames(pendingBlocksize, rate);
            frame.size = int(candidate - pendingStart);
            m_frames.append(frame);
            sampleCursor += pendingBlocksize;
        }
        pendingStart = candidate;
        pendingBlocksize = blocksize;
        pos = candidate + headerLen;
    }

    if (pendingStart >= 0 && pendingStart < fileSize) {
        Frame frame;
        frame.offset = pendingStart;
        frame.ptsUs = usFromFrames(sampleCursor, rate);
        frame.durationUs = usFromFrames(pendingBlocksize, rate);
        frame.size = int(fileSize - pendingStart);
        m_frames.append(frame);
    }

    if (m_frames.isEmpty()) {
        m_error = QStringLiteral("FLAC: no audio frames found");
        if (error)
            *error = m_error;
        return false;
    }

    m_durationUs = totalSamples > 0
            ? usFromFrames(totalSamples, rate)
            : m_frames.last().ptsUs + m_frames.last().durationUs;

    StreamInfo stream;
    stream.type = StreamInfo::Audio;
    stream.index = 0;
    stream.audio.codec = Codec::FLAC;
    stream.audio.sampleRate = rate;
    stream.audio.channels = channels;
    stream.audio.bitsPerSample = bits;
    stream.audio.extradata = prefix.left(42);
    stream.audio.codecName = QStringLiteral("FLAC");
    m_streams.append(stream);
    m_streamIndex = 0;
    selectStreams(-1, 0, -1);
    return true;
}

bool FlacDemuxer::readPacket(Packet &packet)
{
    if (m_cursor < 0 || m_cursor >= m_frames.size())
        return false;
    const Frame &frame = m_frames[m_cursor++];
    const QByteArray data = m_file.readAt(frame.offset, frame.size);
    if (data.size() != frame.size)
        return false;
    packet.stream = m_streamIndex;
    packet.pts = frame.ptsUs;
    packet.dts = frame.ptsUs;
    packet.duration = frame.durationUs;
    packet.key = true;
    packet.data = data;
    return true;
}

bool FlacDemuxer::seek(qint64 targetUs)
{
    targetUs = qMax<qint64>(0, targetUs);
    int lo = 0, hi = m_frames.size() - 1;
    int chosen = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (m_frames[mid].ptsUs <= targetUs) {
            chosen = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    m_cursor = chosen;
    return true;
}

// ---------------------------------------------------------------------------
// Ogg
// ---------------------------------------------------------------------------

namespace {

// Reassembles Ogg packets from one page body. `partial` carries a packet that
// continues from the previous page.
void assembleOggPage(const QByteArray &body, const QByteArray &lacing, bool continued,
                     QByteArray *partial, QVector<QByteArray> *packets)
{
    if (lacing.isEmpty())
        return;
    int dataPos = 0;
    int i = 0;

    if (continued) {
        if (partial->isEmpty()) {
            // We joined mid-packet (seek). Drop the remainder of that packet.
            while (i < lacing.size() && quint8(lacing.at(i)) == 255) {
                dataPos += 255;
                ++i;
            }
            if (i < lacing.size()) {
                dataPos += quint8(lacing.at(i));
                ++i;
            }
        } else {
            while (i < lacing.size()) {
                const int lace = quint8(lacing.at(i));
                if (dataPos + lace > body.size())
                    return;
                partial->append(body.constData() + dataPos, lace);
                dataPos += lace;
                ++i;
                if (lace < 255) {
                    packets->append(*partial);
                    partial->clear();
                    break;
                }
            }
        }
    }

    while (i < lacing.size()) {
        const int lace = quint8(lacing.at(i));
        if (dataPos + lace > body.size())
            return;
        partial->append(body.constData() + dataPos, lace);
        dataPos += lace;
        ++i;
        if (lace < 255) {
            packets->append(*partial);
            partial->clear();
        }
    }
}

qint64 opusPacketDurationUs(const QByteArray &packet)
{
    if (packet.isEmpty())
        return 0;
    const int toc = quint8(packet.at(0));
    const int config = (toc >> 3) & 0x1F;
    const int code = toc & 0x03;

    int frameSamples = 0;
    if (config < 12) {
        static const int silkSamples[4] = {480, 960, 1920, 2880}; // 10/20/40/60 ms
        frameSamples = silkSamples[config & 3];
    } else if (config < 16) {
        frameSamples = (config & 1) ? 960 : 480; // hybrid 10/20 ms
    } else {
        static const int celtSamples[4] = {120, 240, 480, 960}; // 2.5/5/10/20 ms
        frameSamples = celtSamples[config & 3];
    }

    int frames = 1;
    if (code == 1 || code == 2) {
        frames = 2;
    } else if (code == 3) {
        if (packet.size() < 2)
            return 0;
        frames = quint8(packet.at(1)) & 0x3F;
        if (frames <= 0)
            frames = 1;
    }
    return qint64(frameSamples) * frames * 1000000LL / 48000LL;
}

QByteArray xiphLacedExtradata(const QVector<QByteArray> &headers)
{
    QByteArray out;
    if (headers.size() < 2)
        return out;
    out.append(char(headers.size() - 1));
    for (int i = 0; i < headers.size() - 1; ++i) {
        int size = headers[i].size();
        while (size >= 255) {
            out.append(char(255));
            size -= 255;
        }
        out.append(char(size));
    }
    for (const QByteArray &header : headers)
        out.append(header);
    return out;
}

} // namespace

bool OggDemuxer::open(const QString &path, QString *error)
{
    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }
    m_fileSize = m_file.size();

    // Locate the first audio logical stream.
    qint64 pos = 0;
    int codec = -1;
    quint32 serial = 0;
    while (pos < m_fileSize) {
        PageHeader header;
        if (!readPageHeader(pos, &header))
            break;
        if ((header.headerType & 0x02) && !(header.headerType & 0x04)) {
            const QByteArray lacing = m_file.readAt(header.offset + 27, header.segments);
            const QByteArray body = m_file.readAt(header.offset + header.headerSize,
                                                  header.bodySize);
            if (lacing.size() == header.segments && body.size() == header.bodySize) {
                QByteArray partial;
                QVector<QByteArray> packets;
                assembleOggPage(body, lacing, false, &partial, &packets);
                if (!packets.isEmpty()) {
                    const QByteArray &first = packets.first();
                    if (first.startsWith("\x01vorbis")) {
                        codec = 0; // Vorbis
                        serial = header.serial;
                        break;
                    }
                    if (first.startsWith("OpusHead")) {
                        codec = 1; // Opus
                        serial = header.serial;
                        break;
                    }
                }
            }
        }
        pos = header.nextOffset;
    }
    if (codec < 0) {
        m_error = QStringLiteral("Ogg: no supported Vorbis/Opus stream");
        if (error)
            *error = m_error;
        return false;
    }

    m_serial = serial;
    m_codec = codec;
    const int headerTarget = (codec == 0) ? 3 : 2;
    QVector<QByteArray> headers;
    QByteArray partial;
    qint64 lastGranule = -1;

    pos = 0;
    while (pos < m_fileSize) {
        PageHeader header;
        if (!readPageHeader(pos, &header))
            break;
        if (header.serial != m_serial) {
            pos = header.nextOffset;
            continue;
        }

        Page page;
        page.offset = header.offset;
        page.granule = header.granule;
        page.headerSize = header.headerSize;
        page.bodySize = header.bodySize;
        page.segments = header.segments;
        page.continued = (header.headerType & 0x01) != 0;
        if (header.granule >= 0)
            lastGranule = header.granule;

        if (headers.size() < headerTarget) {
            const QByteArray lacing = m_file.readAt(header.offset + 27, header.segments);
            const QByteArray body = m_file.readAt(header.offset + header.headerSize,
                                                  header.bodySize);
            if (lacing.size() == header.segments && body.size() == header.bodySize) {
                QVector<QByteArray> packets;
                assembleOggPage(body, lacing, page.continued, &partial, &packets);
                for (const QByteArray &packet : packets) {
                    if (headers.size() >= headerTarget)
                        break;
                    headers.append(packet);
                }
            }
        }
        m_pages.append(page);
        if (headers.size() >= headerTarget && m_headerPages == 0)
            m_headerPages = m_pages.size();
        pos = header.nextOffset;
    }

    if (headers.size() < headerTarget) {
        m_error = QStringLiteral("Ogg: incomplete codec headers");
        if (error)
            *error = m_error;
        return false;
    }

    m_headerCount = headerTarget;
    m_headerPackets = headerTarget;

    StreamInfo stream;
    stream.type = StreamInfo::Audio;
    stream.index = 0;
    if (codec == 0) {
        const QByteArray &id = headers[0];
        if (id.size() < 30) {
            m_error = QStringLiteral("Ogg: invalid Vorbis identification header");
            if (error)
                *error = m_error;
            return false;
        }
        m_channels = quint8(id.at(11));
        m_rate = int(le32(reinterpret_cast<const uchar *>(id.constData()) + 12));
        const qint32 nominal = qint32(le32(reinterpret_cast<const uchar *>(id.constData()) + 20));
        stream.audio.codec = Codec::VORBIS;
        stream.audio.codecName = QStringLiteral("Vorbis");
        stream.audio.bitrate = qMax<qint32>(0, nominal);
        m_preSkip = 0;
    } else {
        const QByteArray &head = headers[0];
        if (head.size() < 19) {
            m_error = QStringLiteral("Ogg: invalid OpusHead");
            if (error)
                *error = m_error;
            return false;
        }
        m_channels = quint8(head.at(9));
        m_preSkip = int(le16(reinterpret_cast<const uchar *>(head.constData()) + 10));
        m_rate = 48000;
        stream.audio.codec = Codec::OPUS;
        stream.audio.codecName = QStringLiteral("Opus");
    }
    if (m_channels <= 0 || m_rate <= 0) {
        m_error = QStringLiteral("Ogg: invalid stream parameters");
        if (error)
            *error = m_error;
        return false;
    }

    stream.audio.sampleRate = m_rate;
    stream.audio.channels = m_channels;
    m_streams.append(stream);
    m_streamIndex = 0;
    selectStreams(-1, 0, -1);
    buildExtradata(headers);

    m_durationUs = lastGranule >= 0 ? qMax<qint64>(0, granuleToUs(lastGranule)) : 0;
    m_pageCursor = 0;
    m_nextPtsUs = 0;
    m_partial.clear();
    return true;
}

bool OggDemuxer::readPageHeader(qint64 offset, PageHeader *header)
{
    const QByteArray head = m_file.readAt(offset, 27);
    if (head.size() < 27 || !fourcc(head, 0, "OggS") || quint8(head.at(4)) != 0)
        return false;
    const uchar *p = reinterpret_cast<const uchar *>(head.constData());
    header->offset = offset;
    header->headerType = p[5];
    header->granule = qint64(le64(p + 6));
    header->serial = le32(p + 14);
    header->sequence = le32(p + 18);
    header->segments = int(p[26]);
    header->headerSize = 27 + header->segments;

    const QByteArray table = m_file.readAt(offset + 27, header->segments);
    if (table.size() != header->segments)
        return false;
    int bodySize = 0;
    for (int i = 0; i < header->segments; ++i)
        bodySize += quint8(table.at(i));
    header->bodySize = bodySize;
    header->nextOffset = offset + header->headerSize + bodySize;
    return header->nextOffset <= m_fileSize;
}

bool OggDemuxer::readPageBody(const Page &page, QByteArray *body)
{
    *body = m_file.readAt(page.offset + page.headerSize, page.bodySize);
    return body->size() == page.bodySize;
}

qint64 OggDemuxer::granuleToUs(qint64 granule) const
{
    if (granule < 0)
        return -1;
    if (m_codec == 1) {
        const qint64 samples = qMax<qint64>(0, granule - m_preSkip);
        return samples * 1000000LL / 48000LL;
    }
    if (m_rate <= 0)
        return 0;
    return granule * 1000000LL / m_rate;
}

void OggDemuxer::buildExtradata(const QVector<QByteArray> &headers)
{
    if (m_streams.isEmpty())
        return;
    if (m_codec == 0)
        m_streams[0].audio.extradata = xiphLacedExtradata(headers);
    else if (!headers.isEmpty())
        m_streams[0].audio.extradata = headers.first();
}

void OggDemuxer::queuePagePackets(const QByteArray &body, const Page &page)
{
    const QByteArray lacing = m_file.readAt(page.offset + 27, page.segments);
    if (lacing.size() != page.segments)
        return;

    QVector<QByteArray> completed;
    assembleOggPage(body, lacing, page.continued, &m_partial, &completed);

    int first = 0;
    while (m_headerPackets > 0 && first < completed.size()) {
        ++first;
        --m_headerPackets;
    }

    QVector<Packet> audio;
    audio.reserve(completed.size() - first);
    for (int i = first; i < completed.size(); ++i) {
        if (completed[i].isEmpty())
            continue;
        Packet packet;
        packet.stream = m_streamIndex;
        packet.key = true;
        packet.data = completed[i];
        audio.append(packet);
    }
    const int count = audio.size();
    if (count <= 0) {
        const qint64 end = page.granule >= 0 ? granuleToUs(page.granule) : -1;
        if (end > m_nextPtsUs)
            m_nextPtsUs = end;
        return;
    }

    const qint64 pageStart = m_nextPtsUs;
    const qint64 pageEnd = page.granule >= 0 ? granuleToUs(page.granule) : -1;

    if (m_codec == 1) {
        qint64 cursor = pageStart;
        for (Packet &packet : audio) {
            qint64 duration = opusPacketDurationUs(packet.data);
            if (duration <= 0)
                duration = 20000;
            packet.pts = cursor;
            packet.dts = cursor;
            packet.duration = duration;
            cursor += duration;
        }
        m_nextPtsUs = (pageEnd > pageStart) ? pageEnd : cursor;
    } else {
        const qint64 total = (pageEnd > pageStart) ? pageEnd - pageStart
                                                   : qint64(count) * 20000;
        qint64 duration = total / count;
        if (duration <= 0)
            duration = 20000;
        for (int i = 0; i < count; ++i) {
            Packet &packet = audio[i];
            packet.pts = pageStart + qint64(i) * duration;
            packet.dts = packet.pts;
            packet.duration = duration;
            if (i == count - 1 && pageEnd > packet.pts)
                packet.duration = pageEnd - packet.pts;
        }
        m_nextPtsUs = (pageEnd > pageStart) ? pageEnd : pageStart + qint64(count) * duration;
    }

    for (const Packet &packet : audio)
        m_pending.append(packet);
}

bool OggDemuxer::loadPage(int index, QByteArray *body)
{
    if (index < 0 || index >= m_pages.size())
        return false;
    const Page &page = m_pages[index];
    if (!readPageBody(page, body))
        return false;
    queuePagePackets(*body, page);
    return true;
}

bool OggDemuxer::readPacket(Packet &packet)
{
    while (m_pending.isEmpty()) {
        if (m_pageCursor >= m_pages.size())
            return false;
        QByteArray body;
        const int index = m_pageCursor++;
        if (!loadPage(index, &body))
            continue;
    }
    if (m_pending.isEmpty())
        return false;
    packet = m_pending.takeFirst();
    return true;
}

bool OggDemuxer::seek(qint64 targetUs)
{
    if (m_pages.isEmpty())
        return false;
    targetUs = qMax<qint64>(0, targetUs);

    // Pick the page that contains the target, i.e. the first audio page whose
    // end granule lies past it. Choosing the last page that ends *before* the
    // target used to start a whole page early and, for pages that begin with a
    // continued packet, could even reset timestamps to the previous granule.
    int chosen = -1;
    for (int i = m_headerPages; i < m_pages.size(); ++i) {
        if (m_pages[i].granule < 0)
            continue;
        if (granuleToUs(m_pages[i].granule) > targetUs) {
            chosen = i;
            break;
        }
    }
    if (chosen < 0) {
        // Target at or past the end: start from the last page with a granule.
        for (int i = m_pages.size() - 1; i >= m_headerPages; --i) {
            if (m_pages[i].granule >= 0) {
                chosen = i;
                break;
            }
        }
    }

    m_pending.clear();
    m_partial.clear();
    if (chosen < m_headerPages || targetUs <= 0) {
        m_pageCursor = 0;
        m_headerPackets = m_headerCount;
        m_nextPtsUs = 0;
        return true;
    }

    // Timestamp the chosen page from the previous granule, which is where the
    // page starts. Packets between that point and the target are dropped by
    // the player after decoding, giving the decoder a little pre-roll.
    qint64 pageStart = 0;
    for (int i = chosen - 1; i >= 0; --i) {
        if (m_pages[i].granule >= 0) {
            pageStart = qMax<qint64>(0, granuleToUs(m_pages[i].granule));
            break;
        }
    }
    m_pageCursor = chosen;
    m_headerPackets = 0;
    m_nextPtsUs = pageStart;
    return true;
}

} // namespace media
} // namespace dmr
