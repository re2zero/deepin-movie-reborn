// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mediasource.h"
#include "audiodemuxer.h"
#include "mp4demuxer.h"
#include "avidemuxer.h"
#include "flvdemuxer.h"
#include "mkvdemuxer.h"
#include "rawvideodemuxer.h"
#include "tsdemuxer.h"

#include <QFile>
#include <QFileInfo>
#include <QtEndian>

namespace dmr {
namespace media {

namespace {

QString lowerSuffix(const QString &path)
{
    return QFileInfo(path).suffix().toLower();
}

bool looksLikeMp4(const QByteArray &head)
{
    if (head.size() < 8)
        return false;
    const char *p = head.constData();
    const quint32 type = (quint32(quint8(p[4])) << 24) | (quint32(quint8(p[5])) << 16) |
                         (quint32(quint8(p[6])) << 8) | quint32(quint8(p[7]));
    return type == 0x66747970 /*ftyp*/ || type == 0x6d6f6f76 /*moov*/ ||
           type == 0x6d646174 /*mdat*/ || type == 0x77696465 /*wide*/ ||
           type == 0x73747970 /*styp*/ || type == 0x736b6970 /*skip*/ ||
           type == 0x66726565 /*free*/;
}

bool looksLikeMkv(const QByteArray &head)
{
    return head.size() >= 4 && quint8(head.at(0)) == 0x1a && quint8(head.at(1)) == 0x45 &&
           quint8(head.at(2)) == 0xdf && quint8(head.at(3)) == 0xa3;
}

bool looksLikeAvi(const QByteArray &head)
{
    return head.size() >= 12 && head.left(4) == "RIFF" && head.mid(8, 4) == "AVI ";
}

bool looksLikeFlv(const QByteArray &head)
{
    return head.size() >= 3 && head.left(3) == "FLV";
}

bool looksLikeTs(const QByteArray &head)
{
    if (head.size() < 188 * 2)
        return false;
    // 188-byte packets with 0x47 sync bytes; also accept 192-byte M2TS and
    // 204-byte (188 + 16 byte fill) variants.
    int sync188 = 0, sync192 = 0, sync204 = 0;
    for (int i = 0; i + 188 < head.size() && i < 188 * 8; i += 188)
        if (quint8(head.at(i)) == 0x47)
            ++sync188;
    for (int i = 0; i + 192 < head.size() && i < 192 * 8; i += 192)
        if (quint8(head.at(i + 4)) == 0x47)
            ++sync192;
    for (int i = 0; i + 188 < head.size() && i < 204 * 8; i += 204)
        if (quint8(head.at(i)) == 0x47)
            ++sync204;
    return sync188 >= 2 || sync192 >= 2 || sync204 >= 2;
}

bool looksLikeOgg(const QByteArray &head)
{
    return head.size() >= 4 && head.left(4) == "OggS";
}

bool looksLikeWav(const QByteArray &head)
{
    return head.size() >= 12 && head.left(4) == "RIFF" && head.mid(8, 4) == "WAVE";
}

bool looksLikeFlac(const QByteArray &head)
{
    return head.size() >= 4 && head.left(4) == "fLaC";
}

bool looksLikeAdts(const QByteArray &head)
{
    if (head.size() < 7)
        return false;
    const uchar *p = reinterpret_cast<const uchar *>(head.constData());
    return p[0] == 0xFF && (p[1] & 0xF6) == 0xF0;
}

bool looksLikeAc3(const QByteArray &head)
{
    return head.size() >= 2 && quint8(head.at(0)) == 0x0B &&
           quint8(head.at(1)) == 0x77;
}

bool looksLikeDts(const QByteArray &head)
{
    if (head.size() < 4)
        return false;
    const quint32 sync = qFromBigEndian<quint32>(
            reinterpret_cast<const uchar *>(head.constData()));
    // 16-bit big/little endian DTS core. 14-bit core streams are left to
    // containers that carry a proper codec header.
    return sync == 0x7FFE8001u || sync == 0xFE7F0180u;
}

bool looksLikeMp3(const QByteArray &head)
{
    if (head.size() >= 3 && head.left(3) == "ID3")
        return true;
    if (head.size() < 4)
        return false;
    const uchar *p = reinterpret_cast<const uchar *>(head.constData());
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
        return false;
    // MPEG version 1 is reserved; layer 0 is reserved (this also rejects
    // ADTS AAC, which starts with 0xFFF1/0xFFF9).
    return ((p[1] >> 3) & 0x03) != 1 && ((p[1] >> 1) & 0x03) != 0;
}

bool looksLikeRawAnnexB(const QByteArray &head)
{
    if (detectRawVideoCodec(head) != Codec::Unknown)
        return true;
    if (head.size() < 8)
        return false;
    // The probe may stop before the SPS; fall back to slice NAL types.
    const uchar *p = reinterpret_cast<const uchar *>(head.constData());
    for (int i = 0; i + 4 < qMin(head.size(), 4096); ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            int type = p[i + 3] & 0x1f;
            if (type == 5 || type == 7 || type == 8 || type == 1)
                return true;
        }
    }
    return false;
}

} // namespace

QString sniffFormatName(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    QByteArray head = f.read(188 * 16);
    if (looksLikeWav(head))
        return QStringLiteral("WAV");
    if (looksLikeFlac(head))
        return QStringLiteral("FLAC");
    if (looksLikeAdts(head))
        return QStringLiteral("AAC (ADTS)");
    if (looksLikeAc3(head))
        return QStringLiteral("AC-3");
    if (looksLikeDts(head))
        return QStringLiteral("DTS");
    if (looksLikeMp3(head))
        return QStringLiteral("MPEG audio");
    if (looksLikeMp4(head))
        return QStringLiteral("MPEG-4");
    if (looksLikeMkv(head))
        return QStringLiteral("Matroska");
    if (looksLikeAvi(head))
        return QStringLiteral("AVI");
    if (looksLikeFlv(head))
        return QStringLiteral("FLV");
    if (looksLikeTs(head))
        return QStringLiteral("MPEG-TS");
    if (looksLikeOgg(head))
        return QStringLiteral("Ogg");
    const Codec rawCodec = detectRawVideoCodec(head, path);
    if (rawCodec == Codec::H264)
        return QStringLiteral("raw H.264");
    if (rawCodec == Codec::HEVC)
        return QStringLiteral("raw HEVC");
    if (looksLikeRawAnnexB(head))
        return QStringLiteral("raw H.264");
    return QString();
}

MediaSource *createMediaSource(const QString &path, QString *error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = f.errorString();
        return nullptr;
    }
    QByteArray head = f.read(188 * 16);
    f.close();

    const QString suffix = lowerSuffix(path);
    MediaSource *source = nullptr;
    // Content signatures win over the extension: a .aac file may actually be
    // an MP4 container, and a mislabelled .mp4 may hold ADTS audio.
    if (looksLikeWav(head)) {
        source = new WavDemuxer();
    } else if (looksLikeFlac(head)) {
        source = new FlacDemuxer();
    } else if (looksLikeAdts(head)) {
        source = new ElementaryAudioDemuxer(ElementaryAudioDemuxer::Adts);
    } else if (looksLikeAc3(head)) {
        source = new ElementaryAudioDemuxer(ElementaryAudioDemuxer::Ac3);
    } else if (looksLikeDts(head)) {
        source = new ElementaryAudioDemuxer(ElementaryAudioDemuxer::Dts);
    } else if (looksLikeOgg(head)) {
        source = new OggDemuxer();
    } else if (looksLikeMp3(head)) {
        source = new Mp3Demuxer();
    } else if (looksLikeMp4(head)) {
        source = new Mp4Demuxer();
    } else if (looksLikeMkv(head)) {
        source = new MkvDemuxer();
    } else if (looksLikeAvi(head)) {
        source = new AviDemuxer();
    } else if (looksLikeFlv(head)) {
        source = new FlvDemuxer();
    } else if (looksLikeTs(head)) {
        source = new TsDemuxer();
    } else if (looksLikeRawAnnexB(head)) {
        source = new RawVideoDemuxer();
    } else if (suffix == QLatin1String("wav") || suffix == QLatin1String("wave")) {
        source = new WavDemuxer();
    } else if (suffix == QLatin1String("flac")) {
        source = new FlacDemuxer();
    } else if (suffix == QLatin1String("aac") || suffix == QLatin1String("adts")) {
        source = new ElementaryAudioDemuxer(ElementaryAudioDemuxer::Adts);
    } else if (suffix == QLatin1String("ac3")) {
        source = new ElementaryAudioDemuxer(ElementaryAudioDemuxer::Ac3);
    } else if (suffix == QLatin1String("dts")) {
        source = new ElementaryAudioDemuxer(ElementaryAudioDemuxer::Dts);
    } else if (suffix == QLatin1String("ogg") || suffix == QLatin1String("oga") ||
               suffix == QLatin1String("opus")) {
        source = new OggDemuxer();
    } else if (suffix == QLatin1String("mp3") || suffix == QLatin1String("mp2") ||
               suffix == QLatin1String("mpga")) {
        source = new Mp3Demuxer();
    } else if (suffix == QLatin1String("mp4") || suffix == QLatin1String("m4v") ||
               suffix == QLatin1String("mov") || suffix == QLatin1String("m4a") ||
               suffix == QLatin1String("3gp") || suffix == QLatin1String("3g2") ||
               suffix == QLatin1String("3gpp") || suffix == QLatin1String("3gp2") ||
               suffix == QLatin1String("m4b") || suffix == QLatin1String("m4p") ||
               suffix == QLatin1String("qt")) {
        source = new Mp4Demuxer();
    } else if (suffix == QLatin1String("mkv") || suffix == QLatin1String("webm") ||
               suffix == QLatin1String("mka")) {
        source = new MkvDemuxer();
    } else if (suffix == QLatin1String("avi") || suffix == QLatin1String("divx")) {
        source = new AviDemuxer();
    } else if (suffix == QLatin1String("flv") || suffix == QLatin1String("f4v")) {
        source = new FlvDemuxer();
    } else if (suffix == QLatin1String("ts") || suffix == QLatin1String("m2ts") ||
               suffix == QLatin1String("mts") || suffix == QLatin1String("m2t")) {
        source = new TsDemuxer();
    } else if (suffix == QLatin1String("h264") || suffix == QLatin1String("264") ||
               suffix == QLatin1String("avc") || suffix == QLatin1String("h265") ||
               suffix == QLatin1String("265") || suffix == QLatin1String("hevc") ||
               suffix == QLatin1String("hev")) {
        source = new RawVideoDemuxer();
    } else {
        if (error)
            *error = QStringLiteral("unsupported container format");
        return nullptr;
    }

    QString err;
    if (!source->open(path, &err)) {
        delete source;
        if (error)
            *error = err;
        return nullptr;
    }
    return source;
}

} // namespace media
} // namespace dmr
