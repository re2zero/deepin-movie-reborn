// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tsdemuxer.h"
#include "h26x.h"

#include <QStringList>
#include <algorithm>
#include <cstring>

namespace dmr {
namespace media {

namespace {

const int kChunkSize = 1 << 20;

qint64 decodePts(const uchar *p)
{
    qint64 pts = (qint64(p[0] & 0x0e) << 29) |
                 (qint64(p[1]) << 22) |
                 (qint64(p[2] & 0xfe) << 14) |
                 (qint64(p[3]) << 7) |
                 (qint64(p[4]) >> 1);
    return pts * 100 / 9; // 90 kHz -> microseconds
}

Codec codecFromStreamType(int type)
{
    switch (type) {
    case 0x1b: return Codec::H264;
    case 0x24: return Codec::HEVC;
    case 0x0f: return Codec::AAC;
    case 0x03:
    case 0x04: return Codec::MP3;
    case 0x81: return Codec::AC3;
    case 0x87: return Codec::EAC3;
    case 0x82:
    case 0x85:
    case 0x86:
    case 0x8a: return Codec::DTS;
    default: return Codec::Unknown;
    }
}

QString codecNameForType(int type)
{
    switch (type) {
    case 0x1b: return QStringLiteral("H.264");
    case 0x24: return QStringLiteral("H.265");
    case 0x0f: return QStringLiteral("AAC");
    case 0x03:
    case 0x04: return QStringLiteral("MPEG audio");
    case 0x81: return QStringLiteral("AC-3");
    case 0x87: return QStringLiteral("E-AC-3");
    case 0x82:
    case 0x85:
    case 0x86:
    case 0x8a: return QStringLiteral("DTS");
    case 0x02: return QStringLiteral("MPEG-2 video");
    case 0x10: return QStringLiteral("MPEG-4 video");
    case 0x90: return QStringLiteral("PGS");
    default: return QStringLiteral("0x%1").arg(type, 2, 16, QLatin1Char('0'));
    }
}

} // namespace

TsDemuxer::~TsDemuxer() = default;

bool TsDemuxer::detectPacketSize()
{
    QByteArray head = m_file.readAt(0, 4096);
    if (head.size() < 400)
        return false;
    const uchar *p = reinterpret_cast<const uchar *>(head.constData());
    auto check = [&](int size, int syncOff) {
        int hits = 0;
        for (int i = syncOff, n = 0; i < head.size() && n < 8; i += size, ++n)
            if (p[i] == 0x47)
                ++hits;
        return hits >= 6;
    };
    if (p[0] == 0x47 && check(188, 0)) {
        m_packetSize = 188;
        m_syncOffset = 0;
        return true;
    }
    if (head.size() > 196 && p[4] == 0x47 && check(192, 4)) {
        m_packetSize = 192;
        m_syncOffset = 4;
        return true;
    }
    if (p[0] == 0x47 && check(204, 0)) {
        m_packetSize = 204;
        m_syncOffset = 0;
        return true;
    }
    return false;
}

bool TsDemuxer::open(const QString &path, QString *error)
{
    m_streams.clear();
    m_index.clear();
    m_pes.clear();
    m_lastRawPts.clear();
    m_chunk.clear();
    m_chunkPos = 0;
    m_readPos = 0;
    m_startPts = -1;
    m_maxPts = -1;
    m_durationUs = 0;
    m_eof = false;
    m_scanDone = false;
    m_pmtPid = -1;
    m_error.clear();

    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }
    m_fileSize = m_file.size();
    if (!detectPacketSize()) {
        m_error = QStringLiteral("not a valid MPEG-TS stream");
        if (error)
            *error = m_error;
        return false;
    }

    if (!scanForPrograms(0, m_fileSize)) {
        m_error = QStringLiteral("no PAT/PMT found");
        if (error)
            *error = m_error;
        return false;
    }
    if (!scanIndex(0, m_fileSize)) {
        if (error)
            *error = m_error;
        return false;
    }
    m_scanDone = true;
    selectDefaultStreams();
    return !m_streams.isEmpty();
}

QList<StreamInfo> TsDemuxer::streams() const
{
    QList<StreamInfo> out;
    for (auto it = m_streams.constBegin(); it != m_streams.constEnd(); ++it)
        out.append(it.value());
    return out;
}

bool TsDemuxer::scanForPrograms(qint64 from, qint64 to)
{
    QByteArray chunk;
    qint64 pos = from - (from % m_packetSize);
    while (pos < to && m_streams.isEmpty()) {
        qint64 want = qMin<qint64>(kChunkSize, to - pos);
        chunk = m_file.readAt(pos, want);
        if (chunk.isEmpty())
            break;
        for (int i = 0; i + m_packetSize <= chunk.size(); i += m_packetSize) {
            const uchar *p = reinterpret_cast<const uchar *>(chunk.constData()) + i;
            const uchar *pkt = p + m_syncOffset;
            if (pkt[0] != 0x47)
                continue;
            bool pusi = (pkt[1] & 0x40) != 0;
            int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
            if (!pusi)
                continue;
            int offset = m_syncOffset + 4;
            if (pkt[3] & 0x20) {
                int afl = pkt[offset];
                offset += 1 + afl;
            }
            if (offset >= m_packetSize)
                continue;
            const uchar *payload = pkt + offset;
            int payloadSize = m_packetSize - offset;
            if (pid == 0)
                parsePat(payload, payloadSize);
            else if (pid == m_pmtPid)
                parsePmt(payload, payloadSize);
            if (!m_streams.isEmpty())
                break;
        }
        pos += chunk.size();
    }
    return !m_streams.isEmpty() && m_pmtPid >= 0;
}

void TsDemuxer::parsePat(const uchar *payload, int size)
{
    if (size < 1)
        return;
    int pointer = payload[0];
    if (1 + pointer + 8 > size)
        return;
    const uchar *s = payload + 1 + pointer;
    int remaining = size - 1 - pointer;
    if (s[0] != 0x00)
        return;
    int sectionLength = ((s[1] & 0x0f) << 8) | s[2];
    if (sectionLength + 3 > remaining)
        return;
    int end = 3 + sectionLength - 4;
    for (int i = 8; i + 4 <= end; i += 4) {
        int program = (s[i] << 8) | s[i + 1];
        int pid = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
        if (program != 0 && pid > 0) {
            m_pmtPid = pid;
            break;
        }
    }
}

void TsDemuxer::parsePmt(const uchar *payload, int size)
{
    if (size < 1)
        return;
    int pointer = payload[0];
    if (1 + pointer + 12 > size)
        return;
    const uchar *s = payload + 1 + pointer;
    int remaining = size - 1 - pointer;
    if (s[0] != 0x02)
        return;
    int sectionLength = ((s[1] & 0x0f) << 8) | s[2];
    if (sectionLength + 3 > remaining)
        return;
    int programInfoLength = ((s[10] & 0x0f) << 8) | s[11];
    int pos = 12 + programInfoLength;
    int end = 3 + sectionLength - 4;
    while (pos + 5 <= end) {
        int streamType = s[pos];
        int pid = ((s[pos + 1] & 0x1f) << 8) | s[pos + 2];
        int esInfoLength = ((s[pos + 3] & 0x0f) << 8) | s[pos + 4];
        int descPos = pos + 5;
        int descEnd = qMin(end, descPos + esInfoLength);
        QString language;
        bool dvbSubtitle = false;
        bool pgs = false;
        while (descPos + 2 <= descEnd) {
            int tag = s[descPos];
            int len = s[descPos + 1];
            const uchar *d = s + descPos + 2;
            if (descPos + 2 + len > descEnd)
                break;
            if (tag == 0x0a && len >= 3) {
                QChar chars[3] = {QChar(d[0]), QChar(d[1]), QChar(d[2])};
                language = QString(chars, 3);
            } else if (tag == 0x59) {
                dvbSubtitle = true;
            }
            descPos += 2 + len;
        }

        StreamInfo info;
        info.index = pid;
        info.language = language;
        Codec codec = codecFromStreamType(streamType);
        if (codec == Codec::H264 || codec == Codec::HEVC) {
            info.type = StreamInfo::Video;
            info.video.codec = codec;
            info.video.codecName = codecNameForType(streamType);
        } else if (streamType == 0x90 || (streamType == 0x06 && dvbSubtitle)) {
            info.type = StreamInfo::Subtitle;
            info.subtitle.format = streamType == 0x90 ? QStringLiteral("pgs")
                                                      : QStringLiteral("dvb");
        } else if (codec == Codec::AAC || codec == Codec::MP3 || codec == Codec::AC3 ||
                   codec == Codec::EAC3 || codec == Codec::DTS) {
            info.type = StreamInfo::Audio;
            info.audio.codec = codec;
            info.audio.codecName = codecNameForType(streamType);
            if (codec == Codec::AC3 || codec == Codec::EAC3) {
                info.audio.sampleRate = 48000;
                info.audio.channels = 2;
            }
        } else if (streamType == 0x02 || streamType == 0x10 || streamType == 0xea) {
            info.type = StreamInfo::Video;
            info.video.codec = Codec::Unknown;
            info.video.codecName = codecNameForType(streamType);
        } else {
            pos += 5 + esInfoLength;
            continue;
        }
        m_streams.insert(pid, info);
        pos += 5 + esInfoLength;
    }
}

void TsDemuxer::parsePesHeader(const QByteArray &data, int pid, qint64 *pts, qint64 *dts,
                               int *payloadOffset)
{
    Q_UNUSED(pid)
    *pts = -1;
    *dts = -1;
    *payloadOffset = 0;
    if (data.size() < 9)
        return;
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    if (p[0] != 0 || p[1] != 0 || p[2] != 1)
        return;
    int flags = p[7];
    int headerLen = p[8];
    *payloadOffset = 9 + headerLen;
    if (*payloadOffset > data.size())
        *payloadOffset = data.size();
    if ((flags & 0x80) && data.size() >= 14)
        *pts = decodePts(p + 9);
    if ((flags & 0x40) && data.size() >= 19)
        *dts = decodePts(p + 14);
    else
        *dts = *pts;
}

qint64 TsDemuxer::unwrapPts(qint64 raw, int pid)
{
    if (raw < 0)
        return raw;
    auto it = m_lastRawPts.find(pid);
    qint64 offset = 0;
    if (it != m_lastRawPts.end()) {
        qint64 last = it.value();
        // PTS is a 33-bit field; detect wrap.
        if (raw < last - (qint64(1) << 32))
            offset = (last / (qint64(1) << 33) + 1) * (qint64(1) << 33);
        else
            offset = (last / (qint64(1) << 33)) * (qint64(1) << 33);
    }
    m_lastRawPts[pid] = offset + raw;
    return offset + raw;
}

bool TsDemuxer::scanIndex(qint64 from, qint64 to)
{
    m_index.clear();
    m_lastRawPts.clear();
    qint64 minPts = -1;
    qint64 maxPts = -1;
    QMap<int, qint64> lastAudioIndex;
    QMap<int, qint64> lastVideoIndex;
    QMap<int, bool> sawSps;

    auto processPayload = [&](int pid, const uchar *payload, int payloadSize) {
        if (payloadSize < 9)
            return;
        auto sit = m_streams.find(pid);
        if (sit == m_streams.end())
            return;
        StreamInfo &info = sit.value();

        // PES header.
        if (payload[0] != 0 || payload[1] != 0 || payload[2] != 1)
            return;
        int flags = payload[7];
        int headerLen = payload[8];
        int dataOff = 9 + headerLen;
        if (dataOff > payloadSize)
            return;
        qint64 pts = -1;
        if (flags & 0x80 && payloadSize >= 14)
            pts = decodePts(payload + 9);
        if (pts < 0)
            return;
        qint64 u = unwrapPts(pts, pid);
        if (minPts < 0 || u < minPts)
            minPts = u;
        if (u > maxPts)
            maxPts = u;

        if (info.type == StreamInfo::Video) {
            QByteArray payloadData(reinterpret_cast<const char *>(payload + dataOff),
                                   payloadSize - dataOff);
            const QList<QByteArray> nals = splitAnnexB(payloadData);
            bool key = false;
            if (!sawSps.value(pid, false)) {
                for (const QByteArray &nal : nals) {
                    if (info.video.codec == Codec::H264 && h264NalType(nal) == 7) {
                        H26xParamSets ps;
                        if (parseH264Sps(nal, &ps)) {
                            info.video.width = ps.width;
                            info.video.height = ps.height;
                            if (ps.fps > 0)
                                info.video.fps = ps.fps;
                            info.video.color = ps.color;
                            info.video.fullRange = ps.fullRange;
                        }
                        sawSps[pid] = true;
                    } else if (info.video.codec == Codec::HEVC && hevcNalType(nal) == 33) {
                        H26xParamSets ps;
                        if (parseHevcSps(nal, &ps)) {
                            info.video.width = ps.width;
                            info.video.height = ps.height;
                        }
                        sawSps[pid] = true;
                    }
                }
            }
            for (const QByteArray &nal : nals) {
                if (info.video.codec == Codec::H264 && h264NalType(nal) == 5) {
                    key = true;
                    break;
                }
                if (info.video.codec == Codec::HEVC) {
                    int t = hevcNalType(nal);
                    if (t >= 16 && t <= 23) {
                        key = true;
                        break;
                    }
                }
            }
            qint64 lastIndex = lastVideoIndex.value(pid, -100000000);
            if (key || u - lastIndex >= 2000000) {
                IndexEntry e;
                e.pts = u;
                e.key = key;
                e.pid = pid;
                m_index.append(e);
                lastVideoIndex[pid] = u;
            }
        } else if (info.type == StreamInfo::Audio) {
            qint64 last = lastAudioIndex.value(pid, -100000000);
            if (u - last >= 1000000) {
                IndexEntry e;
                e.pts = u;
                e.key = true;
                e.pid = pid;
                m_index.append(e);
                lastAudioIndex[pid] = u;
            }
        }
    };

    qint64 pos = from - (from % m_packetSize);
    while (pos < to) {
        qint64 want = qMin<qint64>(kChunkSize, to - pos);
        QByteArray chunk = m_file.readAt(pos, want);
        if (chunk.isEmpty())
            break;
        for (int i = 0; i + m_packetSize <= chunk.size(); i += m_packetSize) {
            const uchar *pkt = reinterpret_cast<const uchar *>(chunk.constData()) + i + m_syncOffset;
            if (pkt[0] != 0x47)
                continue;
            bool pusi = (pkt[1] & 0x40) != 0;
            int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
            if (pid == 0x1fff || !pusi)
                continue;
            if (!m_streams.contains(pid))
                continue;
            int offset = m_syncOffset + 4;
            if (pkt[3] & 0x20) {
                int afl = pkt[offset];
                offset += 1 + afl;
            }
            if (offset >= m_packetSize)
                continue;
            const uchar *payload = pkt + offset;
            int payloadSize = m_packetSize - offset;
            // Record the file offset of this TS packet for seeking.
            int before = m_index.size();
            processPayload(pid, payload, payloadSize);
            if (m_index.size() > before) {
                for (int k = before; k < m_index.size(); ++k)
                    m_index[k].offset = pos + i;
            }
        }
        pos += chunk.size();
    }

    if (minPts >= 0)
        m_startPts = minPts;
    else
        m_startPts = 0;
    if (maxPts >= m_startPts)
        m_durationUs = maxPts - m_startPts;
    for (IndexEntry &e : m_index)
        e.pts -= m_startPts;
    std::sort(m_index.begin(), m_index.end(), [](const IndexEntry &a, const IndexEntry &b) {
        return a.pts < b.pts;
    });
    if (m_durationUs <= 0 && !m_index.isEmpty())
        m_durationUs = m_index.last().pts;

    // Store the discovered width/height back into the stream map.
    return true;
}

void TsDemuxer::selectDefaultStreams()
{
    m_videoStream = -1;
    m_audioStream = -1;
    m_subtitleStream = -1;
    for (auto it = m_streams.constBegin(); it != m_streams.constEnd(); ++it) {
        if (it.value().type == StreamInfo::Video && m_videoStream < 0)
            m_videoStream = it.key();
        else if (it.value().type == StreamInfo::Audio && m_audioStream < 0)
            m_audioStream = it.key();
        else if (it.value().type == StreamInfo::Subtitle && m_subtitleStream < 0)
            m_subtitleStream = it.key();
    }
}

bool TsDemuxer::readTsPacket(QByteArray &packet)
{
    if (m_chunkPos + m_packetSize > m_chunk.size()) {
        if (m_readPos >= m_fileSize)
            return false;
        qint64 want = qMin<qint64>(kChunkSize, m_fileSize - m_readPos);
        want -= want % m_packetSize;
        if (want <= 0)
            return false;
        m_chunk = m_file.readAt(m_readPos, want);
        if (m_chunk.isEmpty())
            return false;
        m_readPos += m_chunk.size();
        m_chunkPos = 0;
        m_chunkStart = m_readPos - m_chunk.size();
    }
    if (m_chunkPos + m_packetSize > m_chunk.size())
        return false;
    packet = m_chunk.mid(m_chunkPos, m_packetSize);
    m_chunkPos += m_packetSize;
    return true;
}

bool TsDemuxer::readPacket(Packet &packet)
{
    while (!m_eof) {
        QByteArray ts;
        if (!readTsPacket(ts)) {
            m_eof = true;
            break;
        }
        const uchar *pkt = reinterpret_cast<const uchar *>(ts.constData()) + m_syncOffset;
        if (pkt[0] != 0x47)
            continue;
        bool pusi = (pkt[1] & 0x40) != 0;
        int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
        if (pid == 0x1fff || !m_streams.contains(pid))
            continue;
        if (pid != m_videoStream && pid != m_audioStream && pid != m_subtitleStream)
            continue;

        int offset = m_syncOffset + 4;
        if (pkt[3] & 0x20) {
            int afl = pkt[offset];
            offset += 1 + afl;
        }
        if (offset >= m_packetSize)
            continue;
        QByteArray payload(reinterpret_cast<const char *>(pkt + offset),
                           m_packetSize - offset);

        PesBuffer &buf = m_pes[pid];
        if (pusi) {
            QByteArray previous;
            if (buf.active) {
                previous = buf.data;
                buf.data.clear();
            }
            buf.pid = pid;
            buf.active = true;
            buf.data.append(payload);
            if (!previous.isEmpty()) {
                qint64 pts = -1, dts = -1;
                int dataOff = 0;
                parsePesHeader(previous, pid, &pts, &dts, &dataOff);
                if (pts >= 0 && dataOff < previous.size()) {
                    packet.stream = pid;
                    packet.pts = normalizePts(pts);
                    packet.dts = dts >= 0 ? normalizePts(dts) : packet.pts;
                    packet.key = true;
                    packet.data = previous.mid(dataOff);
                    return true;
                }
            }
        } else if (buf.active) {
            buf.data.append(payload);
        }
    }

    // EOF: flush the first non-empty PES buffer.
    for (auto it = m_pes.begin(); it != m_pes.end(); ++it) {
        PesBuffer &buf = it.value();
        if (!buf.active || buf.data.isEmpty())
            continue;
        qint64 pts = -1, dts = -1;
        int dataOff = 0;
        parsePesHeader(buf.data, it.key(), &pts, &dts, &dataOff);
        QByteArray data = buf.data.mid(dataOff);
        buf.active = false;
        buf.data.clear();
        if (pts < 0 || data.isEmpty())
            continue;
        packet.stream = it.key();
        packet.pts = normalizePts(pts);
        packet.dts = dts >= 0 ? normalizePts(dts) : packet.pts;
        packet.key = true;
        packet.data = data;
        return true;
    }
    return false;
}

bool TsDemuxer::seek(qint64 targetUs)
{
    if (targetUs < 0)
        targetUs = 0;
    if (m_index.isEmpty())
        return false;
    int chosen = 0;
    int lo = 0, hi = m_index.size() - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (m_index[mid].pts <= targetUs && m_index[mid].offset > 0) {
            chosen = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    // Prefer the closest keyframe entry at or before the target.
    for (int i = chosen; i >= 0; --i) {
        if (m_index[i].offset > 0 && m_index[i].key) {
            chosen = i;
            break;
        }
    }
    m_readPos = m_index[chosen].offset;
    m_chunk.clear();
    m_chunkPos = 0;
    m_pes.clear();
    m_eof = false;
    return true;
}

} // namespace media
} // namespace dmr
