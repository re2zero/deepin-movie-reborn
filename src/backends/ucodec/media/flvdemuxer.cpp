// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flvdemuxer.h"
#include "h26x.h"

#include <QStringList>
#include <algorithm>
#include <cstring>

namespace dmr {
namespace media {

namespace {

struct AmfValue {
    enum Type { Number, Bool, String, Object, Null, Undefined, StrictArray, EcmaArray, Date };
    Type type = Null;
    double number = 0;
    bool boolean = false;
    QString string;
    QMap<QString, AmfValue> object;
    QVector<AmfValue> array;
};

bool parseAmf(const QByteArray &d, int &pos, AmfValue &v, int depth = 0)
{
    if (depth > 16 || pos >= d.size())
        return false;
    quint8 marker = quint8(d.at(pos++));
    switch (marker) {
    case 0x00: {
        if (pos + 8 > d.size())
            return false;
        quint64 bits = 0;
        for (int i = 0; i < 8; ++i)
            bits = (bits << 8) | quint8(d.at(pos + i));
        pos += 8;
        double num;
        std::memcpy(&num, &bits, 8);
        v.type = AmfValue::Number;
        v.number = num;
        return true;
    }
    case 0x01:
        if (pos >= d.size())
            return false;
        v.type = AmfValue::Bool;
        v.boolean = quint8(d.at(pos++)) != 0;
        return true;
    case 0x02: {
        if (pos + 2 > d.size())
            return false;
        int len = (quint8(d.at(pos)) << 8) | quint8(d.at(pos + 1));
        pos += 2;
        if (pos + len > d.size())
            return false;
        v.type = AmfValue::String;
        v.string = QString::fromUtf8(d.mid(pos, len));
        pos += len;
        return true;
    }
    case 0x03:
    case 0x08: {
        if (marker == 0x08) {
            if (pos + 4 > d.size())
                return false;
            pos += 4; // ECMA array count (unreliable)
        }
        v.type = marker == 0x08 ? AmfValue::EcmaArray : AmfValue::Object;
        while (pos + 3 <= d.size()) {
            int len = (quint8(d.at(pos)) << 8) | quint8(d.at(pos + 1));
            pos += 2;
            if (len == 0 && pos < d.size() && quint8(d.at(pos)) == 0x09) {
                ++pos;
                return true;
            }
            if (pos + len > d.size())
                return false;
            QString key = QString::fromUtf8(d.mid(pos, len));
            pos += len;
            AmfValue child;
            if (!parseAmf(d, pos, child, depth + 1))
                return false;
            v.object.insert(key, child);
        }
        return true;
    }
    case 0x0A: {
        if (pos + 4 > d.size())
            return false;
        quint32 count = (quint32(quint8(d.at(pos))) << 24) |
                        (quint32(quint8(d.at(pos + 1))) << 16) |
                        (quint32(quint8(d.at(pos + 2))) << 8) |
                        quint32(quint8(d.at(pos + 3)));
        pos += 4;
        v.type = AmfValue::StrictArray;
        for (quint32 i = 0; i < count && i < 100000; ++i) {
            AmfValue child;
            if (!parseAmf(d, pos, child, depth + 1))
                return false;
            v.array.append(child);
        }
        return true;
    }
    case 0x05:
        v.type = AmfValue::Null;
        return true;
    case 0x06:
        v.type = AmfValue::Undefined;
        return true;
    case 0x0B:
        if (pos + 10 > d.size())
            return false;
        pos += 10;
        v.type = AmfValue::Date;
        return true;
    default:
        return false;
    }
}

double numberFrom(const AmfValue &v)
{
    if (v.type == AmfValue::Number)
        return v.number;
    if (v.type == AmfValue::Bool)
        return v.boolean ? 1.0 : 0.0;
    return 0.0;
}

} // namespace

FlvDemuxer::~FlvDemuxer() = default;

bool FlvDemuxer::open(const QString &path, QString *error)
{
    m_error.clear();
    m_metadata.clear();
    m_seekPoints.clear();
    m_video = StreamInfo();
    m_audio = StreamInfo();
    m_videoParams.clear();
    m_audioExtra.clear();
    m_hasVideo = m_hasAudio = false;
    m_durationUs = 0;
    m_indexScanPos = 0;
    m_indexScannedUs = -1;
    m_lastAudioIndexPts = -10000000;
    m_indexComplete = false;
    m_metadataIndex = false;
    m_eof = false;

    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }
    QByteArray header = m_file.readAt(0, 13);
    if (header.size() < 13 || header.left(3) != "FLV") {
        m_error = QStringLiteral("not an FLV file");
        if (error)
            *error = m_error;
        return false;
    }
    quint32 dataOffset = (quint32(quint8(header.at(5))) << 24) |
                         (quint32(quint8(header.at(6))) << 16) |
                         (quint32(quint8(header.at(7))) << 8) |
                         quint32(quint8(header.at(8)));
    if (dataOffset < 9 || dataOffset > quint32(m_file.size())) {
        m_error = QStringLiteral("bad FLV header");
        if (error)
            *error = m_error;
        return false;
    }
    m_dataStart = dataOffset + 4; // skip PreviousTagSize0
    m_pos = m_dataStart;
    m_indexScanPos = m_dataStart;

    // Scan the head for metadata and codec configuration records.
    qint64 scanLimit = qMin<qint64>(m_file.size(), m_dataStart + (4 << 20));
    bool gotScript = false;
    int scanned = 0;
    while (m_pos + 11 <= scanLimit && scanned++ < 200) {
        TagHeader tag;
        if (!readTagHeader(tag))
            break;
        if (tag.type == 18 && !gotScript) {
            parseScriptTag(tag);
            gotScript = true;
        } else if (tag.type == 9) {
            QByteArray head = m_file.readAt(tag.dataOffset, qMin(tag.dataSize, 8));
            if (head.size() >= 2 && (quint8(head.at(0)) & 0x0f) == 7) {
                int packetType = quint8(head.at(1));
                if (packetType == 0) {
                    QByteArray data = m_file.readAt(tag.dataOffset, tag.dataSize);
                    parseVideoConfig(data);
                }
            } else if (head.size() >= 2 && (quint8(head.at(0)) & 0x0f) == 12) {
                int packetType = quint8(head.at(1));
                if (packetType == 0) {
                    QByteArray data = m_file.readAt(tag.dataOffset, tag.dataSize);
                    parseVideoConfig(data);
                }
            }
        } else if (tag.type == 8) {
            QByteArray head = m_file.readAt(tag.dataOffset, qMin(tag.dataSize, 4));
            if (head.size() >= 2 && (quint8(head.at(0)) >> 4) == 10) {
                if (quint8(head.at(1)) == 0) {
                    QByteArray data = m_file.readAt(tag.dataOffset, tag.dataSize);
                    parseAudioConfig(data);
                }
            }
        }
        m_pos = tag.nextOffset;
    }

    m_pos = m_dataStart;
    selectDefaultStreams();

    if (!m_hasVideo && !m_hasAudio) {
        m_error = QStringLiteral("no playable FLV streams");
        if (error)
            *error = m_error;
        return false;
    }
    return true;
}

QList<StreamInfo> FlvDemuxer::streams() const
{
    QList<StreamInfo> out;
    if (m_hasVideo)
        out.append(m_video);
    if (m_hasAudio)
        out.append(m_audio);
    return out;
}

bool FlvDemuxer::readTagHeader(TagHeader &tag)
{
    return readTagHeaderAt(m_pos, tag);
}

bool FlvDemuxer::readTagHeaderAt(qint64 pos, TagHeader &tag)
{
    if (pos + 11 > m_file.size())
        return false;
    QByteArray h = m_file.readAt(pos, 11);
    if (h.size() < 11)
        return false;
    tag.type = quint8(h.at(0));
    tag.dataSize = (quint8(h.at(1)) << 16) | (quint8(h.at(2)) << 8) | quint8(h.at(3));
    tag.timestampMs = quint32((quint8(h.at(7)) << 24) | (quint8(h.at(4)) << 16) |
                              (quint8(h.at(5)) << 8) | quint8(h.at(6)));
    tag.dataOffset = pos + 11;
    tag.nextOffset = tag.dataOffset + tag.dataSize + 4;
    if (tag.dataSize < 0 || tag.nextOffset > m_file.size())
        return false;
    return true;
}

bool FlvDemuxer::parseScriptTag(const TagHeader &tag)
{
    QByteArray data = m_file.readAt(tag.dataOffset, tag.dataSize);
    int pos = 0;
    AmfValue name;
    if (!parseAmf(data, pos, name) || name.type != AmfValue::String ||
        name.string != QLatin1String("onMetaData"))
        return false;
    AmfValue meta;
    if (!parseAmf(data, pos, meta))
        return false;

    for (auto it = meta.object.constBegin(); it != meta.object.constEnd(); ++it) {
        const QString &key = it.key();
        const AmfValue &v = it.value();
        if (key == QLatin1String("duration")) {
            m_durationUs = qint64(numberFrom(v) * 1000000.0);
        } else if (key == QLatin1String("width")) {
            m_video.video.width = int(numberFrom(v));
        } else if (key == QLatin1String("height")) {
            m_video.video.height = int(numberFrom(v));
        } else if (key == QLatin1String("framerate")) {
            m_video.video.fps = numberFrom(v);
        } else if (key == QLatin1String("videocodecid")) {
            int id = int(numberFrom(v));
            if (id == 7) {
                m_video.video.codec = Codec::H264;
                m_video.video.codecName = QStringLiteral("H.264");
                m_hasVideo = true;
            } else if (id == 12) {
                m_video.video.codec = Codec::HEVC;
                m_video.video.codecName = QStringLiteral("H.265");
                m_hasVideo = true;
            } else if (id > 0) {
                m_video.video.codecName = QStringLiteral("FLV codec %1").arg(id);
                m_hasVideo = true;
            }
        } else if (key == QLatin1String("audiocodecid")) {
            int id = int(numberFrom(v));
            if (id == 10) {
                m_audio.audio.codec = Codec::AAC;
                m_audio.audio.codecName = QStringLiteral("AAC");
                m_hasAudio = true;
            } else if (id == 2) {
                m_audio.audio.codec = Codec::MP3;
                m_audio.audio.codecName = QStringLiteral("MP3");
                m_hasAudio = true;
            } else if (id > 0) {
                m_audio.audio.codecName = QStringLiteral("FLV audio %1").arg(id);
                m_hasAudio = true;
            }
        } else if (key == QLatin1String("audiosamplerate")) {
            m_audio.audio.sampleRate = int(numberFrom(v));
        } else if (key == QLatin1String("audiosamplesize")) {
            m_audio.audio.bitsPerSample = int(numberFrom(v));
        } else if (key == QLatin1String("stereo")) {
            m_audio.audio.channels = numberFrom(v) != 0 ? 2 : 1;
        } else if (key == QLatin1String("keyframes")) {
            const AmfValue &kf = v;
            if (kf.type == AmfValue::Object) {
                const AmfValue times = kf.object.value(QStringLiteral("times"));
                const AmfValue positions = kf.object.value(QStringLiteral("filepositions"));
                const int n = qMin(times.array.size(), positions.array.size());
                for (int i = 0; i < n; ++i) {
                    qint64 pts = qint64(numberFrom(times.array[i]) * 1000000.0);
                    qint64 pos = qint64(numberFrom(positions.array[i]));
                    if (pos > 0) {
                        addSeekPoint(pts, pos, true);
                        m_metadataIndex = true;
                    }
                }
            }
        }
    }
    return true;
}

bool FlvDemuxer::parseVideoConfig(const QByteArray &data)
{
    if (data.size() < 5)
        return false;
    int codecId = quint8(data.at(0)) & 0x0f;
    int packetType = quint8(data.at(1));
    if (packetType != 0)
        return false;
    QByteArray config = data.mid(5);
    if (codecId == 7) {
        m_video.type = StreamInfo::Video;
        m_video.video.codec = Codec::H264;
        m_video.video.codecName = QStringLiteral("H.264");
        m_video.video.extradata = config;
        m_video.video.nalLengthSize = avcCNalLengthSize(config);
        H26xParamSets ps;
        parseAvcC(config, &ps);
        m_videoParams = ps.annexB;
        if (ps.width > 0) {
            m_video.video.width = h26xDisplayWidth(ps.width, ps);
            m_video.video.height = ps.height;
        }
        if (ps.fps > 0)
            m_video.video.fps = ps.fps;
        if (ps.hasColorInfo) {
            m_video.video.color = ps.color;
            m_video.video.fullRange = ps.fullRange;
        } else {
            m_video.video.color = defaultColorSpace(m_video.video.width,
                                                     m_video.video.height);
        }
        m_hasVideo = true;
        return true;
    }
    if (codecId == 12) {
        m_video.type = StreamInfo::Video;
        m_video.video.codec = Codec::HEVC;
        m_video.video.codecName = QStringLiteral("H.265");
        m_video.video.extradata = config;
        m_video.video.nalLengthSize = hvcCNalLengthSize(config);
        H26xParamSets ps;
        parseHvcC(config, &ps);
        m_videoParams = ps.annexB;
        if (ps.width > 0) {
            m_video.video.width = ps.width;
            m_video.video.height = ps.height;
        }
        m_video.video.color = defaultColorSpace(m_video.video.width,
                                                 m_video.video.height);
        m_hasVideo = true;
        return true;
    }
    return false;
}

bool FlvDemuxer::parseAudioConfig(const QByteArray &data)
{
    if (data.size() < 2)
        return false;
    int format = quint8(data.at(0)) >> 4;
    if (format != 10)
        return false;
    if (quint8(data.at(1)) != 0)
        return false;
    QByteArray asc = data.mid(2);
    if (asc.isEmpty())
        return false;
    m_audio.type = StreamInfo::Audio;
    m_audio.audio.codec = Codec::AAC;
    m_audio.audio.codecName = QStringLiteral("AAC");
    m_audio.audio.extradata = asc;
    int srIndex = ((quint8(asc.at(0)) & 0x07) << 1) |
                  (asc.size() > 1 ? (quint8(asc.at(1)) >> 7) : 0);
    int chConfig = asc.size() > 1 ? ((quint8(asc.at(1)) >> 3) & 0x0f) : 0;
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000,
                                24000, 22050, 16000, 12000, 11025, 8000, 7350};
    if (m_audio.audio.sampleRate <= 0 && srIndex < 13)
        m_audio.audio.sampleRate = rates[srIndex];
    if (m_audio.audio.channels <= 0) {
        static const int chans[] = {0, 1, 2, 3, 4, 5, 6, 8};
        if (chConfig > 0 && chConfig < 8)
            m_audio.audio.channels = chans[chConfig];
    }
    m_hasAudio = true;
    return true;
}

void FlvDemuxer::addSeekPoint(qint64 pts, qint64 pos, bool key)
{
    SeekPoint p;
    p.pts = pts;
    p.pos = pos;
    p.key = key;
    int i = m_seekPoints.size();
    while (i > 0 && m_seekPoints[i - 1].pts > pts)
        --i;
    m_seekPoints.insert(i, p);
}

void FlvDemuxer::selectDefaultStreams()
{
    m_videoStream = -1;
    m_audioStream = -1;
    m_subtitleStream = -1;
    if (m_hasVideo) {
        m_video.type = StreamInfo::Video;
        m_video.index = 0;
        m_videoStream = 0;
    }
    if (m_hasAudio) {
        m_audio.type = StreamInfo::Audio;
        m_audio.index = 1;
        m_audioStream = 1;
    }
}

void FlvDemuxer::ensureSeekIndex(qint64 targetUs)
{
    if (m_indexComplete || m_metadataIndex || m_indexScannedUs >= targetUs)
        return;

    qint64 pos = m_indexScanPos > 0 ? m_indexScanPos : m_dataStart;
    while (pos + 11 <= m_file.size()) {
        TagHeader tag;
        if (!readTagHeaderAt(pos, tag)) {
            m_indexComplete = true;
            break;
        }
        const qint64 pts = qint64(tag.timestampMs) * 1000;
        if (tag.type == 9) {
            const QByteArray head = m_file.readAt(tag.dataOffset, qMin(tag.dataSize, 5));
            if (head.size() >= 2) {
                const int frameType = (quint8(head.at(0)) >> 4) & 0x0f;
                const int packetType = quint8(head.at(1));
                if (frameType == 1 && packetType != 0)
                    addSeekPoint(pts, pos, true);
            }
        } else if (tag.type == 8 && !m_hasVideo) {
            if (pts - m_lastAudioIndexPts >= 1000000) {
                addSeekPoint(pts, pos, false);
                m_lastAudioIndexPts = pts;
            }
        }
        pos = tag.nextOffset;
        m_indexScanPos = pos;
        m_indexScannedUs = pts;
        if (pts > targetUs)
            break;
    }
    if (m_indexScanPos + 11 > m_file.size())
        m_indexComplete = true;
}

qint64 FlvDemuxer::findSeekPos(qint64 targetUs) const
{
    qint64 best = m_dataStart;
    for (const SeekPoint &p : m_seekPoints) {
        if (p.pts > targetUs)
            break;
        if (m_hasVideo && !p.key)
            continue;
        if (p.pos >= m_dataStart && p.pos < m_file.size())
            best = p.pos;
    }
    return best;
}

bool FlvDemuxer::readPacket(Packet &packet)
{
    while (!m_eof) {
        if (m_pos + 11 > m_file.size()) {
            m_eof = true;
            return false;
        }
        TagHeader tag;
        if (!readTagHeader(tag)) {
            m_eof = true;
            return false;
        }
        m_pos = tag.nextOffset;
        if (tag.type == 18)
            continue;

        if (tag.type == 9) {
            QByteArray data = m_file.readAt(tag.dataOffset, tag.dataSize);
            if (data.size() < 5)
                continue;
            int frameType = (quint8(data.at(0)) >> 4) & 0x0f;
            int codecId = quint8(data.at(0)) & 0x0f;
            int packetType = quint8(data.at(1));
            if (packetType == 0)
                continue; // sequence header
            if (codecId != 7 && codecId != 12)
                continue;
            qint32 cts = qint32((quint32(quint8(data.at(2))) << 16) |
                                (quint32(quint8(data.at(3))) << 8) |
                                quint32(quint8(data.at(4))));
            if (cts & 0x800000)
                cts |= qint32(0xff000000);
            QByteArray payload = data.mid(5);
            packet.stream = 0;
            packet.pts = qint64(tag.timestampMs) * 1000 + qint64(cts) * 1000;
            packet.dts = qint64(tag.timestampMs) * 1000;
            packet.key = frameType == 1;
            if (codecId == 7) {
                packet.data = lengthPrefixedToAnnexB(payload, m_video.video.nalLengthSize,
                                                     m_videoParams, packet.key);
            } else {
                packet.data = lengthPrefixedToAnnexB(payload, m_video.video.nalLengthSize,
                                                     m_videoParams, packet.key);
            }
            m_durationUs = qMax(m_durationUs, packet.pts);
            if (packet.stream == m_videoStream || packet.stream == m_audioStream)
                return true;
            continue;
        }

        if (tag.type == 8) {
            QByteArray data = m_file.readAt(tag.dataOffset, tag.dataSize);
            if (data.size() < 1)
                continue;
            int format = quint8(data.at(0)) >> 4;
            QByteArray payload;
            if (format == 10) { // AAC
                if (data.size() < 2 || quint8(data.at(1)) != 1)
                    continue;
                payload = data.mid(2);
            } else {
                payload = data.mid(1);
            }
            packet.stream = 1;
            packet.pts = qint64(tag.timestampMs) * 1000;
            packet.dts = packet.pts;
            packet.key = true;
            packet.data = payload;
            m_durationUs = qMax(m_durationUs, packet.pts);
            if (packet.stream == m_videoStream || packet.stream == m_audioStream)
                return true;
            continue;
        }
    }
    return false;
}

bool FlvDemuxer::seek(qint64 targetUs)
{
    targetUs = qMax<qint64>(0, targetUs);
    ensureSeekIndex(targetUs);
    m_pos = findSeekPos(targetUs);
    m_eof = false;
    return true;
}

} // namespace media
} // namespace dmr
