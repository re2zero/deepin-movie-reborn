// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mediasource.h"
#include "mp4demuxer.h"
#include "avidemuxer.h"
#include "flvdemuxer.h"
#include "mkvdemuxer.h"
#include "tsdemuxer.h"

#include <QFile>
#include <QFileInfo>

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
    // 188-byte packets with 0x47 sync bytes; also accept 192-byte M2TS.
    int sync188 = 0, sync192 = 0;
    for (int i = 0; i + 188 < head.size() && i < 188 * 8; i += 188)
        if (quint8(head.at(i)) == 0x47)
            ++sync188;
    for (int i = 0; i + 192 < head.size() && i < 192 * 8; i += 192)
        if (quint8(head.at(i + 4)) == 0x47)
            ++sync192;
    return sync188 >= 2 || sync192 >= 2;
}

bool looksLikeOgg(const QByteArray &head)
{
    return head.size() >= 4 && head.left(4) == "OggS";
}

bool looksLikeRawAnnexB(const QByteArray &head)
{
    if (head.size() < 8)
        return false;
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
    if (looksLikeMp4(head) || suffix == QLatin1String("mp4") ||
        suffix == QLatin1String("m4v") || suffix == QLatin1String("mov") ||
        suffix == QLatin1String("m4a") || suffix == QLatin1String("3gp") ||
        suffix == QLatin1String("3g2") || suffix == QLatin1String("m4b") ||
        suffix == QLatin1String("m4p") || suffix == QLatin1String("qt")) {
        source = new Mp4Demuxer();
    } else if (looksLikeMkv(head) || suffix == QLatin1String("mkv") ||
               suffix == QLatin1String("webm") || suffix == QLatin1String("mka")) {
        source = new MkvDemuxer();
    } else if (looksLikeAvi(head) || suffix == QLatin1String("avi") ||
               suffix == QLatin1String("divx")) {
        source = new AviDemuxer();
    } else if (looksLikeFlv(head) || suffix == QLatin1String("flv") ||
               suffix == QLatin1String("f4v")) {
        source = new FlvDemuxer();
    } else if (looksLikeTs(head) || suffix == QLatin1String("ts") ||
               suffix == QLatin1String("m2ts") || suffix == QLatin1String("mts") ||
               suffix == QLatin1String("m2t")) {
        source = new TsDemuxer();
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
