// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "avidemuxer.h"
#include "h26x.h"

#include <QFileInfo>
#include <QtEndian>
#include <algorithm>
#include <cstring>

namespace dmr {
namespace media {

namespace {

bool isAnnexB(const QByteArray &d)
{
    if (d.size() >= 4 && quint8(d.at(0)) == 0 && quint8(d.at(1)) == 0 &&
        quint8(d.at(2)) == 0 && quint8(d.at(3)) == 1)
        return true;
    return d.size() >= 3 && quint8(d.at(0)) == 0 && quint8(d.at(1)) == 0 &&
           quint8(d.at(2)) == 1;
}

bool annexBHasKey(const QByteArray &d, Codec codec)
{
    const QList<QByteArray> nals = splitAnnexB(d);
    for (const QByteArray &nal : nals) {
        if (codec == Codec::H264 && h264NalType(nal) == 5)
            return true;
        if (codec == Codec::HEVC) {
            int t = hevcNalType(nal);
            if (t >= 16 && t <= 23)
                return true;
        }
    }
    return false;
}

bool lengthPrefixedHasKey(const QByteArray &d, int lengthSize, Codec codec)
{
    int pos = 0;
    while (pos + lengthSize <= d.size()) {
        quint32 len = 0;
        for (int i = 0; i < lengthSize; ++i)
            len = (len << 8) | quint8(d.at(pos + i));
        pos += lengthSize;
        if (len == 0 || int(len) > d.size() - pos)
            break;
        const QByteArray nal = d.mid(pos, int(len));
        pos += int(len);
        if (codec == Codec::H264 && h264NalType(nal) == 5)
            return true;
        if (codec == Codec::HEVC) {
            const int t = hevcNalType(nal);
            if (t >= 16 && t <= 23)
                return true;
        }
    }
    return false;
}

Codec videoCodecFromFourcc(const QByteArray &four)
{
    if (four == "H264" || four == "h264" || four == "X264" || four == "x264" ||
        four == "AVC1" || four == "avc1" || four == "DAVC")
        return Codec::H264;
    if (four == "HEVC" || four == "hevc" || four == "H265" || four == "h265" ||
        four == "HVC1" || four == "hvc1" || four == "X265" || four == "x265")
        return Codec::HEVC;
    return Codec::Unknown;
}

} // namespace

AviDemuxer::~AviDemuxer() = default;

bool AviDemuxer::open(const QString &path, QString *error)
{
    m_streams.clear();
    m_index.clear();
    m_videoKeys.clear();
    m_cursor = 0;
    m_durationUs = 0;
    m_error.clear();
    m_metadata.clear();
    m_eof = false;

    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }
    QByteArray riff = m_file.readAt(0, 12);
    if (riff.size() < 12 || riff.left(4) != "RIFF" || riff.mid(8, 4) != "AVI ") {
        m_error = QStringLiteral("not an AVI file");
        if (error)
            *error = m_error;
        return false;
    }
    const qint64 fileSize = m_file.size();
    bool haveMovi = false;
    bool parsedHdrl = false;

    // Walk every top-level RIFF chunk: OpenDML files store the movie as a
    // sequence of RIFF/AVIX segments, each with its own LIST movi and idx1.
    qint64 pos = 0;
    while (pos + 12 <= fileSize) {
        QByteArray rh = m_file.readAt(pos, 12);
        if (rh.size() < 12 || rh.left(4) != "RIFF")
            break;
        const quint32 riffSize = quint32(quint8(rh.at(4))) |
                                 (quint32(quint8(rh.at(5))) << 8) |
                                 (quint32(quint8(rh.at(6))) << 16) |
                                 (quint32(quint8(rh.at(7))) << 24);
        qint64 riffEnd = pos + 8 + qint64(riffSize);
        if (riffEnd > fileSize)
            riffEnd = fileSize;
        if (riffEnd <= pos + 12)
            break;
        const QByteArray form = rh.mid(8, 4);

        qint64 moviListPos = -1;
        qint64 moviDataPos = -1;
        qint64 moviEnd = -1;
        QByteArray idx1;

        qint64 chunkPos = pos + 12;
        while (chunkPos + 8 <= riffEnd) {
            QByteArray h = m_file.readAt(chunkPos, 8);
            if (h.size() < 8)
                break;
            QByteArray id = h.left(4);
            quint32 size = quint32(quint8(h.at(4))) | (quint32(quint8(h.at(5))) << 8) |
                           (quint32(quint8(h.at(6))) << 16) | (quint32(quint8(h.at(7))) << 24);
            const qint64 payload = chunkPos + 8;
            if (payload + size > riffEnd)
                break;
            if (id == "LIST" && size >= 4) {
                QByteArray type = m_file.readAt(payload, 4);
                if (type == "hdrl" && !parsedHdrl && form == "AVI ") {
                    parseHdrl(m_file.readAt(payload + 4, size - 4));
                    parsedHdrl = true;
                } else if (type == "movi") {
                    moviListPos = chunkPos;
                    moviDataPos = payload + 4;
                    moviEnd = payload + size;
                }
            } else if (id == "idx1") {
                idx1 = m_file.readAt(payload, size);
            }
            chunkPos = payload + size + (size & 1);
        }

        if (moviDataPos >= 0) {
            haveMovi = true;
            if (!idx1.isEmpty())
                parseIdx1(idx1, moviListPos, moviDataPos);
            else if (moviEnd > moviDataPos)
                scanMovi(moviDataPos, moviEnd);
        }
        pos = riffEnd + (riffSize & 1);
    }

    if (!haveMovi) {
        m_error = QStringLiteral("no movi list");
        if (error)
            *error = m_error;
        return false;
    }

    std::sort(m_index.begin(), m_index.end(), [](const Entry &a, const Entry &b) {
        return a.offset < b.offset;
    });
    assignTimestamps();
    selectDefaultStreams();

    if (m_durationUs <= 0) {
        for (const Stream &s : m_streams) {
            if (s.info.type == StreamInfo::Video && s.frameDurationUs > 0)
                m_durationUs = qMax(m_durationUs, s.length * s.frameDurationUs);
            else if (s.info.type == StreamInfo::Audio && s.avgBytesPerSec > 0)
                m_durationUs = qMax(m_durationUs, s.bytesSoFar * 1000000 / s.avgBytesPerSec);
        }
    }
    return !m_streams.isEmpty() && !m_index.isEmpty();
}

bool AviDemuxer::parseHdrl(const QByteArray &data)
{
    quint32 usecPerFrame = 0;
    qint64 pos = 0;
    while (pos + 8 <= data.size()) {
        QByteArray id = data.mid(int(pos), 4);
        quint32 size = quint32(quint8(data.at(int(pos + 4)))) |
                       (quint32(quint8(data.at(int(pos + 5)))) << 8) |
                       (quint32(quint8(data.at(int(pos + 6)))) << 16) |
                       (quint32(quint8(data.at(int(pos + 7)))) << 24);
        const qint64 payload = pos + 8;
        if (payload + size > data.size())
            break;
        if (id == "avih") {
            if (size >= 40) {
                quint32 usec = qFromLittleEndian<quint32>(
                        reinterpret_cast<const uchar *>(data.constData() + payload));
                quint32 totalFrames = qFromLittleEndian<quint32>(
                        reinterpret_cast<const uchar *>(data.constData() + payload + 16));
                usecPerFrame = usec;
                if (usec > 0 && totalFrames > 0)
                    m_durationUs = qint64(usec) * totalFrames;
            }
        } else if (id == "dmlh" && size >= 4) {
            // OpenDML total frame count spans all RIFF segments.
            const quint32 totalFrames = qFromLittleEndian<quint32>(
                    reinterpret_cast<const uchar *>(data.constData() + payload));
            if (usecPerFrame > 0 && totalFrames > 0)
                m_durationUs = qint64(usecPerFrame) * totalFrames;
        } else if (id == "LIST" && size >= 4) {
            QByteArray type = data.mid(int(payload), 4);
            if (type == "strl")
                parseStrl(data, payload + 4, payload + size);
        }
        pos = payload + size + (size & 1);
    }
    return true;
}

bool AviDemuxer::parseStrl(const QByteArray &data, qint64 begin, qint64 end)
{
    Stream stream;
    QByteArray strh, strf;
    qint64 pos = begin;
    while (pos + 8 <= end) {
        QByteArray id = data.mid(int(pos), 4);
        quint32 size = quint32(quint8(data.at(int(pos + 4)))) |
                       (quint32(quint8(data.at(int(pos + 5)))) << 8) |
                       (quint32(quint8(data.at(int(pos + 6)))) << 16) |
                       (quint32(quint8(data.at(int(pos + 7)))) << 24);
        const qint64 payload = pos + 8;
        if (payload + size > end)
            break;
        if (id == "strh")
            strh = data.mid(int(payload), int(size));
        else if (id == "strf")
            strf = data.mid(int(payload), int(size));
        pos = payload + size + (size & 1);
    }
    if (strh.size() < 48 || strf.isEmpty())
        return false;

    stream.type = qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(strh.constData()));
    stream.handler = qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(strh.constData() + 4));
    stream.scale = qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(strh.constData() + 20));
    stream.rate = qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(strh.constData() + 24));
    stream.length = qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(strh.constData() + 32));
    stream.sampleSize = qFromLittleEndian<quint32>(
            reinterpret_cast<const uchar *>(strh.constData() + 44));
    stream.index = m_streams.size();
    stream.info.index = stream.index;

    if (stream.type == 0x73646976 /*vids*/) {
        stream.info.type = StreamInfo::Video;
        if (strf.size() >= 40) {
            qint32 w = qFromLittleEndian<qint32>(
                    reinterpret_cast<const uchar *>(strf.constData() + 4));
            qint32 h = qFromLittleEndian<qint32>(
                    reinterpret_cast<const uchar *>(strf.constData() + 8));
            stream.info.video.width = qAbs(w);
            stream.info.video.height = qAbs(h);
            stream.info.video.color = defaultColorSpace(stream.info.video.width,
                                                         stream.info.video.height);
            bool explicitColor = false;
            QByteArray four = strf.mid(16, 4);
            stream.info.video.codec = videoCodecFromFourcc(four);
            stream.info.video.codecName = QString::fromLatin1(four);
            if (stream.info.video.codec == Codec::H264)
                stream.info.video.codecName = QStringLiteral("H.264");
            else if (stream.info.video.codec == Codec::HEVC)
                stream.info.video.codecName = QStringLiteral("H.265");
            quint32 biSize = qFromLittleEndian<quint32>(
                    reinterpret_cast<const uchar *>(strf.constData()));
            int extraStart = biSize > 40 ? int(biSize) : 40;
            if (strf.size() > extraStart) {
                stream.extradata = strf.mid(extraStart);
                if (stream.info.video.codec == Codec::H264) {
                    if (stream.extradata.size() >= 7 && quint8(stream.extradata.at(0)) == 1) {
                        H26xParamSets ps;
                        parseAvcC(stream.extradata, &ps);
                        stream.paramSets = ps.annexB;
                        stream.nalLengthSize = avcCNalLengthSize(stream.extradata);
                        if (ps.width > 0 && ps.height > 0) {
                            stream.info.video.width = h26xDisplayWidth(ps.width, ps);
                            stream.info.video.height = ps.height;
                        }
                        if (ps.hasColorInfo) {
                            stream.info.video.color = ps.color;
                            stream.info.video.fullRange = ps.fullRange;
                            explicitColor = true;
                        }
                    } else if (isAnnexB(stream.extradata)) {
                        stream.annexB = true;
                        stream.paramSets = stream.extradata;
                    }
                } else if (stream.info.video.codec == Codec::HEVC) {
                    if (stream.extradata.size() >= 23) {
                        H26xParamSets ps;
                        parseHvcC(stream.extradata, &ps);
                        stream.paramSets = ps.annexB;
                        stream.nalLengthSize = hvcCNalLengthSize(stream.extradata);
                    } else if (isAnnexB(stream.extradata)) {
                        stream.annexB = true;
                        stream.paramSets = stream.extradata;
                    }
                }
            }
            if (!explicitColor)
                stream.info.video.color = defaultColorSpace(stream.info.video.width,
                                                             stream.info.video.height);
        }
        if (stream.scale > 0 && stream.rate > 0) {
            stream.frameDurationUs = qint64(stream.scale) * 1000000 / stream.rate;
            stream.info.video.fps = double(stream.rate) / double(stream.scale);
        }
    } else if (stream.type == 0x73647561 /*auds*/) {
        stream.info.type = StreamInfo::Audio;
        if (strf.size() >= 16) {
            quint16 tag = qFromLittleEndian<quint16>(
                    reinterpret_cast<const uchar *>(strf.constData()));
            quint16 channels = qFromLittleEndian<quint16>(
                    reinterpret_cast<const uchar *>(strf.constData() + 2));
            quint32 sampleRate = qFromLittleEndian<quint32>(
                    reinterpret_cast<const uchar *>(strf.constData() + 4));
            stream.avgBytesPerSec = qFromLittleEndian<quint32>(
                    reinterpret_cast<const uchar *>(strf.constData() + 8));
            quint16 bits = qFromLittleEndian<quint16>(
                    reinterpret_cast<const uchar *>(strf.constData() + 14));
            stream.info.audio.channels = channels;
            stream.info.audio.sampleRate = int(sampleRate);
            stream.info.audio.bitsPerSample = bits;
            if (strf.size() >= 18) {
                quint16 cbSize = qFromLittleEndian<quint16>(
                        reinterpret_cast<const uchar *>(strf.constData() + 16));
                if (cbSize > 0 && strf.size() >= 18 + cbSize)
                    stream.extradata = strf.mid(18, cbSize);
            }
            switch (tag) {
            case 0x0001:
                stream.info.audio.codec = bits == 24 ? Codec::PCM_S24LE
                        : (bits == 32 ? Codec::PCM_S32LE
                                      : (bits == 8 ? Codec::PCM_U8 : Codec::PCM_S16LE));
                stream.info.audio.codecName = QStringLiteral("PCM");
                break;
            case 0x0003:
                stream.info.audio.codec = Codec::PCM_F32LE;
                stream.info.audio.codecName = QStringLiteral("PCM");
                break;
            case 0x0006:
                stream.info.audio.codec = Codec::PCM_ALAW;
                stream.info.audio.codecName = QStringLiteral("A-law");
                break;
            case 0x0007:
                stream.info.audio.codec = Codec::PCM_MULAW;
                stream.info.audio.codecName = QStringLiteral("mu-law");
                break;
            case 0x0055:
                stream.info.audio.codec = Codec::MP3;
                stream.info.audio.codecName = QStringLiteral("MP3");
                break;
            case 0x0050:
                stream.info.audio.codec = Codec::MP2;
                stream.info.audio.codecName = QStringLiteral("MP2");
                break;
            case 0x00ff:
                stream.info.audio.codec = Codec::AAC;
                stream.info.audio.codecName = QStringLiteral("AAC");
                stream.info.audio.extradata = stream.extradata;
                if (!stream.extradata.isEmpty())
                    parseAudioSpecificConfig(stream.extradata, &stream.info.audio);
                break;
            case 0x2000:
                stream.info.audio.codec = Codec::AC3;
                stream.info.audio.codecName = QStringLiteral("AC-3");
                break;
            case 0x2001:
                stream.info.audio.codec = Codec::DTS;
                stream.info.audio.codecName = QStringLiteral("DTS");
                break;
            case 0xf1ac:
                stream.info.audio.codec = Codec::FLAC;
                stream.info.audio.codecName = QStringLiteral("FLAC");
                stream.info.audio.extradata = stream.extradata;
                break;
            default:
                stream.info.audio.codecName = QStringLiteral("tag 0x%1").arg(tag, 4, 16, QLatin1Char('0'));
                break;
            }
        }
    } else if (stream.type == 0x73647473 /*txts*/) {
        stream.info.type = StreamInfo::Subtitle;
        stream.info.subtitle.format = QStringLiteral("srt");
    } else {
        return false;
    }
    m_streams.append(stream);
    return true;
}

bool AviDemuxer::chunkHasKey(qint64 dataOffset, quint32 size, const Stream &stream)
{
    if (stream.info.type != StreamInfo::Video || size == 0)
        return false;
    const Codec codec = stream.info.video.codec;
    if (codec != Codec::H264 && codec != Codec::HEVC)
        return false;
    const QByteArray prefix = m_file.readAt(dataOffset, int(qMin<quint32>(size, 256)));
    if (isAnnexB(prefix))
        return annexBHasKey(prefix, codec);
    return lengthPrefixedHasKey(prefix, stream.nalLengthSize, codec);
}

void AviDemuxer::scanMovi(qint64 start, qint64 end)
{
    qint64 pos = start;
    while (pos + 8 <= end) {
        QByteArray h = m_file.readAt(pos, 8);
        if (h.size() < 8)
            break;
        QByteArray id = h.left(4);
        quint32 size = quint32(quint8(h.at(4))) | (quint32(quint8(h.at(5))) << 8) |
                       (quint32(quint8(h.at(6))) << 16) | (quint32(quint8(h.at(7))) << 24);
        const qint64 payload = pos + 8;
        if (payload + size > end)
            break;
        if (id == "LIST" && size >= 4) {
            QByteArray type = m_file.readAt(payload, 4);
            if (type == "rec ")
                scanMovi(payload + 4, payload + size);
        } else if (id.size() == 4 && id.at(0) >= '0' && id.at(0) <= '9' &&
                   id.at(1) >= '0' && id.at(1) <= '9') {
            const QByteArray kind = id.mid(2, 2);
            if (kind != "db" && kind != "dc" && kind != "wb" &&
                kind != "tx" && kind != "sb") {
                pos = payload + size + (size & 1);
                continue;
            }
            int streamIndex = (id.at(0) - '0') * 10 + (id.at(1) - '0');
            if (streamIndex >= 0 && streamIndex < m_streams.size()) {
                Entry e;
                e.offset = pos;
                e.size = size;
                e.stream = streamIndex;
                e.key = chunkHasKey(payload, size, m_streams[streamIndex]);
                m_index.append(e);
            }
        }
        pos = payload + size + (size & 1);
    }
}

bool AviDemuxer::parseIdx1(const QByteArray &data, qint64 moviListPos, qint64 moviDataPos)
{
    for (int pos = 0; pos + 16 <= data.size(); pos += 16) {
        QByteArray ckid = data.mid(pos, 4);
        quint32 flags = quint32(quint8(data.at(pos + 4))) |
                        (quint32(quint8(data.at(pos + 5))) << 8) |
                        (quint32(quint8(data.at(pos + 6))) << 16) |
                        (quint32(quint8(data.at(pos + 7))) << 24);
        quint32 offset = quint32(quint8(data.at(pos + 8))) |
                         (quint32(quint8(data.at(pos + 9))) << 8) |
                         (quint32(quint8(data.at(pos + 10))) << 16) |
                         (quint32(quint8(data.at(pos + 11))) << 24);
        quint32 size = quint32(quint8(data.at(pos + 12))) |
                       (quint32(quint8(data.at(pos + 13))) << 8) |
                       (quint32(quint8(data.at(pos + 14))) << 16) |
                       (quint32(quint8(data.at(pos + 15))) << 24);
        if (ckid.size() != 4 || ckid.at(0) < '0' || ckid.at(0) > '9' ||
            ckid.at(1) < '0' || ckid.at(1) > '9')
            continue;
        const QByteArray kind = ckid.mid(2, 2);
        if (kind != "db" && kind != "dc" && kind != "wb" &&
            kind != "tx" && kind != "sb")
            continue;
        int streamIndex = (ckid.at(0) - '0') * 10 + (ckid.at(1) - '0');
        if (streamIndex < 0 || streamIndex >= m_streams.size())
            continue;
        qint64 candidates[4] = {
            moviListPos + 8 + qint64(offset), // offset from the 'movi' fourcc
            moviDataPos + qint64(offset),
            moviListPos + qint64(offset),
            qint64(offset),
        };
        qint64 resolved = -1;
        for (qint64 cand : candidates) {
            if (cand < 0 || cand + 8 > m_file.size())
                continue;
            QByteArray check = m_file.readAt(cand, 8);
            if (check.size() < 8)
                continue;
            if (check.left(4) == ckid) {
                quint32 sz = quint32(quint8(check.at(4))) |
                             (quint32(quint8(check.at(5))) << 8) |
                             (quint32(quint8(check.at(6))) << 16) |
                             (quint32(quint8(check.at(7))) << 24);
                if (sz == size || size == 0) {
                    resolved = cand;
                    if (size == 0)
                        size = sz;
                    break;
                }
            }
        }
        if (resolved < 0)
            continue;
        Entry e;
        e.offset = resolved;
        e.size = size;
        e.stream = streamIndex;
        e.key = (flags & 0x10) != 0;
        m_index.append(e);
    }
    return true;
}

void AviDemuxer::assignTimestamps()
{
    m_videoKeys.clear();
    for (Stream &s : m_streams) {
        s.bytesSoFar = 0;
        s.frameCount = 0;
    }

    // VBR MP3 often leaves nAvgBytesPerSec at zero. Sum the audio payloads
    // and derive an average from the movie duration so timestamps still
    // advance instead of all collapsing to zero.
    for (const Entry &e : m_index) {
        if (e.stream < 0 || e.stream >= m_streams.size())
            continue;
        Stream &s = m_streams[e.stream];
        if (s.info.type == StreamInfo::Audio)
            s.bytesSoFar += e.size;
    }
    qint64 durationHint = m_durationUs;
    if (durationHint <= 0) {
        for (const Stream &s : m_streams) {
            if (s.info.type == StreamInfo::Video && s.frameDurationUs > 0)
                durationHint = qMax(durationHint, s.length * s.frameDurationUs);
        }
    }
    for (Stream &s : m_streams) {
        if (s.info.type == StreamInfo::Audio && s.avgBytesPerSec <= 0 &&
            s.bytesSoFar > 0 && durationHint > 0) {
            s.avgBytesPerSec = qMax<qint64>(1, s.bytesSoFar * 1000000 / durationHint);
        }
        s.bytesSoFar = 0;
    }

    for (int i = 0; i < m_index.size(); ++i) {
        Entry &e = m_index[i];
        if (e.stream < 0 || e.stream >= m_streams.size())
            continue;
        Stream &s = m_streams[e.stream];
        if (s.info.type == StreamInfo::Video) {
            e.pts = s.frameCount * s.frameDurationUs;
            ++s.frameCount;
            if (e.key)
                m_videoKeys.append(i);
        } else if (s.info.type == StreamInfo::Audio) {
            if (s.avgBytesPerSec > 0)
                e.pts = s.bytesSoFar * 1000000 / s.avgBytesPerSec;
            else
                e.pts = 0;
            s.bytesSoFar += e.size;
        }
    }
    // If the index did not mark keyframes, probe the first NAL of each video
    // chunk. This matters for OpenDML segments that have no idx1.
    if (m_videoKeys.isEmpty()) {
        for (int i = 0; i < m_index.size(); ++i) {
            const Entry &e = m_index[i];
            if (e.stream >= 0 && e.stream < m_streams.size() &&
                chunkHasKey(e.offset + 8, e.size, m_streams[e.stream])) {
                m_videoKeys.append(i);
            }
        }
    }
    if (m_videoKeys.isEmpty()) {
        for (int i = 0; i < m_index.size(); ++i) {
            const Entry &e = m_index[i];
            if (e.stream >= 0 && e.stream < m_streams.size() &&
                m_streams[e.stream].info.type == StreamInfo::Video)
                m_videoKeys.append(i);
        }
    }
}

void AviDemuxer::selectDefaultStreams()
{
    m_videoStream = -1;
    m_audioStream = -1;
    m_subtitleStream = -1;
    for (const Stream &s : m_streams) {
        if (s.info.type == StreamInfo::Video && m_videoStream < 0)
            m_videoStream = s.index;
        else if (s.info.type == StreamInfo::Audio && m_audioStream < 0)
            m_audioStream = s.index;
        else if (s.info.type == StreamInfo::Subtitle && m_subtitleStream < 0)
            m_subtitleStream = s.index;
        if (s.info.bitrate == 0 && s.info.type != StreamInfo::Video) {
            // nothing
        }
    }
}

QList<StreamInfo> AviDemuxer::streams() const
{
    QList<StreamInfo> out;
    for (const Stream &s : m_streams)
        out.append(s.info);
    return out;
}

bool AviDemuxer::readPacket(Packet &packet)
{
    while (!m_eof) {
        if (m_cursor >= m_index.size()) {
            m_eof = true;
            return false;
        }
        const Entry e = m_index[m_cursor++];
        if (e.stream < 0 || e.stream >= m_streams.size())
            continue;
        const Stream &s = m_streams[e.stream];
        if (e.stream != m_videoStream && e.stream != m_audioStream &&
            e.stream != m_subtitleStream)
            continue;
        if (e.size == 0)
            continue;
        QByteArray data = m_file.readAt(e.offset + 8, e.size);
        if (data.size() != int(e.size))
            continue;

        packet.stream = e.stream;
        packet.pts = e.pts;
        packet.dts = e.pts;
        packet.key = e.key;

        if (s.info.type == StreamInfo::Video) {
            if (s.info.video.codec == Codec::H264 || s.info.video.codec == Codec::HEVC) {
                if (isAnnexB(data)) {
                    packet.data = data;
                    if (annexBHasKey(data, s.info.video.codec))
                        packet.key = true;
                } else {
                    packet.data = lengthPrefixedToAnnexB(data, s.nalLengthSize,
                                                         s.paramSets, e.key);
                    if (lengthPrefixedHasKey(data, s.nalLengthSize, s.info.video.codec))
                        packet.key = true;
                }
            } else {
                // Unsupported video codec: report the packet as empty so the
                // backend can surface a clear "codec not supported" error.
                packet.data.clear();
            }
        } else if (s.info.type == StreamInfo::Audio) {
            packet.data = data;
            packet.key = true;
        } else {
            packet.data = data;
        }
        return true;
    }
    return false;
}

bool AviDemuxer::seek(qint64 targetUs)
{
    if (targetUs < 0)
        targetUs = 0;
    int entry = 0;
    if (m_videoStream >= 0 && !m_videoKeys.isEmpty()) {
        int lo = 0, hi = m_videoKeys.size() - 1;
        entry = m_videoKeys.first();
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (m_index[m_videoKeys[mid]].pts <= targetUs) {
                entry = m_videoKeys[mid];
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
    } else {
        int lo = 0, hi = m_index.size() - 1;
        entry = 0;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (m_index[mid].pts <= targetUs) {
                entry = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
    }
    m_cursor = entry;
    m_eof = false;
    return true;
}

} // namespace media
} // namespace dmr
