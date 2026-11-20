// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mp4demuxer.h"
#include "h26x.h"

#include <QDateTime>
#include <QFileInfo>
#include <QStringList>
#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>

namespace dmr {
namespace media {

namespace {

struct Box {
    quint32 type = 0;
    qint64 start = 0;
    qint64 payload = 0;
    qint64 end = 0;
};

quint32 fourcc(const char *s)
{
    return (quint32(quint8(s[0])) << 24) | (quint32(quint8(s[1])) << 16) |
           (quint32(quint8(s[2])) << 8) | quint32(quint8(s[3]));
}

QString fourccString(quint32 v)
{
    char s[5] = {char((v >> 24) & 0xff), char((v >> 16) & 0xff),
                 char((v >> 8) & 0xff), char(v & 0xff), 0};
    return QString::fromLatin1(s);
}

QList<Box> readBoxes(const QByteArray &data, qint64 begin, qint64 end)
{
    QList<Box> boxes;
    qint64 pos = begin;
    const qint64 limit = qMin<qint64>(end, data.size());
    while (pos + 8 <= limit) {
        BufferReader r(data, pos, limit);
        quint32 size32 = r.u32();
        quint32 type = r.u32();
        qint64 header = 8;
        qint64 boxSize = size32;
        if (size32 == 1) {
            if (pos + 16 > limit)
                break;
            boxSize = static_cast<qint64>(r.u64());
            header = 16;
        } else if (size32 == 0) {
            boxSize = limit - pos;
        }
        if (boxSize < header || pos + boxSize > limit) {
            // Truncated final box: treat the rest as the payload.
            boxSize = limit - pos;
            if (boxSize < header)
                break;
        }
        Box b;
        b.type = type;
        b.start = pos;
        b.payload = pos + header;
        b.end = pos + boxSize;
        boxes.append(b);
        pos = b.end;
    }
    return boxes;
}

Box findBox(const QList<Box> &boxes, quint32 type)
{
    for (const Box &b : boxes) {
        if (b.type == type)
            return b;
    }
    return Box();
}

bool hasBox(const QList<Box> &boxes, quint32 type)
{
    return findBox(boxes, type).type == type;
}

void appendLe16(QByteArray &out, quint16 v)
{
    out.append(char(v & 0xff));
    out.append(char((v >> 8) & 0xff));
}

void appendLe32(QByteArray &out, quint32 v)
{
    out.append(char(v & 0xff));
    out.append(char((v >> 8) & 0xff));
    out.append(char((v >> 16) & 0xff));
    out.append(char((v >> 24) & 0xff));
}

int aacSampleRateIndex(quint32 rate)
{
    static const quint32 rates[] = {96000, 88200, 64000, 48000, 44100, 32000,
                                    24000, 22050, 16000, 12000, 11025, 8000,
                                    7350};
    for (int i = 0; i < 13; ++i) {
        if (rates[i] == rate)
            return i;
    }
    return -1;
}

int aacChannelCount(int config)
{
    switch (config) {
    case 1: return 1;
    case 2: return 2;
    case 3: return 3;
    case 4: return 4;
    case 5: return 5;
    case 6: return 6;
    case 7: return 8;
    default: return 0;
    }
}

} // namespace

Mp4Demuxer::~Mp4Demuxer() = default;

bool Mp4Demuxer::open(const QString &path, QString *error)
{
    m_tracks.clear();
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

    const qint64 fileSize = m_file.size();
    qint64 pos = 0;
    QByteArray moov;
    bool sawFtyp = false;
    while (pos + 8 <= fileSize) {
        QByteArray hdr = m_file.readAt(pos, 16);
        if (hdr.size() < 8)
            break;
        BufferReader r(hdr);
        quint32 size32 = r.u32();
        quint32 type = r.u32();
        qint64 header = 8;
        qint64 boxSize = size32;
        if (size32 == 1) {
            if (hdr.size() < 16)
                break;
            boxSize = static_cast<qint64>(r.u64());
            header = 16;
        } else if (size32 == 0) {
            boxSize = fileSize - pos;
        }
        if (boxSize < header || pos + boxSize > fileSize) {
            m_error = QStringLiteral("corrupt MP4 box at %1").arg(pos);
            if (error)
                *error = m_error;
            return false;
        }
        if (type == fourcc("ftyp") || type == fourcc("styp")) {
            sawFtyp = true;
            QByteArray payload = m_file.readAt(pos + header, qMin<qint64>(boxSize - header, 64));
            if (payload.size() >= 4) {
                QString brand = fourccString(BufferReader(payload).u32());
                if (brand.startsWith(QLatin1String("qt"), Qt::CaseInsensitive) ||
                    brand.compare(QLatin1String("qt  "), Qt::CaseInsensitive) == 0)
                    m_formatName = QStringLiteral("QuickTime");
                else if (brand.contains(QLatin1String("3g"), Qt::CaseInsensitive))
                    m_formatName = QStringLiteral("3GPP");
                else
                    m_formatName = QStringLiteral("MPEG-4");
            }
        } else if (type == fourcc("moov")) {
            moov = m_file.readAt(pos + header, boxSize - header);
        }
        pos += boxSize;
    }

    if (moov.isEmpty()) {
        m_error = QStringLiteral("no moov box (fragmented or unsupported MP4)");
        if (error)
            *error = m_error;
        return false;
    }
    if (!sawFtyp)
        m_formatName = QStringLiteral("QuickTime");

    if (!parseMoov(moov, error))
        return false;

    // Duration fallback from track data.
    qint64 maxEnd = 0;
    for (const Track &t : m_tracks) {
        if (t.samples.isEmpty())
            continue;
        const Sample &last = t.samples.last();
        maxEnd = qMax(maxEnd, last.pts);
    }
    if (m_durationUs <= 0)
        m_durationUs = maxEnd;

    selectDefaultStreams();
    return !m_tracks.isEmpty();
}

QList<StreamInfo> Mp4Demuxer::streams() const
{
    QList<StreamInfo> out;
    for (const Track &t : m_tracks)
        out.append(t.info);
    return out;
}

bool Mp4Demuxer::parseMoov(const QByteArray &moov, QString *error)
{
    const QList<Box> boxes = readBoxes(moov, 0, moov.size());
    Box mvhd = findBox(boxes, fourcc("mvhd"));
    if (mvhd.type == fourcc("mvhd")) {
        BufferReader r(moov, mvhd.payload, mvhd.end);
        quint8 version = r.u8();
        r.u24(); // flags
        quint64 creation = 0;
        quint32 timescale = 0;
        quint64 duration = 0;
        if (version == 1) {
            creation = r.u64();
            r.u64(); // modification
            timescale = r.u32();
            duration = r.u64();
        } else {
            creation = r.u32();
            r.u32();
            timescale = r.u32();
            duration = r.u32();
        }
        if (timescale)
            m_durationUs = qint64(double(duration) * 1000000.0 / double(timescale));
        if (creation > 0) {
            // Seconds since 1904-01-01.
            QDateTime dt = QDateTime::fromSecsSinceEpoch(qint64(creation) - 2082844800LL,
                                                         Qt::UTC);
            if (dt.isValid())
                m_metadata.insert(QStringLiteral("creation_time"),
                                  dt.toString(Qt::ISODate));
        }
    }

    for (const Box &b : boxes) {
        if (b.type == fourcc("trak")) {
            if (!parseTrak(moov, b.payload, b.end, error))
                return false;
        } else if (b.type == fourcc("udta")) {
            const QList<Box> udta = readBoxes(moov, b.payload, b.end);
            Box meta = findBox(udta, fourcc("meta"));
            if (meta.type == fourcc("meta")) {
                // meta is a full box: 4 bytes version/flags before children.
                const QList<Box> metaBoxes = readBoxes(moov, meta.payload + 4, meta.end);
                Box ilst = findBox(metaBoxes, fourcc("ilst"));
                if (ilst.type == fourcc("ilst")) {
                    const QList<Box> items = readBoxes(moov, ilst.payload, ilst.end);
                    for (const Box &item : items) {
                        const QList<Box> dataBoxes = readBoxes(moov, item.payload, item.end);
                        Box data = findBox(dataBoxes, fourcc("data"));
                        if (data.type != fourcc("data"))
                            continue;
                        BufferReader r(moov, data.payload, data.end);
                        r.u32(); // version/flags
                        r.u32(); // type/locale
                        QByteArray text = r.remainingBytes();
                        QString value = QString::fromUtf8(text);
                        if (item.type == fourcc("\xa9nam"))
                            m_metadata.insert(QStringLiteral("title"), value);
                        else if (item.type == fourcc("\xa9too"))
                            m_metadata.insert(QStringLiteral("encoder"), value);
                        else if (item.type == fourcc("\xa9" "day"))
                            m_metadata.insert(QStringLiteral("date"), value);
                    }
                }
            }
        }
    }
    return true;
}

bool Mp4Demuxer::parseTrak(const QByteArray &data, qint64 begin, qint64 end,
                           QString *error)
{
    Track track;
    const QList<Box> boxes = readBoxes(data, begin, end);

    Box tkhd = findBox(boxes, fourcc("tkhd"));
    if (tkhd.type == fourcc("tkhd")) {
        BufferReader r(data, tkhd.payload, tkhd.end);
        quint8 version = r.u8();
        r.u24();
        if (version == 1) {
            r.u64(); // creation
            r.u64(); // modification
            track.trackId = r.u32();
            r.u32(); // reserved
            r.u64(); // duration
        } else {
            r.u32();
            r.u32();
            track.trackId = r.u32();
            r.u32();
            r.u32();
        }
        r.u32();
        r.u32(); // reserved[2]
        r.u16(); // layer
        r.u16(); // alternate group
        r.u16(); // volume
        r.u16(); // reserved
        qint32 m[9];
        for (int i = 0; i < 9; ++i)
            m[i] = qint32(r.u32()); // 16.16 fixed
        quint32 wFixed = r.u32();
        quint32 hFixed = r.u32();
        int dispW = int(wFixed >> 16);
        int dispH = int(hFixed >> 16);
        track.info.video.width = track.info.video.width > 0 ? track.info.video.width : dispW;
        track.info.video.height = track.info.video.height > 0 ? track.info.video.height : dispH;

        // rotation from the 2x2 part of the matrix (a,b,c,d)
        const qint32 a = m[0], b = m[1], c = m[3], d = m[4];
        int rotation = 0;
        if (a == 0 && b > 0 && c < 0)
            rotation = 90;
        else if (a < 0 && d < 0)
            rotation = 180;
        else if (a == 0 && b < 0 && c > 0)
            rotation = 270;
        track.info.video.rotation = rotation;
    }

    Box edts = findBox(boxes, fourcc("edts"));
    if (edts.type == fourcc("edts")) {
        const QList<Box> eb = readBoxes(data, edts.payload, edts.end);
        Box elst = findBox(eb, fourcc("elst"));
        if (elst.type == fourcc("elst")) {
            BufferReader r(data, elst.payload, elst.end);
            quint8 version = r.u8();
            r.u24();
            quint32 count = r.u32();
            for (quint32 i = 0; i < count && r.ok(); ++i) {
                qint64 mediaTime = 0;
                if (version == 1) {
                    r.u64(); // segment duration
                    mediaTime = static_cast<qint64>(r.u64());
                } else {
                    r.u32();
                    mediaTime = static_cast<qint32>(r.u32());
                }
                r.u16(); // media_rate_integer
                r.u16(); // media_rate_fraction
                if (mediaTime >= 0) {
                    // Convert later once the movie timescale is known; store
                    // media time in the track's own timescale.
                    track.editOffsetUs = -mediaTime; // marker: raw units, fixed below
                    break;
                }
            }
        }
    }

    Box mdia = findBox(boxes, fourcc("mdia"));
    if (mdia.type != fourcc("mdia")) {
        if (error)
            *error = QStringLiteral("trak without mdia");
        return false;
    }
    const QList<Box> mdiaBoxes = readBoxes(data, mdia.payload, mdia.end);

    Box mdhd = findBox(mdiaBoxes, fourcc("mdhd"));
    if (mdhd.type != fourcc("mdhd")) {
        if (error)
            *error = QStringLiteral("mdia without mdhd");
        return false;
    }
    {
        BufferReader r(data, mdhd.payload, mdhd.end);
        quint8 version = r.u8();
        r.u24();
        if (version == 1) {
            r.u64();
            r.u64();
        } else {
            r.u32();
            r.u32();
        }
        track.timescale = r.u32();
        if (version == 1)
            r.u64();
        else
            r.u32();
        quint16 lang = r.u16();
        if (lang != 0 && lang != 0x7fff) {
            QChar chars[3] = {
                QChar(((lang >> 10) & 0x1f) + 0x60),
                QChar(((lang >> 5) & 0x1f) + 0x60),
                QChar((lang & 0x1f) + 0x60)};
            track.info.language = QString(chars, 3);
        }
    }
    if (track.timescale <= 0)
        track.timescale = 1000;

    Box hdlr = findBox(mdiaBoxes, fourcc("hdlr"));
    if (hdlr.type != fourcc("hdlr")) {
        if (error)
            *error = QStringLiteral("mdia without hdlr");
        return false;
    }
    quint32 handler = 0;
    {
        BufferReader r(data, hdlr.payload, hdlr.end);
        r.u32(); // version/flags
        r.u32(); // pre_defined
        handler = r.u32();
    }
    if (handler == fourcc("vide"))
        track.info.type = StreamInfo::Video;
    else if (handler == fourcc("soun"))
        track.info.type = StreamInfo::Audio;
    else if (handler == fourcc("sbtl") || handler == fourcc("subt") ||
             handler == fourcc("text"))
        track.info.type = StreamInfo::Subtitle;
    else
        return true; // ignore metadata tracks

    Box minf = findBox(mdiaBoxes, fourcc("minf"));
    if (minf.type != fourcc("minf"))
        return true;
    const QList<Box> minfBoxes = readBoxes(data, minf.payload, minf.end);
    Box stbl = findBox(minfBoxes, fourcc("stbl"));
    if (stbl.type != fourcc("stbl"))
        return true;

    if (!parseStbl(track, data, stbl.payload, stbl.end, error))
        return false;

    // Fix the edit offset: media_time was in the track timescale.
    if (track.editOffsetUs != 0 && track.timescale > 0) {
        track.editOffsetUs = qint64(double(track.editOffsetUs) * 1000000.0 /
                                    double(track.timescale));
        for (Sample &s : track.samples) {
            s.pts += track.editOffsetUs;
            s.dts += track.editOffsetUs;
        }
    }

    track.info.index = m_tracks.size();
    m_tracks.append(track);
    return true;
}

bool Mp4Demuxer::parseStbl(Track &track, const QByteArray &data, qint64 begin,
                           qint64 end, QString *error)
{
    if (!parseStsd(track, data, begin, end, error))
        return false;
    buildSampleTable(track, data, begin, end);
    buildKeyFrames(track);
    return true;
}

bool Mp4Demuxer::parseStsd(Track &track, const QByteArray &data, qint64 begin,
                           qint64 end, QString *error)
{
    const QList<Box> boxes = readBoxes(data, begin, end);
    Box stsd = findBox(boxes, fourcc("stsd"));
    if (stsd.type != fourcc("stsd"))
        return true;
    BufferReader r(data, stsd.payload, stsd.end);
    r.u32(); // version/flags
    quint32 count = r.u32();
    if (count == 0)
        return true;
    // First sample entry only.
    const QList<Box> entries = readBoxes(data, stsd.payload + 8, stsd.end);
    if (entries.isEmpty())
        return true;
    const Box &entry = entries.first();
    const quint32 type = entry.type;

    if (type == fourcc("avc1") || type == fourcc("avc3") ||
        type == fourcc("AVC1") || type == fourcc("avc2")) {
        track.info.video.codec = Codec::H264;
        track.info.video.codecName = QStringLiteral("H.264");
    } else if (type == fourcc("hvc1") || type == fourcc("hev1") ||
               type == fourcc("HVC1") || type == fourcc("HEV1")) {
        track.info.video.codec = Codec::HEVC;
        track.info.video.codecName = QStringLiteral("H.265");
    } else if (type == fourcc("mp4v")) {
        track.info.video.codec = Codec::Unknown;
        track.info.video.codecName = QStringLiteral("MPEG-4 Visual");
    } else if (type == fourcc("av01")) {
        track.info.video.codec = Codec::Unknown;
        track.info.video.codecName = QStringLiteral("AV1");
    } else if (type == fourcc("vp09")) {
        track.info.video.codec = Codec::Unknown;
        track.info.video.codecName = QStringLiteral("VP9");
    }

    if (track.info.type == StreamInfo::Audio) {
        AudioInfo &ai = track.info.audio;
        if (type == fourcc("ac-3")) {
            ai.codec = Codec::AC3;
            ai.codecName = QStringLiteral("AC-3");
        } else if (type == fourcc("ec-3")) {
            ai.codec = Codec::EAC3;
            ai.codecName = QStringLiteral("E-AC-3");
        } else if (type == fourcc("Opus") || type == fourcc("opus")) {
            ai.codec = Codec::OPUS;
            ai.codecName = QStringLiteral("Opus");
        } else if (type == fourcc("fLaC")) {
            ai.codec = Codec::FLAC;
            ai.codecName = QStringLiteral("FLAC");
        } else if (type == fourcc("alac")) {
            ai.codec = Codec::ALAC;
            ai.codecName = QStringLiteral("ALAC");
        } else if (type == fourcc(".mp3") || type == fourcc("mp3 ")) {
            ai.codec = Codec::MP3;
            ai.codecName = QStringLiteral("MP3");
        } else if (type == fourcc("sowt")) {
            ai.codec = Codec::PCM_S16LE;
            ai.codecName = QStringLiteral("PCM");
        } else if (type == fourcc("twos")) {
            ai.codec = Codec::PCM_S16BE;
            ai.codecName = QStringLiteral("PCM");
        } else if (type == fourcc("lpcm")) {
            ai.codec = Codec::PCM_S16LE;
            ai.codecName = QStringLiteral("PCM");
        }
    }

    switch (track.info.type) {
    case StreamInfo::Video:
        parseVisualSampleEntry(track, data, entry.payload, entry.end);
        break;
    case StreamInfo::Audio:
        parseAudioSampleEntry(track, data, entry.payload, entry.end);
        break;
    case StreamInfo::Subtitle:
        parseSubtitleSampleEntry(track, data, entry.payload, entry.end);
        break;
    }

    if (track.info.type == StreamInfo::Video && track.info.video.codec == Codec::Unknown)
        track.info.video.codecName = fourccString(type);
    if (track.info.type == StreamInfo::Audio && track.info.audio.codec == Codec::Unknown)
        track.info.audio.codecName = fourccString(type);
    return true;
}

void Mp4Demuxer::parseVisualSampleEntry(Track &track, const QByteArray &entry,
                                        qint64 payload, qint64 end)
{
    BufferReader r(entry, payload, end);
    r.skip(8); // reserved + data reference index
    r.skip(16); // pre_defined / reserved
    track.info.video.width = r.u16();
    track.info.video.height = r.u16();
    r.skip(4 + 4 + 4 + 2 + 32 + 2 + 2); // resolutions, frame count, compressor, depth

    const QList<Box> children = readBoxes(entry, payload + 78, end);
    Box avcC = findBox(children, fourcc("avcC"));
    Box hvcC = findBox(children, fourcc("hvcC"));
    Box colr = findBox(children, fourcc("colr"));
    Box pasp = findBox(children, fourcc("pasp"));
    Q_UNUSED(pasp);

    if (avcC.type == fourcc("avcC")) {
        track.info.video.extradata = entry.mid(int(avcC.payload), int(avcC.end - avcC.payload));
        H26xParamSets ps;
        parseAvcC(track.info.video.extradata, &ps);
        track.info.video.nalLengthSize = avcCNalLengthSize(track.info.video.extradata);
        if (ps.width > 0) {
            track.info.video.width = ps.width;
            track.info.video.height = ps.height;
        }
        if (ps.fps > 0)
            track.info.video.fps = ps.fps;
        if (ps.hasColorInfo) {
            track.info.video.color = ps.color;
            track.info.video.fullRange = ps.fullRange;
        }
        track.paramSets = ps.annexB;
    } else if (hvcC.type == fourcc("hvcC")) {
        track.info.video.extradata = entry.mid(int(hvcC.payload), int(hvcC.end - hvcC.payload));
        H26xParamSets ps;
        parseHvcC(track.info.video.extradata, &ps);
        track.info.video.nalLengthSize = hvcCNalLengthSize(track.info.video.extradata);
        if (ps.width > 0) {
            track.info.video.width = ps.width;
            track.info.video.height = ps.height;
        }
        track.paramSets = ps.annexB;
    }

    if (colr.type == fourcc("colr")) {
        QByteArray c = entry.mid(int(colr.payload), int(colr.end - colr.payload));
        if (c.size() >= 4 && c.left(4) == "nclx") {
            if (c.size() >= 5) {
                int primaries = quint8(c.at(4));
                if (primaries == 1)
                    track.info.video.color = ColorSpace::BT709;
                else if (primaries == 9)
                    track.info.video.color = ColorSpace::BT2020;
                else
                    track.info.video.color = ColorSpace::BT601;
            }
            if (c.size() >= 11)
                track.info.video.fullRange = (quint8(c.at(10)) & 0x80) != 0;
        }
    }

    if (track.info.video.width <= 0 || track.info.video.height <= 0) {
        track.info.video.width = 0;
        track.info.video.height = 0;
    }
}

void Mp4Demuxer::parseAudioSampleEntry(Track &track, const QByteArray &entry,
                                       qint64 payload, qint64 end)
{
    BufferReader r(entry, payload, end);
    r.skip(8); // reserved + data reference index
    quint16 version = r.u16();
    r.skip(6); // revision + vendor
    quint16 channels = r.u16();
    quint16 sampleSize = r.u16();
    r.skip(4); // pre_defined + reserved
    quint32 sampleRate = r.u32() >> 16;
    qint64 childStart = payload + 28;
    if (version == 1)
        childStart += 16;
    else if (version == 2)
        childStart += 36;

    AudioInfo &ai = track.info.audio;
    ai.channels = channels;
    ai.sampleRate = int(sampleRate);
    ai.bitsPerSample = sampleSize;

    const quint32 type = 0; // sample entry type was already mapped in parseStsd

    const QList<Box> children = readBoxes(entry, childStart, end);
    Box esds = findBox(children, fourcc("esds"));
    Box dOps = findBox(children, fourcc("dOps"));
    Box dac3 = findBox(children, fourcc("dac3"));
    Box dec3 = findBox(children, fourcc("dec3"));
    Box dfLa = findBox(children, fourcc("dfLa"));
    Box alac = findBox(children, fourcc("alac"));
    Box wave = findBox(children, fourcc("wave"));
    if (esds.type != fourcc("esds") && wave.type == fourcc("wave")) {
        // QuickTime: descriptors live inside a wave box.
        const QList<Box> waveChildren = readBoxes(entry, wave.payload, wave.end);
        Box wEsds = findBox(waveChildren, fourcc("esds"));
        if (wEsds.type == fourcc("esds"))
            esds = wEsds;
    }

    if (esds.type == fourcc("esds")) {
        QByteArray payloadData = entry.mid(int(esds.payload), int(esds.end - esds.payload));
        QByteArray asc;
        int objectType = 0;
        quint32 avgBitrate = 0;
        // Descriptor parser.
        std::function<void(const QByteArray &)> parseDesc = [&](const QByteArray &d) {
            int pos = 0;
            while (pos + 2 <= d.size()) {
                int tag = quint8(d.at(pos++));
                int len = 0;
                for (int i = 0; i < 4 && pos < d.size(); ++i) {
                    quint8 b = quint8(d.at(pos++));
                    len = (len << 7) | (b & 0x7f);
                    if (!(b & 0x80))
                        break;
                }
                if (len < 0 || pos + len > d.size())
                    len = d.size() - pos;
                if (tag == 0x03) {
                    int p = pos + 2;
                    if (p < pos + len) {
                        quint8 flags = quint8(d.at(p++));
                        if (flags & 0x80)
                            p += 2;
                        if (flags & 0x40)
                            p += 1 + quint8(d.at(p));
                        if (flags & 0x20)
                            p += 2;
                        if (p < pos + len)
                            parseDesc(d.mid(p, pos + len - p));
                    }
                } else if (tag == 0x04) {
                    if (len >= 13) {
                        objectType = quint8(d.at(pos));
                        avgBitrate = (quint32(quint8(d.at(pos + 9))) << 24) |
                                     (quint32(quint8(d.at(pos + 10))) << 16) |
                                     (quint32(quint8(d.at(pos + 11))) << 8) |
                                     quint32(quint8(d.at(pos + 12)));
                        int p = pos + 13;
                        if (p < pos + len)
                            parseDesc(d.mid(p, pos + len - p));
                    }
                } else if (tag == 0x05) {
                    asc = d.mid(pos, len);
                }
                pos += len;
            }
        };
        parseDesc(payloadData);

        if (!asc.isEmpty()) {
            ai.extradata = asc;
            int aot = (quint8(asc.at(0)) >> 3) & 0x1f;
            int srIndex = ((quint8(asc.at(0)) & 0x07) << 1) |
                          (asc.size() > 1 ? (quint8(asc.at(1)) >> 7) : 0);
            int chConfig = asc.size() > 1 ? ((quint8(asc.at(1)) >> 3) & 0x0f) : 0;
            static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000,
                                        24000, 22050, 16000, 12000, 11025, 8000, 7350};
            if (ai.sampleRate <= 0 && srIndex < 13)
                ai.sampleRate = rates[srIndex];
            if (ai.channels <= 0 && chConfig > 0)
                ai.channels = aacChannelCount(chConfig);
            if (aot == 2 || aot == 5 || aot == 29)
                ai.codec = Codec::AAC;
        }
        if (objectType == 0x69 || objectType == 0x6b)
            ai.codec = Codec::MP3;
        else if (objectType == 0x6a)
            ai.codec = ai.codec == Codec::Unknown ? Codec::MP2 : ai.codec;
        else if (objectType == 0xa5)
            ai.codec = Codec::AC3;
        else if (objectType == 0xa6)
            ai.codec = Codec::EAC3;
        if (avgBitrate > 0)
            ai.bitrate = avgBitrate;
        if (ai.codec == Codec::AAC && ai.codecName.isEmpty())
            ai.codecName = QStringLiteral("AAC");
    }

    if (dOps.type == fourcc("dOps")) {
        QByteArray d = entry.mid(int(dOps.payload), int(dOps.end - dOps.payload));
        BufferReader or_(d);
        or_.u8(); // version
        int outChannels = or_.u8();
        quint16 preSkip = or_.u16();
        quint32 inputRate = or_.u32();
        qint16 gain = qint16(or_.u16());
        int mappingFamily = or_.u8();
        QByteArray head("OpusHead", 8);
        head.append(char(1));
        head.append(char(outChannels));
        appendLe16(head, preSkip);
        appendLe32(head, inputRate);
        appendLe16(head, quint16(gain));
        head.append(char(mappingFamily));
        if (mappingFamily != 0) {
            int streamCount = or_.u8();
            int coupled = or_.u8();
            head.append(char(streamCount));
            head.append(char(coupled));
            for (int i = 0; i < outChannels && or_.ok(); ++i)
                head.append(char(or_.u8()));
        }
        ai.codec = Codec::OPUS;
        ai.extradata = head;
        ai.channels = outChannels > 0 ? outChannels : ai.channels;
        ai.sampleRate = 48000;
        ai.codecName = QStringLiteral("Opus");
    }

    if (dac3.type == fourcc("dac3")) {
        QByteArray d = entry.mid(int(dac3.payload), int(dac3.end - dac3.payload));
        if (d.size() >= 3) {
            quint8 b0 = quint8(d.at(0));
            quint8 b1 = quint8(d.at(1));
            int fscod = (b0 >> 6) & 0x03;
            int acmod = (b1 >> 3) & 0x07;
            int lfeon = (b1 >> 2) & 0x01;
            static const int rates[] = {48000, 44100, 32000};
            static const int chans[] = {2, 1, 2, 3, 3, 4, 4, 5};
            if (fscod < 3)
                ai.sampleRate = rates[fscod];
            ai.channels = chans[acmod] + lfeon;
            ai.codec = Codec::AC3;
            ai.codecName = QStringLiteral("AC-3");
        }
    }

    if (dec3.type == fourcc("dec3")) {
        ai.codec = Codec::EAC3;
        ai.codecName = QStringLiteral("E-AC-3");
        ai.sampleRate = ai.sampleRate > 0 ? ai.sampleRate : 48000;
    }

    if (dfLa.type == fourcc("dfLa")) {
        QByteArray d = entry.mid(int(dfLa.payload), int(dfLa.end - dfLa.payload));
        if (d.size() >= 8) {
            int type = quint8(d.at(4)) & 0x7f;
            int len = (quint8(d.at(5)) << 16) | (quint8(d.at(6)) << 8) | quint8(d.at(7));
            if (type == 0 && len >= 34 && d.size() >= 8 + len) {
                ai.extradata = d.mid(8, 34);
                const uchar *si = reinterpret_cast<const uchar *>(ai.extradata.constData());
                ai.sampleRate = (si[10] << 12) | (si[11] << 4) | (si[12] >> 4);
                ai.channels = ((si[12] >> 1) & 0x07) + 1;
                ai.bitsPerSample = (((si[12] & 0x01) << 4) | (si[13] >> 4)) + 1;
                ai.codec = Codec::FLAC;
                ai.codecName = QStringLiteral("FLAC");
            }
        }
    }

    if (alac.type == fourcc("alac")) {
        ai.extradata = entry.mid(int(alac.payload), int(alac.end - alac.payload));
        ai.codec = Codec::ALAC;
        ai.codecName = QStringLiteral("ALAC");
    }

    if (ai.codecName.isEmpty()) {
        ai.codecName = QStringLiteral("unknown");
    }
}

void Mp4Demuxer::parseSubtitleSampleEntry(Track &track, const QByteArray &entry,
                                          qint64 payload, qint64 end)
{
    Q_UNUSED(entry);
    Q_UNUSED(payload);
    Q_UNUSED(end);
    // The type is mapped by the caller through StreamInfo::Subtitle; we
    // record a generic text format and decode the sample payload later.
    track.info.subtitle.format = QStringLiteral("tx3g");
    track.info.subtitle.codec = Codec::Unknown;
}

void Mp4Demuxer::buildSampleTable(Track &track, const QByteArray &data, qint64 begin,
                                  qint64 end)
{
    const QList<Box> boxes = readBoxes(data, begin, end);
    Box stts = findBox(boxes, fourcc("stts"));
    Box ctts = findBox(boxes, fourcc("ctts"));
    Box stsc = findBox(boxes, fourcc("stsc"));
    Box stsz = findBox(boxes, fourcc("stsz"));
    Box stco = findBox(boxes, fourcc("stco"));
    Box co64 = findBox(boxes, fourcc("co64"));
    Box stss = findBox(boxes, fourcc("stss"));

    if (stsz.type != fourcc("stsz") || (stco.type != fourcc("stco") && co64.type != fourcc("co64")))
        return;

    // Sample sizes.
    QVector<quint32> sizes;
    {
        BufferReader r(data, stsz.payload, stsz.end);
        r.u32(); // version/flags
        quint32 sampleSize = r.u32();
        quint32 count = r.u32();
        sizes.reserve(int(count));
        if (sampleSize != 0) {
            for (quint32 i = 0; i < count; ++i)
                sizes.append(sampleSize);
        } else {
            for (quint32 i = 0; i < count && r.ok(); ++i)
                sizes.append(r.u32());
        }
    }
    if (sizes.isEmpty())
        return;

    // Chunk offsets.
    QVector<qint64> chunkOffsets;
    if (stco.type == fourcc("stco")) {
        BufferReader r(data, stco.payload, stco.end);
        r.u32();
        quint32 count = r.u32();
        chunkOffsets.reserve(int(count));
        for (quint32 i = 0; i < count && r.ok(); ++i)
            chunkOffsets.append(qint64(r.u32()));
    } else {
        BufferReader r(data, co64.payload, co64.end);
        r.u32();
        quint32 count = r.u32();
        chunkOffsets.reserve(int(count));
        for (quint32 i = 0; i < count && r.ok(); ++i)
            chunkOffsets.append(qint64(r.u64()));
    }

    // Sample-to-chunk.
    struct StscEntry { quint32 firstChunk; quint32 samplesPerChunk; };
    QVector<StscEntry> stscEntries;
    if (stsc.type == fourcc("stsc")) {
        BufferReader r(data, stsc.payload, stsc.end);
        r.u32();
        quint32 count = r.u32();
        stscEntries.reserve(int(count));
        for (quint32 i = 0; i < count && r.ok(); ++i) {
            StscEntry e;
            e.firstChunk = r.u32();
            e.samplesPerChunk = r.u32();
            r.u32(); // sample description index
            stscEntries.append(e);
        }
    }
    if (stscEntries.isEmpty())
        return;

    // Decode timestamps.
    QVector<qint64> dts(sizes.size(), 0);
    if (stts.type == fourcc("stts")) {
        BufferReader r(data, stts.payload, stts.end);
        r.u32();
        quint32 count = r.u32();
        qint64 cur = 0;
        int sample = 0;
        for (quint32 i = 0; i < count && r.ok(); ++i) {
            quint32 n = r.u32();
            quint32 delta = r.u32();
            for (quint32 j = 0; j < n && sample < dts.size(); ++j) {
                dts[sample] = qint64(double(cur) * 1000000.0 / double(track.timescale));
                cur += delta;
                ++sample;
            }
        }
    }
    QVector<qint64> ctsOffsets(sizes.size(), 0);
    if (ctts.type == fourcc("ctts")) {
        BufferReader r(data, ctts.payload, ctts.end);
        quint8 version = r.u8();
        r.u24();
        quint32 count = r.u32();
        int sample = 0;
        for (quint32 i = 0; i < count && r.ok(); ++i) {
            quint32 n = r.u32();
            qint64 off = version == 0 ? qint64(r.u32()) : qint64(qint32(r.u32()));
            for (quint32 j = 0; j < n && sample < ctsOffsets.size(); ++j)
                ctsOffsets[sample++] = qint64(double(off) * 1000000.0 /
                                              double(track.timescale));
        }
    }

    QVector<bool> keyFlags(sizes.size(), true);
    if (stss.type == fourcc("stss") && track.info.type == StreamInfo::Video) {
        keyFlags.fill(false);
        BufferReader r(data, stss.payload, stss.end);
        r.u32();
        quint32 count = r.u32();
        for (quint32 i = 0; i < count && r.ok(); ++i) {
            quint32 n = r.u32();
            if (n > 0 && n <= quint32(keyFlags.size()))
                keyFlags[int(n - 1)] = true;
        }
    }

    track.samples.reserve(sizes.size());
    int sampleIndex = 0;
    int stscIdx = 0;
    for (int chunk = 0; chunk < chunkOffsets.size() && sampleIndex < sizes.size(); ++chunk) {
        const quint32 chunkNumber = quint32(chunk + 1);
        while (stscIdx + 1 < stscEntries.size() &&
               stscEntries[stscIdx + 1].firstChunk <= chunkNumber)
            ++stscIdx;
        quint32 perChunk = stscEntries[stscIdx].samplesPerChunk;
        qint64 offset = chunkOffsets[chunk];
        for (quint32 s = 0; s < perChunk && sampleIndex < sizes.size(); ++s) {
            Sample smp;
            smp.offset = offset;
            smp.size = int(sizes[sampleIndex]);
            smp.dts = dts[sampleIndex];
            smp.pts = dts[sampleIndex] + ctsOffsets[sampleIndex];
            smp.key = keyFlags[sampleIndex];
            smp.keyKnown = stss.type == fourcc("stss") && track.info.type == StreamInfo::Video;
            track.samples.append(smp);
            offset += sizes[sampleIndex];
            ++sampleIndex;
        }
    }

    for (int i = 0; i + 1 < track.samples.size(); ++i) {
        qint64 d = track.samples[i + 1].dts - track.samples[i].dts;
        track.samples[i].duration = d > 0 ? d : 0;
    }
    if (!track.samples.isEmpty())
        track.samples.last().duration = track.samples.last().duration > 0
                ? track.samples.last().duration : 0;

    if (track.info.type == StreamInfo::Video && track.info.video.fps <= 0.0 &&
        track.samples.size() >= 2) {
        qint64 span = track.samples.last().pts - track.samples.first().pts;
        if (span > 0)
            track.info.video.fps = double(track.samples.size() - 1) * 1000000.0 /
                                   double(span);
    }
}

void Mp4Demuxer::buildKeyFrames(Track &track)
{
    track.keyFrames.clear();
    for (int i = 0; i < track.samples.size(); ++i) {
        if (track.samples[i].key)
            track.keyFrames.append(i);
    }
    if (track.keyFrames.isEmpty() && !track.samples.isEmpty()) {
        // No stss: assume the first sample is a sync point. Playback refines
        // this while decoding by checking IDR/IRAP NAL types.
        track.keyFrames.append(0);
    }
}

void Mp4Demuxer::selectDefaultStreams()
{
    m_videoStream = -1;
    m_audioStream = -1;
    m_subtitleStream = -1;
    for (const Track &t : m_tracks) {
        if (t.info.type == StreamInfo::Video && m_videoStream < 0)
            m_videoStream = t.info.index;
        else if (t.info.type == StreamInfo::Audio && m_audioStream < 0)
            m_audioStream = t.info.index;
        else if (t.info.type == StreamInfo::Subtitle && m_subtitleStream < 0)
            m_subtitleStream = t.info.index;
    }
}

bool Mp4Demuxer::readPacket(Packet &packet)
{
    if (m_eof)
        return false;

    while (true) {
        int best = -1;
        qint64 bestDts = std::numeric_limits<qint64>::max();
        for (int i = 0; i < m_tracks.size(); ++i) {
            Track &t = m_tracks[i];
            if (t.info.index != m_videoStream && t.info.index != m_audioStream &&
                t.info.index != m_subtitleStream)
                continue;
            if (t.cursor >= t.samples.size())
                continue;
            const qint64 dts = t.samples[t.cursor].dts;
            if (dts < bestDts) {
                bestDts = dts;
                best = i;
            }
        }
        if (best < 0) {
            m_eof = true;
            return false;
        }
        Track &t = m_tracks[best];
        const Sample smp = t.samples[t.cursor++];
        if (smp.size <= 0)
            continue;
        QByteArray data = m_file.readAt(smp.offset, smp.size);
        if (data.size() != smp.size) {
            m_error = QStringLiteral("short read at %1").arg(smp.offset);
            continue;
        }

        packet.stream = t.info.index;
        packet.pts = smp.pts;
        packet.dts = smp.dts;
        packet.duration = smp.duration;
        packet.key = smp.key;

        if (t.info.type == StreamInfo::Video &&
            (t.info.video.codec == Codec::H264 || t.info.video.codec == Codec::HEVC)) {
            const bool prepend = smp.key || t.needParams;
            packet.data = lengthPrefixedToAnnexB(data, t.info.video.nalLengthSize,
                                                 t.paramSets, prepend);
            // Refine the key flag from the bitstream when stss was absent.
            if (!smp.keyKnown) {
                const QList<QByteArray> nals = splitAnnexB(packet.data);
                for (const QByteArray &nal : nals) {
                    if (t.info.video.codec == Codec::H264 && h264NalType(nal) == 5) {
                        packet.key = true;
                        break;
                    }
                    if (t.info.video.codec == Codec::HEVC) {
                        int type = hevcNalType(nal);
                        if (type >= 16 && type <= 23) {
                            packet.key = true;
                            break;
                        }
                    }
                }
            }
            t.needParams = false;
        } else {
            packet.data = data;
        }
        return true;
    }
}

bool Mp4Demuxer::seek(qint64 targetUs)
{
    if (targetUs < 0)
        targetUs = 0;
    if (m_durationUs > 0 && targetUs > m_durationUs)
        targetUs = qMax<qint64>(0, m_durationUs - 1000);
    m_eof = false;

    for (Track &t : m_tracks) {
        if (t.info.index != m_videoStream && t.info.index != m_audioStream &&
            t.info.index != m_subtitleStream)
            continue;
        if (t.samples.isEmpty()) {
            t.cursor = 0;
            continue;
        }
        if (t.info.type == StreamInfo::Video) {
            int chosen = 0;
            bool found = false;
            if (!t.keyFrames.isEmpty()) {
                int lo = 0, hi = t.keyFrames.size() - 1;
                while (lo <= hi) {
                    int mid = (lo + hi) / 2;
                    const Sample &s = t.samples[t.keyFrames[mid]];
                    if (s.pts <= targetUs) {
                        chosen = t.keyFrames[mid];
                        found = true;
                        lo = mid + 1;
                    } else {
                        hi = mid - 1;
                    }
                }
                if (!found)
                    chosen = t.keyFrames.first();
            } else {
                chosen = findSampleAt(t, targetUs, false, true);
            }
            t.cursor = chosen;
            t.needParams = true;
        } else {
            t.cursor = findSampleAt(t, qMax<qint64>(0, targetUs - 200000), false, false);
        }
    }
    return true;
}

int Mp4Demuxer::findSampleAt(Track &track, qint64 targetUs, bool key,
                             bool preferBefore) const
{
    Q_UNUSED(key);
    if (track.samples.isEmpty())
        return 0;
    int lo = 0, hi = track.samples.size() - 1;
    int result = preferBefore ? 0 : track.samples.size() - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (track.samples[mid].dts < targetUs) {
            result = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (!preferBefore && result + 1 < track.samples.size())
        ++result;
    return qBound(0, result, track.samples.size() - 1);
}

} // namespace media
} // namespace dmr
