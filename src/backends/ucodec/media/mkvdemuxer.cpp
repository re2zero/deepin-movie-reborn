// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mkvdemuxer.h"
#include "h26x.h"

#include <QDateTime>
#include <QTimeZone>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace dmr {
namespace media {

namespace {

enum EbmlId : quint32 {
    IdEbml = 0x1A45DFA3,
    IdDocType = 0x4282,
    IdSegment = 0x18538067,
    IdSeekHead = 0x114D9B74,
    IdInfo = 0x1549A966,
    IdTimecodeScale = 0x2AD7B1,
    IdDuration = 0x4489,
    IdMuxingApp = 0x4D80,
    IdWritingApp = 0x5741,
    IdTitle = 0x7BA9,
    IdDateUtc = 0x4461,
    IdTracks = 0x1654AE6B,
    IdTrackEntry = 0xAE,
    IdTrackNumber = 0xD7,
    IdTrackType = 0x83,
    IdCodecId = 0x86,
    IdCodecPrivate = 0x63A2,
    IdDefaultDuration = 0x23E383,
    IdLanguage = 0x22B59C,
    IdTrackName = 0x536E,
    IdVideo = 0xE0,
    IdPixelWidth = 0xB0,
    IdPixelHeight = 0xBA,
    IdDisplayWidth = 0x54B0,
    IdDisplayHeight = 0x54BA,
    IdDisplayUnit = 0x54B2,
    IdAudio = 0xE1,
    IdSamplingFrequency = 0xB5,
    IdChannels = 0x9F,
    IdBitDepth = 0x6264,
    IdCluster = 0x1F43B675,
    IdTimecode = 0xE7,
    IdSimpleBlock = 0xA3,
    IdBlockGroup = 0xA0,
    IdBlock = 0xA1,
    IdBlockDuration = 0x9B,
    IdReferenceBlock = 0xFB,
    IdCues = 0x1C53BB6B,
    IdTags = 0x1254C367,
};

struct Elem {
    quint32 id = 0;
    qint64 size = 0;
    qint64 dataStart = 0;
    qint64 end = 0;
};

bool readId(const QByteArray &d, qint64 pos, int *len, quint32 *value)
{
    if (pos >= d.size())
        return false;
    quint8 first = quint8(d.at(int(pos)));
    if (first == 0)
        return false;
    int n = 1;
    quint8 mask = 0x80;
    while (n <= 4 && !(first & mask)) {
        mask >>= 1;
        ++n;
    }
    if (n > 4 || pos + n > d.size())
        return false;
    quint32 v = 0;
    for (int i = 0; i < n; ++i)
        v = (v << 8) | quint8(d.at(int(pos + i)));
    *len = n;
    *value = v;
    return true;
}

bool readSize(const QByteArray &d, qint64 pos, int *len, qint64 *value)
{
    if (pos >= d.size())
        return false;
    quint8 first = quint8(d.at(int(pos)));
    if (first == 0)
        return false;
    int n = 1;
    quint8 mask = 0x80;
    while (n <= 8 && !(first & mask)) {
        mask >>= 1;
        ++n;
    }
    if (n > 8 || pos + n > d.size())
        return false;
    quint64 v = first & (mask - 1);
    for (int i = 1; i < n; ++i)
        v = (v << 8) | quint8(d.at(int(pos + i)));
    const quint64 allOnes = (n >= 8) ? ((quint64(1) << 56) - 1)
                                     : ((quint64(1) << (7 * n)) - 1);
    *len = n;
    *value = (v == allOnes) ? -1 : qint64(v);
    return true;
}

bool nextElement(const QByteArray &d, qint64 &pos, qint64 limit, Elem &e)
{
    if (pos >= limit)
        return false;
    int idLen = 0, sizeLen = 0;
    quint32 id = 0;
    qint64 size = -1;
    if (!readId(d, pos, &idLen, &id))
        return false;
    if (!readSize(d, pos + idLen, &sizeLen, &size))
        return false;
    e.id = id;
    e.dataStart = pos + idLen + sizeLen;
    e.size = size;
    if (size < 0) {
        e.end = limit;
    } else {
        e.end = e.dataStart + size;
        if (e.end > limit)
            e.end = limit;
    }
    if (e.dataStart > limit)
        return false;
    return true;
}

quint64 readUint(const QByteArray &d)
{
    quint64 v = 0;
    for (int i = 0; i < d.size() && i < 8; ++i)
        v = (v << 8) | quint8(d.at(i));
    return v;
}

qint64 readSint(const QByteArray &d)
{
    if (d.isEmpty())
        return 0;
    quint64 v = readUint(d);
    const int bits = qMin(d.size(), 8) * 8;
    if (bits < 64 && (v & (quint64(1) << (bits - 1))))
        v |= ~((quint64(1) << bits) - 1);
    return qint64(v);
}

double readFloat(const QByteArray &d)
{
    if (d.size() == 4) {
        quint32 v = quint32(readUint(d));
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }
    if (d.size() == 8) {
        quint64 v = readUint(d);
        double f;
        std::memcpy(&f, &v, 8);
        return f;
    }
    return 0.0;
}

QString readString(const QByteArray &d)
{
    QByteArray s = d;
    int nul = s.indexOf('\0');
    if (nul >= 0)
        s.truncate(nul);
    return QString::fromUtf8(s);
}

bool readVint(const QByteArray &d, int &pos, quint64 *value, int *lenOut = nullptr)
{
    if (pos >= d.size())
        return false;
    quint8 first = quint8(d.at(pos));
    if (first == 0)
        return false;
    int n = 1;
    quint8 mask = 0x80;
    while (n <= 8 && !(first & mask)) {
        mask >>= 1;
        ++n;
    }
    if (n > 8 || pos + n > d.size())
        return false;
    quint64 v = first & (mask - 1);
    for (int i = 1; i < n; ++i)
        v = (v << 8) | quint8(d.at(pos + i));
    pos += n;
    if (value)
        *value = v;
    if (lenOut)
        *lenOut = n;
    return true;
}

quint32 fourcc(const char *s)
{
    return (quint32(quint8(s[0])) << 24) | (quint32(quint8(s[1])) << 16) |
           (quint32(quint8(s[2])) << 8) | quint32(quint8(s[3]));
}

void parseAsc(const QByteArray &asc, AudioInfo *ai)
{
    parseAudioSpecificConfig(asc, ai);
}

void parseFlacStreamInfo(const QByteArray &d, AudioInfo *ai)
{
    if (d.size() < 34 || !ai)
        return;
    const uchar *si = reinterpret_cast<const uchar *>(d.constData());
    ai->sampleRate = (si[10] << 12) | (si[11] << 4) | (si[12] >> 4);
    ai->channels = ((si[12] >> 1) & 0x07) + 1;
    ai->bitsPerSample = (((si[12] & 0x01) << 4) | (si[13] >> 4)) + 1;
    ai->extradata = d.left(34);
}

} // namespace

MkvDemuxer::~MkvDemuxer() = default;

bool MkvDemuxer::open(const QString &path, QString *error)
{
    m_tracks.clear();
    m_clusters.clear();
    m_packets.clear();
    m_packetCursor = 0;
    m_clusterIndex = 0;
    m_clusterKeys.clear();
    m_scannedClusters.clear();
    m_pendingSeekPts = -1;
    m_durationUs = 0;
    m_metadata.clear();
    m_error.clear();
    m_eof = false;
    m_timecodeScaleNs = 1000000;

    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        if (error)
            *error = m_error;
        return false;
    }

    const qint64 fileSize = m_file.size();
    qint64 pos = 0;
    Elem ebml;
    if (!nextElement(m_file.readAt(0, qMin<qint64>(fileSize, 4096)), pos, qMin<qint64>(fileSize, 4096), ebml) ||
        ebml.id != IdEbml) {
        m_error = QStringLiteral("not an EBML file");
        if (error)
            *error = m_error;
        return false;
    }
    // Read the EBML header and look at DocType.
    QByteArray ebmlData = m_file.readAt(ebml.dataStart, ebml.size);
    {
        qint64 p = 0;
        while (p < ebmlData.size()) {
            Elem e;
            if (!nextElement(ebmlData, p, ebmlData.size(), e))
                break;
            if (e.id == IdDocType) {
                QString doc = readString(ebmlData.mid(int(e.dataStart), int(e.size)));
                if (doc.compare(QLatin1String("webm"), Qt::CaseInsensitive) == 0)
                    m_formatName = QStringLiteral("WebM");
            }
            p = e.end;
        }
    }

    qint64 segmentStart = ebml.end;
    Elem segment;
    {
        QByteArray hdr = m_file.readAt(segmentStart, 32);
        qint64 p = 0;
        if (!nextElement(hdr, p, hdr.size(), segment) || segment.id != IdSegment) {
            // Tolerate leading unknown elements: scan a little.
            qint64 scan = segmentStart;
            bool found = false;
            for (int i = 0; i < 32 && scan + 8 < fileSize; ++i) {
                QByteArray h = m_file.readAt(scan, 32);
                qint64 pp = 0;
                Elem e;
                if (!nextElement(h, pp, h.size(), e))
                    break;
                if (e.id == IdSegment) {
                    segment = e;
                    segmentStart = scan;
                    found = true;
                    break;
                }
                if (e.size < 0)
                    break;
                scan = e.dataStart + e.size;
            }
            if (!found) {
                m_error = QStringLiteral("no Segment element");
                if (error)
                    *error = m_error;
                return false;
            }
        }
    }
    // nextElement used a small header buffer, so offsets are relative to the
    // buffer that was read at segmentStart. Recompute against the file.
    qint64 pp = 0;
    QByteArray hdr = m_file.readAt(segmentStart, 32);
    Elem seg2;
    if (!nextElement(hdr, pp, hdr.size(), seg2)) {
        m_error = QStringLiteral("bad Segment header");
        if (error)
            *error = m_error;
        return false;
    }
    const qint64 segEnd = seg2.size < 0
            ? fileSize
            : qMin(fileSize, segmentStart + seg2.dataStart + seg2.size);

    if (!parseSegment(segmentStart + seg2.dataStart, segEnd, error))
        return false;

    selectDefaultStreams();
    // Default frame durations.
    for (auto it = m_tracks.begin(); it != m_tracks.end(); ++it)
        finalizeTrack(it.value());
    return !m_tracks.isEmpty();
}

bool MkvDemuxer::parseSegment(qint64 start, qint64 end, QString *error)
{
    qint64 pos = start;
    while (pos < end) {
        const qint64 hdrLen = qMin<qint64>(end - pos, 32);
        QByteArray hdr = m_file.readAt(pos, hdrLen);
        qint64 p = 0;
        Elem e;
        if (!nextElement(hdr, p, hdr.size(), e)) {
            m_error = QStringLiteral("bad EBML element at %1").arg(pos);
            if (error)
                *error = m_error;
            return false;
        }
        const qint64 dataStart = pos + (e.dataStart - p);
        qint64 dataEnd = e.size < 0 ? end : qMin(end, dataStart + e.size);

        if (e.id == IdInfo) {
            parseInfo(m_file.readAt(dataStart, dataEnd - dataStart));
        } else if (e.id == IdTracks) {
            parseTracks(m_file.readAt(dataStart, dataEnd - dataStart));
        } else if (e.id == IdCluster) {
            qint64 tc = 0;
            QByteArray head = m_file.readAt(dataStart, qMin<qint64>(dataEnd - dataStart, 64));
            qint64 hp = 0;
            while (hp < head.size()) {
                Elem he;
                if (!nextElement(head, hp, head.size(), he))
                    break;
                if (he.id == IdTimecode) {
                    tc = qint64(readUint(head.mid(int(he.dataStart), int(he.size))));
                    break;
                }
                if (he.end <= hp)
                    break;
                hp = he.end;
            }
            Cluster c;
            c.offset = pos;
            c.dataStart = dataStart;
            c.size = dataEnd - dataStart;
            c.timecode = tc;
            m_clusters.append(c);
            if (e.size < 0) {
                // Unknown-size cluster: find the next cluster id.
                qint64 searchFrom = dataStart;
                bool found = false;
                const char pattern[4] = {char(0x1f), char(0x43), char(0xb6), char(0x75)};
                while (searchFrom + 4 < end) {
                    QByteArray chunk = m_file.readAt(searchFrom, qMin<qint64>(end - searchFrom, 1 << 20));
                    int idx = chunk.indexOf(QByteArray(pattern, 4));
                    if (idx >= 0) {
                        dataEnd = searchFrom + idx;
                        found = true;
                        break;
                    }
                    searchFrom += qMax<qint64>(1, chunk.size() - 3);
                }
                if (!found)
                    dataEnd = end;
                m_clusters.last().size = dataEnd - dataStart;
            }
        } else if (e.size < 0) {
            // Unknown-size non-cluster: try to find the next top-level marker.
            if (e.id == IdSegment) {
                pos = dataStart;
                continue;
            }
            break;
        }
        pos = dataEnd;
        if (pos <= dataStart)
            break;
    }
    return true;
}

bool MkvDemuxer::parseInfo(const QByteArray &data)
{
    qint64 pos = 0;
    while (pos < data.size()) {
        Elem e;
        if (!nextElement(data, pos, data.size(), e))
            break;
        QByteArray payload = data.mid(int(e.dataStart), int(e.size));
        switch (e.id) {
        case IdTimecodeScale:
            if (payload.size() > 0)
                m_timecodeScaleNs = qint64(readUint(payload));
            break;
        case IdDuration: {
            double d = readFloat(payload);
            if (d > 0)
                m_durationUs = qint64(d * double(m_timecodeScaleNs) / 1000.0);
            break;
        }
        case IdTitle:
            m_metadata.insert(QStringLiteral("title"), readString(payload));
            break;
        case IdMuxingApp:
            m_metadata.insert(QStringLiteral("muxing_app"), readString(payload));
            break;
        case IdWritingApp:
            m_metadata.insert(QStringLiteral("writing_app"), readString(payload));
            break;
        case IdDateUtc: {
            qint64 ns = readSint(payload);
            QDateTime dt(QDate(2001, 1, 1), QTime(0, 0), QTimeZone("UTC"));
            dt = dt.addMSecs(ns / 1000000);
            if (dt.isValid())
                m_metadata.insert(QStringLiteral("creation_time"), dt.toString(Qt::ISODate));
            break;
        }
        default:
            break;
        }
        pos = e.end;
    }
    return true;
}

bool MkvDemuxer::parseTracks(const QByteArray &data)
{
    qint64 pos = 0;
    while (pos < data.size()) {
        Elem e;
        if (!nextElement(data, pos, data.size(), e))
            break;
        if (e.id == IdTrackEntry)
            parseTrackEntry(data, e.dataStart, e.end);
        pos = e.end;
    }
    return true;
}

void MkvDemuxer::parseTrackEntry(const QByteArray &data, qint64 begin, qint64 end)
{
    Track track;
    quint64 number = 0;
    int trackType = 0;
    qint64 videoBegin = -1, videoEnd = -1;
    qint64 audioBegin = -1, audioEnd = -1;
    bool explicitColor = false;

    qint64 pos = begin;
    while (pos < end) {
        Elem e;
        if (!nextElement(data, pos, end, e))
            break;
        QByteArray payload = data.mid(int(e.dataStart), int(e.size));
        switch (e.id) {
        case IdTrackNumber:
            number = readUint(payload);
            break;
        case IdTrackType:
            trackType = int(readUint(payload));
            break;
        case IdCodecId:
            track.info.subtitle.format = readString(payload); // temp; replaced below
            track.info.video.codecName = readString(payload);
            break;
        case IdCodecPrivate:
            track.codecPrivate = payload;
            break;
        case IdDefaultDuration:
            track.defaultDurationNs = qint64(readUint(payload));
            break;
        case IdLanguage:
            track.info.language = readString(payload);
            break;
        case IdTrackName:
            track.info.title = readString(payload);
            break;
        case IdVideo:
            videoBegin = e.dataStart;
            videoEnd = e.end;
            break;
        case IdAudio:
            audioBegin = e.dataStart;
            audioEnd = e.end;
            break;
        default:
            break;
        }
        pos = e.end;
    }

    if (number == 0 || trackType == 0)
        return;
    track.number = number;
    QString codecId = track.info.video.codecName;
    track.info.video.codecName.clear();

    if (trackType == 1) {
        track.info.type = StreamInfo::Video;
        track.info.video.codecName = codecId;
        if (videoBegin >= 0)
            parseVideo(data, videoBegin, videoEnd, track);
        if (codecId == QLatin1String("V_MPEG4/ISO/AVC")) {
            track.info.video.codec = Codec::H264;
            track.info.video.codecName = QStringLiteral("H.264");
            if (!track.codecPrivate.isEmpty()) {
                H26xParamSets ps;
                parseAvcC(track.codecPrivate, &ps);
                track.paramSets = ps.annexB;
                track.info.video.extradata = track.codecPrivate;
                track.info.video.nalLengthSize = avcCNalLengthSize(track.codecPrivate);
                if (ps.width > 0) {
                    track.info.video.width = h26xDisplayWidth(ps.width, ps);
                    track.info.video.height = ps.height;
                }
                if (ps.fps > 0)
                    track.info.video.fps = ps.fps;
                if (ps.hasColorInfo) {
                    track.info.video.color = ps.color;
                    track.info.video.fullRange = ps.fullRange;
                    explicitColor = true;
                }
            }
        } else if (codecId == QLatin1String("V_MPEGH/ISO/HEVC")) {
            track.info.video.codec = Codec::HEVC;
            track.info.video.codecName = QStringLiteral("H.265");
            if (!track.codecPrivate.isEmpty()) {
                H26xParamSets ps;
                parseHvcC(track.codecPrivate, &ps);
                track.paramSets = ps.annexB;
                track.info.video.extradata = track.codecPrivate;
                track.info.video.nalLengthSize = hvcCNalLengthSize(track.codecPrivate);
                if (ps.width > 0) {
                    track.info.video.width = ps.width;
                    track.info.video.height = ps.height;
                }
            }
        } else if (codecId == QLatin1String("V_VP8")) {
            track.info.video.codec = Codec::VP8;
            track.info.video.codecName = QStringLiteral("VP8");
        } else if (codecId == QLatin1String("V_VP9")) {
            track.info.video.codec = Codec::VP9;
            track.info.video.codecName = QStringLiteral("VP9");
        } else if (codecId == QLatin1String("V_AV1")) {
            track.info.video.codec = Codec::AV1;
            track.info.video.codecName = QStringLiteral("AV1");
            track.info.video.extradata = track.codecPrivate;
        } else if (codecId == QLatin1String("V_MS/VFW/FOURCC") && track.codecPrivate.size() >= 40) {
            // BITMAPINFOHEADER embedded codec private.
            const uchar *p = reinterpret_cast<const uchar *>(track.codecPrivate.constData());
            quint32 comp = (quint32(p[16]) << 24) | (quint32(p[17]) << 16) |
                           (quint32(p[18]) << 8) | quint32(p[19]);
            if (comp == fourcc("H264") || comp == fourcc("X264") || comp == fourcc("avc1")) {
                track.info.video.codec = Codec::H264;
                track.info.video.codecName = QStringLiteral("H.264");
            } else if (comp == fourcc("HEVC") || comp == fourcc("H265") || comp == fourcc("hvc1")) {
                track.info.video.codec = Codec::HEVC;
                track.info.video.codecName = QStringLiteral("H.265");
            }
        } else {
            track.info.video.codecName = codecId;
        }
    } else if (trackType == 2) {
        track.info.type = StreamInfo::Audio;
        track.info.audio.codecName = codecId;
        if (audioBegin >= 0)
            parseAudio(data, audioBegin, audioEnd, track);
        AudioInfo &ai = track.info.audio;
        if (codecId.startsWith(QLatin1String("A_AAC"))) {
            ai.codec = Codec::AAC;
            ai.codecName = QStringLiteral("AAC");
            ai.extradata = track.codecPrivate;
            parseAsc(track.codecPrivate, &ai);
        } else if (codecId == QLatin1String("A_AC3")) {
            ai.codec = Codec::AC3;
            ai.codecName = QStringLiteral("AC-3");
        } else if (codecId == QLatin1String("A_EAC3")) {
            ai.codec = Codec::EAC3;
            ai.codecName = QStringLiteral("E-AC-3");
        } else if (codecId == QLatin1String("A_OPUS")) {
            ai.codec = Codec::OPUS;
            ai.codecName = QStringLiteral("Opus");
            ai.extradata = track.codecPrivate;
            ai.sampleRate = 48000;
            if (track.codecPrivate.size() >= 19) {
                const uchar *p = reinterpret_cast<const uchar *>(track.codecPrivate.constData());
                ai.channels = p[9];
                ai.extradata = track.codecPrivate;
            }
        } else if (codecId == QLatin1String("A_VORBIS")) {
            ai.codec = Codec::VORBIS;
            ai.codecName = QStringLiteral("Vorbis");
            ai.extradata = track.codecPrivate;
        } else if (codecId == QLatin1String("A_FLAC")) {
            ai.codec = Codec::FLAC;
            ai.codecName = QStringLiteral("FLAC");
            QByteArray d = track.codecPrivate;
            if (d.startsWith("fLaC") && d.size() >= 42) {
                parseFlacStreamInfo(d.mid(8, 34), &ai);
            } else if (d.size() >= 34) {
                parseFlacStreamInfo(d, &ai);
            }
        } else if (codecId == QLatin1String("A_MPEG/L3")) {
            ai.codec = Codec::MP3;
            ai.codecName = QStringLiteral("MP3");
        } else if (codecId == QLatin1String("A_MPEG/L2")) {
            ai.codec = Codec::MP2;
            ai.codecName = QStringLiteral("MP2");
        } else if (codecId == QLatin1String("A_DTS")) {
            ai.codec = Codec::DTS;
            ai.codecName = QStringLiteral("DTS");
        } else if (codecId == QLatin1String("A_ALAC")) {
            ai.codec = Codec::ALAC;
            ai.codecName = QStringLiteral("ALAC");
            ai.extradata = track.codecPrivate;
        } else if (codecId == QLatin1String("A_PCM/INT/LIT")) {
            ai.codec = ai.bitsPerSample == 24 ? Codec::PCM_S24LE
                                              : (ai.bitsPerSample == 32 ? Codec::PCM_S32LE
                                                                        : Codec::PCM_S16LE);
            ai.codecName = QStringLiteral("PCM");
        } else if (codecId == QLatin1String("A_PCM/INT/BIG")) {
            ai.codec = ai.bitsPerSample == 24 ? Codec::PCM_S24BE
                                              : (ai.bitsPerSample == 32 ? Codec::PCM_S32BE
                                                                        : Codec::PCM_S16BE);
            ai.codecName = QStringLiteral("PCM");
        } else if (codecId == QLatin1String("A_PCM/FLOAT/IEEE")) {
            ai.codec = Codec::PCM_F32LE;
            ai.codecName = QStringLiteral("PCM");
        }
    } else if (trackType == 17) {
        track.info.type = StreamInfo::Subtitle;
        QString id = codecId;
        track.info.subtitle.codec = Codec::Unknown;
        if (id == QLatin1String("S_TEXT/UTF8") || id == QLatin1String("S_TEXT/ASCII"))
            track.info.subtitle.format = QStringLiteral("srt");
        else if (id == QLatin1String("S_TEXT/ASS") || id == QLatin1String("S_TEXT/SSA"))
            track.info.subtitle.format = QStringLiteral("ass");
        else if (id == QLatin1String("S_TEXT/WEBVTT"))
            track.info.subtitle.format = QStringLiteral("webvtt");
        else
            track.info.subtitle.format = id;
        track.info.subtitle.extradata = track.codecPrivate;
    } else {
        return;
    }

    // Prefer display dimensions for anamorphic video. DisplayUnit 0 means
    // pixels; other units describe physical size or aspect ratio, which the
    // renderer cannot use directly here.
    if (track.info.type == StreamInfo::Video && track.displayUnit == 0 &&
        track.displayWidth > 0 && track.displayHeight > 0) {
        track.info.video.width = track.displayWidth;
        track.info.video.height = track.displayHeight;
    }
    if (track.info.type == StreamInfo::Video && !explicitColor) {
        track.info.video.color = defaultColorSpace(track.info.video.width,
                                                   track.info.video.height);
    }
    track.info.index = int(number);
    track.info.bitrate = 0;
    m_tracks.insert(number, track);
}

void MkvDemuxer::parseVideo(const QByteArray &data, qint64 begin, qint64 end, Track &track)
{
    qint64 pos = begin;
    while (pos < end) {
        Elem e;
        if (!nextElement(data, pos, end, e))
            break;
        QByteArray payload = data.mid(int(e.dataStart), int(e.size));
        switch (e.id) {
        case IdPixelWidth:
            track.info.video.width = int(readUint(payload));
            break;
        case IdPixelHeight:
            track.info.video.height = int(readUint(payload));
            break;
        case IdDisplayWidth:
            track.displayWidth = int(readUint(payload));
            break;
        case IdDisplayHeight:
            track.displayHeight = int(readUint(payload));
            break;
        case IdDisplayUnit:
            track.displayUnit = int(readUint(payload));
            break;
        default:
            break;
        }
        pos = e.end;
    }
}

void MkvDemuxer::parseAudio(const QByteArray &data, qint64 begin, qint64 end, Track &track)
{
    AudioInfo &ai = track.info.audio;
    qint64 pos = begin;
    while (pos < end) {
        Elem e;
        if (!nextElement(data, pos, end, e))
            break;
        QByteArray payload = data.mid(int(e.dataStart), int(e.size));
        switch (e.id) {
        case IdSamplingFrequency:
            ai.sampleRate = int(readFloat(payload) + 0.5);
            break;
        case IdChannels:
            ai.channels = int(readUint(payload));
            break;
        case IdBitDepth:
            ai.bitsPerSample = int(readUint(payload));
            break;
        default:
            break;
        }
        pos = e.end;
    }
}

void MkvDemuxer::finalizeTrack(Track &track)
{
    if (track.info.type == StreamInfo::Video) {
        if (track.info.video.fps <= 0 && track.defaultDurationNs > 0)
            track.info.video.fps = 1e9 / double(track.defaultDurationNs);
    } else if (track.info.type == StreamInfo::Audio) {
        if (track.defaultDurationNs > 0) {
            track.frameDurationUs = track.defaultDurationNs / 1000;
        } else {
            const AudioInfo &ai = track.info.audio;
            double frame = 0;
            switch (ai.codec) {
            case Codec::AAC: frame = 1024.0; break;
            case Codec::MP3:
            case Codec::MP2: frame = 1152.0; break;
            case Codec::AC3:
            case Codec::EAC3: frame = 1536.0; break;
            case Codec::OPUS: frame = 0.020; break; // 20 ms default
            default: break;
            }
            if (frame > 0 && ai.sampleRate > 0) {
                if (ai.codec == Codec::OPUS)
                    track.frameDurationUs = qint64(frame * 1000000.0);
                else
                    track.frameDurationUs = qint64(frame * 1000000.0 / ai.sampleRate);
            }
        }
        if (track.info.audio.channels <= 0)
            track.info.audio.channels = 2;
    }
}

QList<StreamInfo> MkvDemuxer::streams() const
{
    QList<StreamInfo> out;
    for (auto it = m_tracks.constBegin(); it != m_tracks.constEnd(); ++it)
        out.append(it.value().info);
    return out;
}

qint64 MkvDemuxer::timecodeToUs(qint64 timecode) const
{
    return timecode * m_timecodeScaleNs / 1000;
}

void MkvDemuxer::selectDefaultStreams()
{
    m_videoStream = -1;
    m_audioStream = -1;
    m_subtitleStream = -1;
    for (auto it = m_tracks.constBegin(); it != m_tracks.constEnd(); ++it) {
        const StreamInfo &s = it.value().info;
        if (s.type == StreamInfo::Video && m_videoStream < 0)
            m_videoStream = s.index;
        else if (s.type == StreamInfo::Audio && m_audioStream < 0)
            m_audioStream = s.index;
        else if (s.type == StreamInfo::Subtitle && m_subtitleStream < 0)
            m_subtitleStream = s.index;
    }
}

bool MkvDemuxer::loadCluster(int index)
{
    m_packets.clear();
    m_packetCursor = 0;
    if (index < 0 || index >= m_clusters.size())
        return false;
    const Cluster &c = m_clusters[index];
    if (c.size <= 0 || c.size > (128LL << 20)) {
        m_error = QStringLiteral("invalid cluster size");
        return false;
    }
    QByteArray data = m_file.readAt(c.dataStart, c.size);
    if (data.size() != c.size) {
        m_error = QStringLiteral("short cluster read");
        return false;
    }

    qint64 pos = 0;
    while (pos < data.size()) {
        Elem e;
        if (!nextElement(data, pos, data.size(), e))
            break;
        if (e.id == IdSimpleBlock) {
            QByteArray block = data.mid(int(e.dataStart), int(e.size));
            parseBlock(this, block, c.timecode, true, true);
        } else if (e.id == IdBlockGroup) {
            QByteArray block;
            bool hasReference = false;
            qint64 duration = 0;
            qint64 p = e.dataStart;
            while (p < e.end) {
                Elem ce;
                if (!nextElement(data, p, e.end, ce))
                    break;
                if (ce.id == IdBlock) {
                    block = data.mid(int(ce.dataStart), int(ce.size));
                } else if (ce.id == IdReferenceBlock) {
                    hasReference = true;
                } else if (ce.id == IdBlockDuration) {
                    duration = qint64(readUint(data.mid(int(ce.dataStart), int(ce.size))));
                }
                p = ce.end;
            }
            if (!block.isEmpty())
                parseBlock(this, block, c.timecode, false, !hasReference, duration);
        }
        pos = e.end;
    }
    return !m_packets.isEmpty();
}

// Static-ish helper implemented as a lambda-free member would need a header
// declaration; keep the parsing local by reusing a small free function below.
void MkvDemuxer::parseBlock(MkvDemuxer *self, const QByteArray &data, qint64 clusterTc,
                            bool simple, bool key, qint64 durationTc)
{
    int pos = 0;
    quint64 trackNumber = 0;
    if (!readVint(data, pos, &trackNumber))
        return;
    if (pos + 3 > data.size())
        return;
    qint16 rel = qint16((quint8(data.at(pos)) << 8) | quint8(data.at(pos + 1)));
    pos += 2;
    quint8 flags = quint8(data.at(pos++));
    const bool blockKey = simple ? (flags & 0x80) != 0 : key;
    const int lacing = (flags >> 1) & 0x03;

    auto it = self->m_tracks.find(trackNumber);
    const Track *track = (it != self->m_tracks.end()) ? &it.value() : nullptr;
    const qint64 basePts = self->timecodeToUs(clusterTc + rel);
    const qint64 frameUs = track ? track->frameDurationUs : 0;
    qint64 blockDurationUs = durationTc > 0 ? self->timecodeToUs(durationTc) : 0;

    QVector<QByteArray> frames;
    if (lacing == 0) {
        frames.append(data.mid(pos));
    } else if (pos < data.size()) {
        int nFrames = quint8(data.at(pos++)) + 1;
        if (lacing == 1) {
            // Xiph lacing.
            QVector<int> sizes;
            for (int i = 0; i < nFrames - 1 && pos < data.size(); ++i) {
                int size = 0;
                while (pos < data.size()) {
                    int b = quint8(data.at(pos++));
                    size += b;
                    if (b != 255)
                        break;
                }
                sizes.append(size);
            }
            int used = 0;
            for (int i = 0; i < sizes.size(); ++i) {
                if (pos + sizes[i] > data.size())
                    return;
                frames.append(data.mid(pos, sizes[i]));
                pos += sizes[i];
                used += sizes[i];
            }
            frames.append(data.mid(pos));
        } else if (lacing == 2) {
            // Fixed lacing.
            int total = data.size() - pos;
            int each = nFrames > 0 ? total / nFrames : total;
            for (int i = 0; i < nFrames; ++i) {
                int n = (i == nFrames - 1) ? total - each * (nFrames - 1) : each;
                if (n < 0 || pos + n > data.size())
                    break;
                frames.append(data.mid(pos, n));
                pos += n;
            }
        } else if (lacing == 3) {
            // EBML lacing.
            QVector<int> sizes;
            quint64 first = 0;
            if (!readVint(data, pos, &first))
                return;
            sizes.append(int(first));
            int prev = int(first);
            for (int i = 0; i < nFrames - 2; ++i) {
                int start = pos;
                quint64 v = 0;
                if (!readVint(data, pos, &v))
                    return;
                int len = pos - start;
                qint64 bias = (qint64(1) << (7 * len - 1)) - 1;
                int delta = int(qint64(v) - bias);
                prev += delta;
                sizes.append(prev);
            }
            int sum = 0;
            for (int i = 0; i < sizes.size(); ++i) {
                if (sizes[i] < 0 || pos + sizes[i] > data.size())
                    return;
                frames.append(data.mid(pos, sizes[i]));
                pos += sizes[i];
                sum += sizes[i];
            }
            frames.append(data.mid(pos));
        }
    }

    for (int i = 0; i < frames.size(); ++i) {
        if (frames[i].isEmpty())
            continue;
        Packet p;
        p.stream = int(trackNumber);
        p.key = blockKey;
        if (lacing != 0 && frameUs > 0)
            p.pts = basePts + qint64(i) * frameUs;
        else if (lacing != 0 && blockDurationUs > 0 && frames.size() > 1)
            p.pts = basePts + qint64(i) * (blockDurationUs / frames.size());
        else
            p.pts = basePts;
        p.dts = p.pts;
        if (lacing != 0 && frameUs > 0)
            p.duration = frameUs;
        else if (blockDurationUs > 0)
            p.duration = frames.size() > 1 ? blockDurationUs / frames.size() : blockDurationUs;
        p.data = frames[i];
        if (track && track->info.type == StreamInfo::Video &&
            (track->info.video.codec == Codec::H264 || track->info.video.codec == Codec::HEVC)) {
            // Matroska always stores AVC/HEVC as length-prefixed NAL units,
            // even when CodecPrivate (and therefore paramSets) is missing.
            p.data = lengthPrefixedToAnnexB(frames[i], track->info.video.nalLengthSize,
                                            track->paramSets, blockKey);
        }
        self->m_packets.append(p);
    }
}

bool MkvDemuxer::readPacket(Packet &packet)
{
    while (!m_eof) {
        if (m_packetCursor < m_packets.size()) {
            Packet p = m_packets[m_packetCursor++];
            if (p.stream != m_videoStream && p.stream != m_audioStream &&
                p.stream != m_subtitleStream)
                continue;
            packet = p;
            return true;
        }
        if (m_clusterIndex >= m_clusters.size()) {
            m_eof = true;
            return false;
        }
        if (!loadCluster(m_clusterIndex)) {
            m_packets.clear();
            m_pendingSeekPts = -1;
        }
        ++m_clusterIndex;
        if (m_pendingSeekPts >= 0 && !m_packets.isEmpty()) {
            // Start the new decoder session on the keyframe chosen by seek().
            // A cluster may begin in the middle of a GOP; everything before
            // the keyframe is undecodable for a fresh decoder.
            int start = -1;
            for (int i = 0; i < m_packets.size(); ++i) {
                const Packet &p = m_packets.at(i);
                if (p.stream == m_videoStream && p.key && p.pts >= m_pendingSeekPts) {
                    start = i;
                    break;
                }
            }
            if (start < 0) {
                for (int i = 0; i < m_packets.size(); ++i) {
                    if (m_packets.at(i).pts >= m_pendingSeekPts) {
                        start = i;
                        break;
                    }
                }
            }
            m_packetCursor = start < 0 ? 0 : start;
            m_pendingSeekPts = -1;
        }
    }
    return false;
}

bool MkvDemuxer::readBlockHeader(const QByteArray &data, int *pos, quint64 *track,
                                 qint16 *relTimecode, quint8 *flags)
{
    if (!pos || !track || !relTimecode || !flags)
        return false;
    int p = *pos;
    quint64 number = 0;
    if (!readVint(data, p, &number))
        return false;
    if (p + 3 > data.size())
        return false;
    *track = number;
    *relTimecode = qint16((quint8(data.at(p)) << 8) | quint8(data.at(p + 1)));
    *flags = quint8(data.at(p + 2));
    *pos = p + 3;
    return true;
}

const QVector<qint64> &MkvDemuxer::clusterKeyframes(int index)
{
    static const QVector<qint64> empty;
    if (index < 0 || index >= m_clusters.size())
        return empty;
    if (m_scannedClusters.contains(index))
        return m_clusterKeys[index];

    m_scannedClusters.insert(index);
    QVector<qint64> keys;

    const Cluster &c = m_clusters.at(index);
    if (c.size <= 0)
        return m_clusterKeys.insert(index, keys).value();

    qint64 pos = c.dataStart;
    const qint64 end = c.dataStart + c.size;
    while (pos < end) {
        QByteArray hdr = m_file.readAt(pos, 32);
        qint64 p = 0;
        Elem e;
        if (!nextElement(hdr, p, hdr.size(), e))
            break;
        const qint64 dataStart = pos + e.dataStart;
        const qint64 dataEnd = e.size < 0 ? end : qMin(end, dataStart + e.size);

        if (e.id == IdSimpleBlock) {
            QByteArray bh = m_file.readAt(dataStart, 16);
            int bp = 0;
            quint64 track = 0;
            qint16 rel = 0;
            quint8 flags = 0;
            if (readBlockHeader(bh, &bp, &track, &rel, &flags) &&
                quint64(m_videoStream) == track && (flags & 0x80)) {
                keys.append(timecodeToUs(c.timecode + rel));
            }
        } else if (e.id == IdBlockGroup) {
            qint64 cp = dataStart;
            bool hasReference = false;
            bool haveBlock = false;
            quint64 track = 0;
            qint16 rel = 0;
            quint8 flags = 0;
            while (cp < dataEnd) {
                QByteArray chdr = m_file.readAt(cp, 32);
                qint64 hp = 0;
                Elem ce;
                if (!nextElement(chdr, hp, chdr.size(), ce))
                    break;
                const qint64 childStart = cp + ce.dataStart;
                const qint64 childEnd = ce.size < 0 ? dataEnd
                                                    : qMin(dataEnd, childStart + ce.size);
                if (ce.id == IdBlock) {
                    QByteArray bh = m_file.readAt(childStart, 16);
                    int bp = 0;
                    haveBlock = readBlockHeader(bh, &bp, &track, &rel, &flags);
                } else if (ce.id == IdReferenceBlock) {
                    hasReference = true;
                }
                if (childEnd <= cp)
                    break;
                cp = childEnd;
            }
            // A BlockGroup is a keyframe exactly when nothing references it.
            if (haveBlock && !hasReference && quint64(m_videoStream) == track)
                keys.append(timecodeToUs(c.timecode + rel));
        }

        if (dataEnd <= pos)
            break;
        pos = dataEnd;
    }

    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    m_clusterKeys.insert(index, keys);
    return m_clusterKeys[index];
}

bool MkvDemuxer::seek(qint64 targetUs)
{
    if (targetUs < 0)
        targetUs = 0;
    if (m_clusters.isEmpty()) {
        m_clusterIndex = 0;
        m_packets.clear();
        m_packetCursor = 0;
        m_eof = false;
        m_pendingSeekPts = -1;
        return true;
    }

    int idx = 0;
    for (int i = 0; i < m_clusters.size(); ++i) {
        if (timecodeToUs(m_clusters[i].timecode) <= targetUs)
            idx = i;
        else
            break;
    }

    // Prefer the last video keyframe at or before the target. Scan the
    // candidate cluster and walk backwards until one is found. Block headers
    // only are read, so even a large cluster scan is cheap.
    int bestCluster = -1;
    qint64 bestKey = -1;
    const int kMaxBackScan = 512;
    const int lower = qMax(0, idx - kMaxBackScan);
    for (int i = idx; i >= lower && bestCluster < 0; --i) {
        const QVector<qint64> &keys = clusterKeyframes(i);
        for (int k = keys.size() - 1; k >= 0; --k) {
            if (keys.at(k) <= targetUs) {
                bestCluster = i;
                bestKey = keys.at(k);
                break;
            }
        }
    }

    // No keyframe at or before the target (for example the target is inside
    // the first GOP but after time 0): use the first keyframe after it, so the
    // decoder still starts on a clean access unit instead of the file start.
    if (bestCluster < 0) {
        const int upper = qMin(m_clusters.size() - 1, idx + 64);
        for (int i = idx; i <= upper && bestCluster < 0; ++i) {
            const QVector<qint64> &keys = clusterKeyframes(i);
            for (int k = 0; k < keys.size(); ++k) {
                if (keys.at(k) >= targetUs) {
                    bestCluster = i;
                    bestKey = keys.at(k);
                    break;
                }
            }
        }
    }

    if (bestCluster >= 0) {
        m_clusterIndex = bestCluster;
        m_pendingSeekPts = bestKey;
    } else {
        // No keyframe flags in the scanned range: fall back to the cluster
        // start. UcodecProxy skips non-key packets after a seek, so a decoder
        // session still never begins on an undecodable frame.
        m_clusterIndex = idx;
        m_pendingSeekPts = -1;
    }
    m_packets.clear();
    m_packetCursor = 0;
    m_eof = false;
    return true;
}

} // namespace media
} // namespace dmr
