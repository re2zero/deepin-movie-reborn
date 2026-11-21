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
const int kTsPacketLen = 188;
const qint64 kPtsModulus = (qint64(1) << 33) * 100 / 9; // 33-bit 90 kHz clock in us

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

bool parseAdtsHeader(const uchar *p, int size, int *rate, int *channels)
{
    if (!p || size < 7 || p[0] != 0xff || (p[1] & 0xf6) != 0xf0)
        return false;
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                22050, 16000, 12000, 11025, 8000, 7350};
    static const int chans[] = {0, 1, 2, 3, 4, 5, 6, 8};
    const int rateIndex = (p[2] >> 2) & 0x0f;
    const int channelConfig = ((p[2] & 0x01) << 2) | ((p[3] >> 6) & 0x03);
    if (rateIndex < 13)
        *rate = rates[rateIndex];
    if (channelConfig > 0 && channelConfig < 8)
        *channels = chans[channelConfig];
    return true;
}

// Private PES streams (stream_type 0x06) are common for AAC/AC-3/DTS in
// Blu-ray and broadcast captures. Identify them from the first PES payload
// when the PMT does not carry a registration descriptor.
void probeAudioHeader(StreamInfo *info, const uchar *p, int size)
{
    if (!info || info->type != StreamInfo::Audio)
        return;
    int rate = 0;
    int channels = 0;
    if (parseAdtsHeader(p, size, &rate, &channels)) {
        info->audio.codec = Codec::AAC;
        info->audio.codecName = QStringLiteral("AAC");
        if (info->audio.sampleRate <= 0)
            info->audio.sampleRate = rate;
        if (info->audio.channels <= 0)
            info->audio.channels = channels;
        return;
    }
    if (info->audio.codec != Codec::Unknown)
        return;
    if (size >= 2 && p[0] == 0x0b && p[1] == 0x77) {
        const int bsid = size >= 6 ? ((p[5] >> 3) & 0x1f) : 8;
        info->audio.codec = bsid > 10 ? Codec::EAC3 : Codec::AC3;
        info->audio.codecName = bsid > 10 ? QStringLiteral("E-AC-3")
                                          : QStringLiteral("AC-3");
        info->audio.sampleRate = 48000;
        info->audio.channels = 2;
    } else if (size >= 4 && p[0] == 0x7f && p[1] == 0xfe &&
               p[2] == 0x80 && p[3] == 0x01) {
        info->audio.codec = Codec::DTS;
        info->audio.codecName = QStringLiteral("DTS");
        info->audio.sampleRate = 48000;
        info->audio.channels = 2;
    } else if (size >= 4 && p[0] == 0xff && (p[1] & 0xe0) == 0xe0 &&
               ((p[1] >> 1) & 0x03) != 0) {
        info->audio.codec = Codec::MP3;
        info->audio.codecName = QStringLiteral("MPEG audio");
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
    m_psiBuffers.clear();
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

    // Index the head of the file eagerly (enough for fast startup and short
    // seeks) and a tail window for the duration. The rest is indexed lazily
    // when a seek lands beyond the scanned region, so opening a multi-gigabyte
    // capture does not read the whole file.
    m_scanPtsState.clear();
    m_indexScanPos = 0;
    m_indexScannedUs = -1;
    m_indexComplete = false;
    m_startPts = -1;
    m_maxPts = -1;

    const qint64 headBytes = qMin<qint64>(m_fileSize, 4 << 20);
    QVector<IndexEntry> headIndex;
    qint64 headMax = -1;
    qint64 headNext = 0;
    bool reachedEnd = false;
    scanIndexRange(0, headBytes, -1, &headIndex, true, &headMax, &headNext, &reachedEnd);
    m_indexScanPos = headNext;
    m_indexComplete = reachedEnd || headBytes >= m_fileSize;

    if (!m_indexComplete) {
        const qint64 tailBytes = qMin<qint64>(m_fileSize, 4 << 20);
        qint64 tailStart = m_fileSize - tailBytes;
        tailStart -= tailStart % m_packetSize;
        QMap<int, qint64> savedState = m_scanPtsState;
        m_scanPtsState.clear();
        QVector<IndexEntry> tailIndex;
        qint64 tailMax = -1;
        qint64 tailNext = 0;
        bool tailEnd = false;
        scanIndexRange(tailStart, m_fileSize, -1, &tailIndex, false,
                       &tailMax, &tailNext, &tailEnd);
        m_scanPtsState = savedState;
    }

    if (m_startPts < 0)
        m_startPts = 0;
    for (IndexEntry &e : headIndex)
        e.pts -= m_startPts;
    m_index = headIndex;
    std::sort(m_index.begin(), m_index.end(), [](const IndexEntry &a, const IndexEntry &b) {
        return a.pts < b.pts;
    });
    m_indexScannedUs = headMax >= 0 ? qMax<qint64>(0, headMax - m_startPts) : 0;
    if (m_maxPts > m_startPts)
        m_durationUs = m_maxPts - m_startPts;
    else if (!m_index.isEmpty())
        m_durationUs = m_index.last().pts;

    m_scanDone = true;
    m_lastRawPts.clear();
    selectDefaultStreams();
    return !m_streams.isEmpty() && !m_index.isEmpty();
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
        want -= want % m_packetSize;
        if (want <= 0)
            break;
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
            if (pid != 0 && pid != m_pmtPid)
                continue;
            const int tsEnd = kTsPacketLen;
            int offset = 4;
            if (pkt[3] & 0x20) {
                if (offset >= tsEnd)
                    continue;
                int afl = pkt[offset];
                offset += 1 + afl;
            }
            if (offset >= tsEnd)
                continue;
            const uchar *payload = pkt + offset;
            int payloadSize = tsEnd - offset;
            handlePsiPacket(pid, pusi, payload, payloadSize);
            if (!m_streams.isEmpty())
                break;
        }
        pos += chunk.size();
    }
    return !m_streams.isEmpty() && m_pmtPid >= 0;
}

void TsDemuxer::handlePsiPacket(int pid, bool pusi, const uchar *payload, int size)
{
    if (pid < 0 || (pid != 0 && pid != m_pmtPid) || size <= 0)
        return;

    QByteArray &buffer = m_psiBuffers[pid];
    if (pusi) {
        const int pointer = payload[0];
        if (pointer + 1 > size) {
            buffer.clear();
            return;
        }
        // Bytes before the pointer field finish a section that started in an
        // earlier packet; the new section starts right after it.
        if (!buffer.isEmpty()) {
            buffer.append(reinterpret_cast<const char *>(payload) + 1, pointer);
            consumePsiSections(pid, &buffer, true);
        }
        buffer = QByteArray(reinterpret_cast<const char *>(payload) + 1 + pointer,
                            size - 1 - pointer);
    } else {
        if (buffer.isEmpty())
            return;
        buffer.append(reinterpret_cast<const char *>(payload), size);
    }
    consumePsiSections(pid, &buffer, false);
}

void TsDemuxer::consumePsiSections(int pid, QByteArray *buffer, bool discardPartial)
{
    while (buffer->size() >= 3) {
        const uchar *s = reinterpret_cast<const uchar *>(buffer->constData());
        const int sectionLength = ((s[1] & 0x0f) << 8) | s[2];
        const int total = 3 + sectionLength;
        if (sectionLength < 4 || total > 4096) {
            buffer->clear();
            return;
        }
        if (buffer->size() < total) {
            if (discardPartial)
                buffer->clear();
            return;
        }
        if (pid == 0)
            parsePatSection(s, total);
        else
            parsePmtSection(s, total);
        buffer->remove(0, total);
    }
    if (buffer->size() > 8192)
        buffer->clear();
}

void TsDemuxer::parsePatSection(const uchar *s, int size)
{
    if (size < 8 || s[0] != 0x00)
        return;
    const int end = size - 4; // strip CRC
    for (int i = 8; i + 4 <= end; i += 4) {
        int program = (s[i] << 8) | s[i + 1];
        int pid = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
        if (program != 0 && pid > 0) {
            m_pmtPid = pid;
            break;
        }
    }
}

void TsDemuxer::parsePmtSection(const uchar *s, int size)
{
    if (size < 12 || s[0] != 0x02)
        return;
    const int programInfoLength = ((s[10] & 0x0f) << 8) | s[11];
    int pos = 12 + programInfoLength;
    const int end = size - 4; // strip CRC
    while (pos + 5 <= end) {
        int streamType = s[pos];
        int pid = ((s[pos + 1] & 0x1f) << 8) | s[pos + 2];
        int esInfoLength = ((s[pos + 3] & 0x0f) << 8) | s[pos + 4];
        int descPos = pos + 5;
        int descEnd = qMin(end, descPos + esInfoLength);
        QString language;
        bool dvbSubtitle = false;
        int privateType = -1;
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
            } else if (tag == 0x6a) {
                privateType = 0x81; // AC-3 descriptor
            } else if (tag == 0x7a) {
                privateType = 0x87; // E-AC-3 descriptor
            } else if (tag == 0x7b) {
                privateType = 0x82; // DTS descriptor
            } else if (tag == 0x05 && len >= 4) {
                const QByteArray format(reinterpret_cast<const char *>(d), 4);
                if (format == "AC-3")
                    privateType = 0x81;
                else if (format == "EAC3")
                    privateType = 0x87;
                else if (format == "DTS1" || format == "DTS2" || format == "DTS3" ||
                         format == "dtsc" || format == "dtse")
                    privateType = 0x82;
            }
            descPos += 2 + len;
        }

        if (streamType == 0x06 && !dvbSubtitle) {
            if (privateType >= 0) {
                streamType = privateType;
            } else {
                // Keep it as an audio candidate; the first PES payload is
                // probed for ADTS/AC-3/DTS sync in scanIndexRange().
                StreamInfo priv;
                priv.index = pid;
                priv.language = language;
                priv.type = StreamInfo::Audio;
                priv.audio.codec = Codec::Unknown;
                priv.audio.codecName = QStringLiteral("private");
                m_streams.insert(pid, priv);
                pos += 5 + esInfoLength;
                continue;
            }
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
    return unwrapPts(raw, pid, &m_lastRawPts);
}

qint64 TsDemuxer::unwrapPts(qint64 raw, int pid, QMap<int, qint64> *state)
{
    if (raw < 0)
        return raw;
    auto it = state->find(pid);
    qint64 unwrapped = raw;
    if (it != state->end()) {
        const qint64 last = it.value();
        unwrapped = last - (last % kPtsModulus) + raw;
        if (unwrapped - last > kPtsModulus / 2)
            unwrapped -= kPtsModulus;
        else if (last - unwrapped > kPtsModulus / 2)
            unwrapped += kPtsModulus;
    }
    (*state)[pid] = unwrapped;
    return unwrapped;
}

bool TsDemuxer::scanIndexRange(qint64 from, qint64 to, qint64 stopUs,
                               QVector<IndexEntry> *entries, bool firstSegment,
                               qint64 *scannedMaxPts, qint64 *nextPos,
                               bool *reachedEnd)
{
    if (scannedMaxPts)
        *scannedMaxPts = -1;
    if (reachedEnd)
        *reachedEnd = false;
    if (!entries)
        return false;

    QMap<int, qint64> lastAudioIndex;
    QMap<int, qint64> lastVideoIndex;
    QMap<int, bool> sawSps;

    auto processPayload = [&](int pid, const uchar *payload, int payloadSize) -> qint64 {
        if (payloadSize < 9)
            return -1;
        auto sit = m_streams.find(pid);
        if (sit == m_streams.end())
            return -1;
        StreamInfo &info = sit.value();

        // PES header.
        if (payload[0] != 0 || payload[1] != 0 || payload[2] != 1)
            return -1;
        int flags = payload[7];
        int headerLen = payload[8];
        int dataOff = 9 + headerLen;
        if (dataOff > payloadSize)
            return -1;
        qint64 pts = -1;
        if (flags & 0x80 && payloadSize >= 14)
            pts = decodePts(payload + 9);
        if (pts < 0)
            return -1;
        if (info.type == StreamInfo::Audio &&
            (info.audio.codec == Codec::Unknown ||
             (info.audio.codec == Codec::AAC &&
              (info.audio.sampleRate <= 0 || info.audio.channels <= 0)))) {
            probeAudioHeader(&info, payload + dataOff, payloadSize - dataOff);
        }
        const qint64 u = unwrapPts(pts, pid, &m_scanPtsState);
        if (firstSegment && (m_startPts < 0 || u < m_startPts))
            m_startPts = u;
        if (u > m_maxPts)
            m_maxPts = u;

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
                            info.video.width = h26xDisplayWidth(ps.width, ps);
                            info.video.height = ps.height;
                            if (ps.fps > 0)
                                info.video.fps = ps.fps;
                            if (ps.hasColorInfo) {
                                info.video.color = ps.color;
                                info.video.fullRange = ps.fullRange;
                            } else {
                                info.video.color = defaultColorSpace(info.video.width,
                                                                     info.video.height);
                            }
                        }
                        sawSps[pid] = true;
                    } else if (info.video.codec == Codec::HEVC && hevcNalType(nal) == 33) {
                        H26xParamSets ps;
                        if (parseHevcSps(nal, &ps)) {
                            info.video.width = h26xDisplayWidth(ps.width, ps);
                            info.video.height = ps.height;
                            if (ps.fps > 0)
                                info.video.fps = ps.fps;
                            if (ps.hasColorInfo) {
                                info.video.color = ps.color;
                                info.video.fullRange = ps.fullRange;
                            } else {
                                info.video.color = defaultColorSpace(info.video.width,
                                                                     info.video.height);
                            }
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
                entries->append(e);
                lastVideoIndex[pid] = u;
            }
        } else if (info.type == StreamInfo::Audio) {
            qint64 last = lastAudioIndex.value(pid, -100000000);
            if (u - last >= 1000000) {
                IndexEntry e;
                e.pts = u;
                e.key = true;
                e.pid = pid;
                entries->append(e);
                lastAudioIndex[pid] = u;
            }
        }
        return u;
    };

    // Chunks must be packet aligned, otherwise every chunk after the first one
    // starts in the middle of a TS packet and all sync checks fail.
    qint64 pos = from - (from % m_packetSize);
    qint64 coveredMax = -1;
    bool stopped = false;
    while (pos < to) {
        qint64 want = qMin<qint64>(kChunkSize, to - pos);
        want -= want % m_packetSize;
        if (want <= 0)
            break;
        QByteArray chunk = m_file.readAt(pos, want);
        if (chunk.isEmpty())
            break;
        qint64 chunkMax = -1;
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
            const int tsEnd = kTsPacketLen;
            int offset = 4;
            if (pkt[3] & 0x20) {
                if (offset >= tsEnd)
                    continue;
                int afl = pkt[offset];
                offset += 1 + afl;
            }
            if (offset >= tsEnd)
                continue;
            const uchar *payload = pkt + offset;
            int payloadSize = tsEnd - offset;
            // Record the file offset of this TS packet for seeking.
            int before = entries->size();
            const qint64 u = processPayload(pid, payload, payloadSize);
            if (u > chunkMax)
                chunkMax = u;
            if (entries->size() > before) {
                for (int k = before; k < entries->size(); ++k)
                    (*entries)[k].offset = pos + i;
            }
        }
        pos += chunk.size();
        if (chunkMax > coveredMax)
            coveredMax = chunkMax;
        if (stopUs >= 0 && chunkMax > stopUs) {
            stopped = true;
            break;
        }
    }

    if (scannedMaxPts)
        *scannedMaxPts = coveredMax;
    if (nextPos)
        *nextPos = pos;
    if (reachedEnd)
        *reachedEnd = !stopped && pos >= m_fileSize;
    return true;
}

void TsDemuxer::ensureSeekIndex(qint64 targetUs)
{
    if (m_indexComplete || m_indexScannedUs >= targetUs)
        return;

    QVector<IndexEntry> more;
    qint64 scannedMax = -1;
    qint64 nextPos = m_indexScanPos;
    bool reachedEnd = false;
    scanIndexRange(m_indexScanPos, m_fileSize, targetUs + m_startPts,
                   &more, false, &scannedMax, &nextPos, &reachedEnd);
    m_indexScanPos = nextPos;
    if (reachedEnd)
        m_indexComplete = true;
    for (IndexEntry &e : more)
        e.pts -= m_startPts;
    if (scannedMax >= 0)
        m_indexScannedUs = qMax(m_indexScannedUs, scannedMax - m_startPts);
    if (!more.isEmpty()) {
        m_index.append(more);
        std::sort(m_index.begin(), m_index.end(), [](const IndexEntry &a, const IndexEntry &b) {
            return a.pts < b.pts;
        });
    }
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

int TsDemuxer::declaredPesSize(const QByteArray &data) const
{
    if (data.size() < 6)
        return -1;
    const int length = (quint8(data.at(4)) << 8) | quint8(data.at(5));
    // A zero length means the PES runs until the next start code (video).
    return length > 0 ? 6 + length : -1;
}

bool TsDemuxer::emitPes(int pid, PesBuffer *buffer, Packet *packet)
{
    QByteArray data = buffer->data;
    if (buffer->declaredSize > 0 && data.size() > buffer->declaredSize)
        data.truncate(buffer->declaredSize);
    buffer->active = false;
    buffer->data.clear();
    buffer->declaredSize = -1;

    qint64 pts = -1;
    qint64 dts = -1;
    int dataOff = 0;
    parsePesHeader(data, pid, &pts, &dts, &dataOff);
    if (pts < 0 || dataOff >= data.size())
        return false;

    const qint64 uPts = unwrapPts(pts, pid);
    const qint64 uDts = dts >= 0 ? uPts + (dts - pts) : uPts;
    packet->stream = pid;
    packet->pts = normalizePts(uPts);
    packet->dts = normalizePts(uDts);
    packet->key = true;
    packet->data = data.mid(dataOff);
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

        int offset = 4;
        const int tsEnd = kTsPacketLen;
        if (pkt[3] & 0x20) {
            if (offset >= tsEnd)
                continue;
            int afl = pkt[offset];
            offset += 1 + afl;
        }
        if (offset >= tsEnd)
            continue;
        QByteArray payload(reinterpret_cast<const char *>(pkt + offset),
                           tsEnd - offset);

        PesBuffer &buf = m_pes[pid];
        if (pusi) {
            QByteArray previous;
            int previousSize = -1;
            if (buf.active) {
                previous = buf.data;
                previousSize = buf.declaredSize;
                buf.data.clear();
            }
            buf.pid = pid;
            buf.active = true;
            buf.data = payload;
            buf.declaredSize = declaredPesSize(payload);

            if (!previous.isEmpty()) {
                PesBuffer old;
                old.data = previous;
                old.declaredSize = previousSize;
                if (emitPes(pid, &old, &packet))
                    return true;
            }
            // Subtitle and audio PES packets can be short enough to complete
            // without waiting for the next start code.
            if (buf.declaredSize > 0 && buf.data.size() >= buf.declaredSize) {
                if (emitPes(pid, &buf, &packet))
                    return true;
            }
        } else if (buf.active) {
            buf.data.append(payload);
            if (buf.declaredSize > 0 && buf.data.size() >= buf.declaredSize) {
                if (emitPes(pid, &buf, &packet))
                    return true;
            }
        }
    }

    // EOF: flush the first non-empty PES buffer.
    for (auto it = m_pes.begin(); it != m_pes.end(); ++it) {
        PesBuffer &buf = it.value();
        if (!buf.active || buf.data.isEmpty())
            continue;
        if (emitPes(it.key(), &buf, &packet))
            return true;
    }
    return false;
}

bool TsDemuxer::seek(qint64 targetUs)
{
    targetUs = qMax<qint64>(0, targetUs);
    ensureSeekIndex(targetUs);
    if (m_index.isEmpty())
        return false;

    // Pick the closest video keyframe at or before the target. Audio entries
    // are dense and must not win here, otherwise video starts mid-GOP.
    int chosen = -1;
    if (m_videoStream >= 0) {
        for (int i = 0; i < m_index.size(); ++i) {
            const IndexEntry &e = m_index[i];
            if (e.pts > targetUs)
                break;
            if (e.offset > 0 && e.key && e.pid == m_videoStream)
                chosen = i;
        }
    }
    if (chosen < 0) {
        for (int i = 0; i < m_index.size(); ++i) {
            const IndexEntry &e = m_index[i];
            if (e.pts > targetUs)
                break;
            if (e.offset > 0)
                chosen = i;
        }
    }
    if (chosen < 0)
        chosen = 0;
    if (m_index[chosen].offset <= 0)
        return false;

    m_readPos = m_index[chosen].offset;
    m_chunk.clear();
    m_chunkPos = 0;
    m_pes.clear();
    m_eof = false;

    // Re-seed the PTS unwrap state so a seek across the 33-bit wrap keeps the
    // global timeline instead of jumping backwards.
    m_lastRawPts.clear();
    const qint64 expected = m_index[chosen].pts + m_startPts;
    if (m_videoStream >= 0)
        m_lastRawPts[m_videoStream] = expected;
    if (m_audioStream >= 0)
        m_lastRawPts[m_audioStream] = expected;
    if (m_subtitleStream >= 0)
        m_lastRawPts[m_subtitleStream] = expected;
    return true;
}

} // namespace media
} // namespace dmr
