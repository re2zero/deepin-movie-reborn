// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "rawvideodemuxer.h"
#include "h26x.h"

#include <QFileInfo>
#include <QMap>

#include <cmath>
#include <limits>

namespace dmr {
namespace media {

namespace {

constexpr qint64 kProbeSize = 4LL << 20;
constexpr qint64 kScanChunk = 1LL << 20;

// Sequential Annex-B NAL splitter that works on large files without mapping
// or loading them. Each NAL reports its byte range so packets can be read on
// demand.
class AnnexBScanner
{
public:
    struct Nal {
        qint64 start = -1;   // offset of the 00 00 01 start code
        qint64 payload = -1; // first NAL byte
        qint64 end = -1;     // next start code, or EOF
        uchar header[3] = {0, 0, 0};
        int headerSize = 0;
    };

    AnnexBScanner(FileReader &file, qint64 size) : m_file(file), m_size(size) {}

    bool next(Nal *nal)
    {
        for (;;) {
            qint64 start = -1, payload = -1;
            if (m_pendingStart >= 0) {
                start = m_pendingStart;
                payload = m_pendingPayload;
                m_pendingStart = -1;
                m_pendingPayload = -1;
            } else if (!findStartCode(m_searchPos, &start, &payload)) {
                return false;
            }

            qint64 nextStart = -1, nextPayload = -1;
            if (findStartCode(payload, &nextStart, &nextPayload)) {
                m_pendingStart = nextStart;
                m_pendingPayload = nextPayload;
            }
            const qint64 end = m_pendingStart >= 0 ? m_pendingStart : m_size;
            m_searchPos = payload;
            if (end <= payload)
                continue; // empty NAL, keep scanning

            nal->start = start;
            nal->payload = payload;
            nal->end = end;
            nal->headerSize = 0;
            const QByteArray header = m_file.readAt(payload, 3);
            nal->headerSize = header.size();
            for (int i = 0; i < header.size() && i < 3; ++i)
                nal->header[i] = static_cast<uchar>(header.at(i));
            return true;
        }
    }

private:
    // Finds the first 00 00 01 at or after from. Reads 1 MiB chunks with a
    // two byte overlap so a start code spanning a boundary is still found.
    bool findStartCode(qint64 from, qint64 *start, qint64 *payload)
    {
        if (from < 0 || from >= m_size)
            return false;
        qint64 pos = from;
        QByteArray carry;
        while (pos < m_size) {
            const QByteArray chunk = m_file.readAt(pos, qMin(kScanChunk, m_size - pos));
            if (chunk.isEmpty())
                return false;
            const QByteArray window = carry + chunk;
            const qint64 base = pos - carry.size();
            const uchar *p = reinterpret_cast<const uchar *>(window.constData());
            const int limit = window.size() - 2;
            for (int i = 0; i < limit; ++i) {
                if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1)
                    continue;
                const qint64 sc = base + i;
                if (sc < from)
                    continue;
                *start = sc;
                *payload = sc + 3;
                return true;
            }
            carry = window.right(2);
            pos += chunk.size();
        }
        return false;
    }

    FileReader &m_file;
    qint64 m_size = 0;
    qint64 m_searchPos = 0;
    qint64 m_pendingStart = -1;
    qint64 m_pendingPayload = -1;
};

QString suffixOf(const QString &path)
{
    return QFileInfo(path).suffix().toLower();
}

} // namespace

Codec detectRawVideoCodec(const QByteArray &head, const QString &path)
{
    bool hevcParameterSet = false;
    const QList<QByteArray> nals = splitAnnexB(head);
    for (const QByteArray &nal : nals) {
        if (nal.size() < 3)
            continue;
        const uchar b0 = static_cast<quint8>(nal.at(0));
        if (b0 & 0x80)
            continue; // forbidden_zero_bit

        // HEVC parameter sets use layer id 0 and temporal_id_plus1 != 0.
        const int hevcType = (b0 >> 1) & 0x3f;
        if ((b0 & 0x01) == 0 && (static_cast<quint8>(nal.at(1)) & 0x07) != 0 &&
            (hevcType == 32 || hevcType == 33 || hevcType == 34)) {
            if (hevcType != 33) {
                hevcParameterSet = true;
            } else {
                H26xParamSets ps;
                if (parseHevcSps(nal, &ps) && ps.width > 0 && ps.height > 0)
                    return Codec::HEVC;
            }
        }

        if (h264NalType(nal) == 7) {
            H26xParamSets ps;
            if (parseH264Sps(nal, &ps) && ps.width > 0 && ps.height > 0)
                return Codec::H264;
        }
    }

    const QString suffix = suffixOf(path);
    if (hevcParameterSet || suffix == QLatin1String("h265") ||
        suffix == QLatin1String("265") || suffix == QLatin1String("hevc") ||
        suffix == QLatin1String("hev"))
        return Codec::HEVC;
    if (suffix == QLatin1String("h264") || suffix == QLatin1String("264") ||
        suffix == QLatin1String("avc"))
        return Codec::H264;
    return Codec::Unknown;
}

bool RawVideoDemuxer::open(const QString &path, QString *error)
{
    m_error.clear();
    m_units.clear();
    m_paramData.clear();
    m_streams.clear();
    m_durationUs = 0;
    m_cursor = 0;
    m_fps = 25.0;
    m_codec = Codec::H264;
    m_file.close();

    if (!buildIndex(path)) {
        m_file.close();
        if (error)
            *error = m_error;
        return false;
    }
    if (error)
        error->clear();
    return true;
}

bool RawVideoDemuxer::buildIndex(const QString &path)
{
    if (!m_file.open(path)) {
        m_error = m_file.errorString();
        return false;
    }
    const qint64 size = m_file.size();
    if (size < 16) {
        m_error = QStringLiteral("file is too small");
        return false;
    }

    const QByteArray head = m_file.readAt(0, qMin(size, kProbeSize));
    m_codec = detectRawVideoCodec(head, path);
    if (m_codec == Codec::Unknown) {
        m_error = QStringLiteral("not an H.264/HEVC Annex-B stream");
        return false;
    }

    StreamInfo info;
    info.type = StreamInfo::Video;
    info.index = 0;
    info.video.codec = m_codec;
    info.video.codecName = QString::fromLatin1(codecName(m_codec));
    info.defaultStream = true;

    AnnexBScanner scanner(m_file, size);
    AnnexBScanner::Nal nal;
    QVector<AccessUnit> units;
    QMap<int, QByteArray> paramNals;
    H26xParamSets paramInfo;
    bool haveSps = false;
    QMap<int, QByteArray> initialParams;
    bool haveInitialParams = false;
    bool auOpen = false, auHasVcl = false, auKey = false;
    qint64 auStart = 0, pendingStart = -1, lastNalEnd = 0;

    auto closeUnit = [&](qint64 end) {
        if (!auOpen || !auHasVcl || end <= auStart)
            return;
        AccessUnit unit;
        unit.offset = auStart;
        unit.size = int(qMin<qint64>(end - auStart, std::numeric_limits<int>::max()));
        unit.key = auKey;
        units.append(unit);
        auOpen = false;
        auHasVcl = false;
        auKey = false;
        pendingStart = -1;
    };

    while (scanner.next(&nal)) {
        int type = -1;
        bool vcl = false, pictureStart = false, keyFrame = false;
        bool parameterSet = false, sps = false;

        if (m_codec == Codec::H264) {
            if (nal.headerSize < 1)
                continue;
            type = nal.header[0] & 0x1f;
            vcl = type >= 1 && type <= 5;
            // first_mb_in_slice == 0 is coded as a single leading '1' bit,
            // which is the first bit after the one byte NAL header.
            pictureStart = (type == 1 || type == 2 || type == 5) &&
                           nal.headerSize >= 2 && (nal.header[1] & 0x80) != 0;
            keyFrame = type == 5;
            parameterSet = type == 7 || type == 8 || type == 13;
            sps = type == 7;
        } else {
            if (nal.headerSize < 2)
                continue;
            type = (nal.header[0] >> 1) & 0x3f;
            vcl = type <= 9 || (type >= 16 && type <= 21);
            // first_slice_segment_in_pic_flag is the first bit after the two
            // byte NAL header.
            pictureStart = (type <= 9 || (type >= 16 && type <= 21)) &&
                           nal.headerSize >= 3 && (nal.header[2] & 0x80) != 0;
            keyFrame = type >= 16 && type <= 23; // BLA/IDR/CRA
            parameterSet = type >= 32 && type <= 34;
            sps = type == 33;
        }

        if (parameterSet) {
            const QByteArray nalData = m_file.readAt(nal.payload, nal.end - nal.payload);
            if (!nalData.isEmpty())
                paramNals.insert(type, nalData);
            if (sps && !haveSps) {
                H26xParamSets ps;
                const bool ok = m_codec == Codec::H264 ? parseH264Sps(nalData, &ps)
                                                       : parseHevcSps(nalData, &ps);
                if (ok && ps.width > 0 && ps.height > 0) {
                    haveSps = true;
                    paramInfo = ps;
                }
            }
        }

        // Keep the parameter sets that precede the first keyframe: those match
        // the initial sequence and stay valid if the stream later switches
        // resolution (in-band repeats will override them anyway).
        if (pictureStart && keyFrame && !haveInitialParams) {
            initialParams = paramNals;
            haveInitialParams = true;
        }

        if (!auOpen) {
            auOpen = true;
            auStart = nal.start;
            auHasVcl = false;
            auKey = false;
            pendingStart = -1;
        }
        if (pictureStart && auHasVcl) {
            // Trailing non-VCL NALs (SEI, parameter sets, AUD) belong to the
            // next access unit, so end the previous one before them.
            const qint64 end = pendingStart >= 0 ? pendingStart : nal.start;
            closeUnit(end);
            auOpen = true;
            auStart = end;
            auHasVcl = false;
            auKey = false;
            pendingStart = -1;
        }
        if (vcl) {
            auHasVcl = true;
            if (keyFrame)
                auKey = true;
        } else if (auHasVcl && pendingStart < 0) {
            pendingStart = nal.start;
        }
        lastNalEnd = nal.end;
    }
    closeUnit(lastNalEnd);

    if (!haveSps) {
        m_error = m_codec == Codec::HEVC
                ? QStringLiteral("no HEVC sequence parameter set found")
                : QStringLiteral("no H.264 sequence parameter set found");
        return false;
    }
    if (units.isEmpty()) {
        m_error = QStringLiteral("no video frames found");
        return false;
    }

    info.video.width = h26xDisplayWidth(paramInfo.width, paramInfo);
    info.video.height = paramInfo.height;
    info.video.color = paramInfo.hasColorInfo
            ? paramInfo.color
            : defaultColorSpace(info.video.width, info.video.height);
    info.video.fullRange = paramInfo.fullRange;
    if (paramInfo.fps > 1.0 && paramInfo.fps < 300.0)
        m_fps = paramInfo.fps;
    info.video.fps = m_fps;

    // Build the parameter-set prefix once. Every keyframe gets it so seeking
    // to a later IDR/IRAP frame does not rely on in-band repeats.
    const QMap<int, QByteArray> &prefixParams =
            haveInitialParams ? initialParams : paramNals;
    for (auto it = prefixParams.constBegin(); it != prefixParams.constEnd(); ++it)
        appendAnnexBNal(m_paramData, it.value());

    // Raw streams carry no timestamps: derive a constant cadence from the
    // SPS VUI timing info (25 fps fallback, matching ffplay).
    const qint64 frameUs = qint64(std::llround(1000000.0 / m_fps));
    for (int i = 0; i < units.size(); ++i)
        units[i].ptsUs = qint64(std::llround(double(i) * 1000000.0 / m_fps));
    for (int i = 0; i + 1 < units.size(); ++i)
        units[i].durationUs = units[i + 1].ptsUs - units[i].ptsUs;
    units.last().durationUs = frameUs;
    m_durationUs = units.last().ptsUs + units.last().durationUs;

    m_units = units;
    m_streams.append(info);
    m_streamIndex = info.index;
    m_cursor = 0;
    m_videoStream = info.index;
    m_audioStream = -1;
    m_subtitleStream = -1;
    return true;
}

bool RawVideoDemuxer::readPacket(Packet &packet)
{
    if (m_cursor < 0 || m_cursor >= m_units.size())
        return false;

    const AccessUnit &unit = m_units.at(m_cursor++);
    m_error.clear();
    QByteArray data = m_file.readAt(unit.offset, unit.size);
    if (data.size() != unit.size) {
        m_error = QStringLiteral("failed to read video frame");
        return false;
    }
    if (unit.key && !m_paramData.isEmpty()) {
        QByteArray withParams;
        withParams.reserve(m_paramData.size() + data.size());
        withParams.append(m_paramData);
        withParams.append(data);
        packet.data = withParams;
    } else {
        packet.data = data;
    }
    packet.stream = m_streamIndex;
    packet.pts = unit.ptsUs;
    packet.dts = unit.ptsUs;
    packet.duration = unit.durationUs;
    packet.key = unit.key;
    return true;
}

bool RawVideoDemuxer::seek(qint64 targetUs)
{
    if (m_units.isEmpty())
        return false;
    if (targetUs < 0)
        targetUs = 0;

    // Restart from the closest IDR/IRAP at or before the target.
    int chosen = 0;
    for (int i = m_units.size() - 1; i >= 0; --i) {
        if (m_units.at(i).key && m_units.at(i).ptsUs <= targetUs) {
            chosen = i;
            break;
        }
    }
    m_cursor = chosen;
    m_error.clear();
    return true;
}

} // namespace media
} // namespace dmr
