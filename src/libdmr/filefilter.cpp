// Copyright (C) 2020 ~ 2021, Deepin Technology Co., Ltd. <support@deepin.org>
// SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filefilter.h"
#include "ddlog.h"

#include "media/audiodecoder.h"
#include "media/mediasource.h"

#include <QSet>
#include <memory>

using namespace std;

FileFilter* FileFilter::m_pFileFilter = new FileFilter;

namespace {

const QSet<QString> s_subtitleExts = {
    "ass", "ssa", "srt", "sub", "smi", "vtt", "aqt", "jss", "gsub", "ssf",
    "usf", "idx", "webvtt"
};

// Keep these sets aligned with the in-tree demuxers and decoders: a file
// classified here may reach the playback engine, so advertising a container
// the ucodec backend cannot demux only produces late errors.
const QSet<QString> s_audioExts = {
    "mp3", "mp2", "mpga", "flac", "wav", "wave", "aac", "adts", "ac3",
    "dts", "opus", "ogg", "oga", "m4a", "m4b", "m4p", "mka"
};

const QSet<QString> s_videoExts = {
    "mp4", "m4v", "mov", "qt", "3gp", "3g2", "3gpp", "3gp2", "mkv",
    "webm", "avi", "divx", "flv", "f4v", "ts", "m2ts", "mts", "m2t",
    "h264", "264", "avc", "h265", "265", "hevc", "hev"
};

} // namespace

FileFilter::FileFilter()
{
    qCDebug(dmrLib) << "Initializing FileFilter";
    m_stopRunningThread = false;
}

FileFilter::~FileFilter()
{
    qCDebug(dmrLib) << "Destroying FileFilter";
}

FileFilter *FileFilter::instance()
{
    if (nullptr == m_pFileFilter) {
        m_pFileFilter = new FileFilter();
    }
    return m_pFileFilter;
}

FileFilter::MediaType FileFilter::probeMediaType(const QUrl &url)
{
    if (!url.isLocalFile())
        return MediaType::Other;

    const QString path = url.toLocalFile();
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile())
        return MediaType::Other;

    const QString mime = m_mimeDB.mimeTypeForUrl(url).name();
    if (mime.contains(QLatin1String("mpegurl")) || mime.contains(QLatin1String("x-7z")) ||
            mime.startsWith(QLatin1String("image/")))
        return MediaType::Other;

    const QString suffix = fi.suffix().toLower();
    if (s_subtitleExts.contains(suffix))
        return MediaType::Subtitle;

    // Fast path for elementary audio formats that are not container formats.
    if (s_audioExts.contains(suffix) && suffix != QLatin1String("ogg") &&
            suffix != QLatin1String("oga"))
        return MediaType::Audio;

    QString error;
    std::unique_ptr<dmr::media::MediaSource> source(dmr::media::createMediaSource(path, &error));
    if (source) {
        bool hasVideo = false;
        bool hasAudio = false;
        bool hasSubtitle = false;
        for (const dmr::media::StreamInfo &stream : source->streams()) {
            if (stream.type == dmr::media::StreamInfo::Video)
                hasVideo = true;
            else if (stream.type == dmr::media::StreamInfo::Audio)
                hasAudio = true;
            else if (stream.type == dmr::media::StreamInfo::Subtitle)
                hasSubtitle = true;
        }
        if (hasVideo)
            return MediaType::Video;
        if (hasAudio)
            return MediaType::Audio;
        if (hasSubtitle)
            return MediaType::Subtitle;
        return MediaType::Other;
    }

    // Containers we cannot demux: still classify by extension/MIME so the UI
    // can show a meaningful error instead of silently ignoring the file.
    if (s_videoExts.contains(suffix) || mime.startsWith(QLatin1String("video/")))
        return MediaType::Video;
    if (s_audioExts.contains(suffix) || mime.startsWith(QLatin1String("audio/")))
        return MediaType::Audio;
    if (mime.startsWith(QLatin1String("text/")) || mime.startsWith(QLatin1String("application/")))
        return MediaType::Other;
    return MediaType::Other;
}

bool FileFilter::isMediaFile(QUrl url)
{
    qCDebug(dmrLib) << "Checking if file is media:" << url.toString();

    if (!url.isLocalFile()) {
        // Network playback is not implemented by the ucodec backend; keep the
        // old behaviour of accepting the URL here so the UI reports the error.
        qCInfo(dmrLib) << "Non-local URL, accepted by filter";
        return true;
    }

    const MediaType type = probeMediaType(url);
    return type == MediaType::Audio || type == MediaType::Video;
}

QList<QUrl> FileFilter::filterDir(QDir dir)
{
    qCDebug(dmrLib) << "Filtering directory:" << dir.absolutePath();
    QList<QUrl> lstUrl;
    QDir di(dir);

    di.setFilter(QDir::AllEntries | QDir::NoDotAndDotDot);
    for (const QFileInfo &fileInfo : di.entryInfoList()) {
        if (fileInfo.isFile()) {
            lstUrl.append(fileTransfer(fileInfo.filePath()));
        } else if (fileInfo.isDir()) {
            if (m_stopRunningThread)
                return QList<QUrl>();
            lstUrl << filterDir(fileInfo.absoluteFilePath());
        }
    }
    qCDebug(dmrLib) << "Found" << lstUrl.size() << "files in directory";
    return lstUrl;
}

// file:// URLs must not be parsed with QUrl(str): '#' would be treated as a fragment
// delimiter, silently truncating paths that contain '#' in the filename (legal on Linux).
// Strip the scheme prefix and percent-decode instead, so QUrl::fromLocalFile() always
// receives a plain filesystem path and encodes it correctly.
static const QString s_fileSchemePrefix = QStringLiteral("file://");

QUrl FileFilter::fileTransfer(QString strFile)
{
    qCDebug(dmrLib) << "Entering FileFilter::fileTransfer() with strFile:" << strFile;
    QUrl realUrl;

    if (strFile.startsWith(s_fileSchemePrefix)) {
        strFile = QUrl::fromPercentEncoding(strFile.mid(s_fileSchemePrefix.size()).toUtf8());
        qCDebug(dmrLib) << "Extracted path from file URL:" << strFile;
    }
    // Without "file://" prefix, strFile is already a filesystem path; do not URL-decode it.

    QFileInfo fileInfo(strFile);
    if (fileInfo.isFile() || fileInfo.isDir()) {
        // canonicalFilePath() resolves all symlinks in one step and returns empty string
        // for broken or circular symlinks, avoiding an infinite loop.
        const QString canonical = fileInfo.canonicalFilePath();
        realUrl = QUrl::fromLocalFile(canonical.isEmpty() ? strFile : canonical);
        qCDebug(dmrLib) << "realUrl set from local file:" << realUrl.toString();
    } else {
        // Non-existent local path or a non-file:// network URL (http://, rtmp://, etc.)
        realUrl = QUrl(strFile);
        qCDebug(dmrLib) << "realUrl set from raw string:" << realUrl.toString();
    }

    qCDebug(dmrLib) << "Exiting FileFilter::fileTransfer() with realUrl:" << realUrl.toString();
    return realUrl;
}

bool FileFilter::isAudio(QUrl url)
{
    qCDebug(dmrLib) << "Entering FileFilter::isAudio() with URL:" << url.toString();

    if (m_mapCheckAudio.contains(url))
        return m_mapCheckAudio.value(url);

    // Do not clear the whole cache here: this method is called from multiple
    // threads while a playlist is being built.
    const bool isAudio = probeMediaType(url) == MediaType::Audio;
    m_mapCheckAudio[url] = isAudio;
    qCDebug(dmrLib) << "Exiting FileFilter::isAudio() with result:" << isAudio;
    return isAudio;
}

bool FileFilter::isSubtitle(QUrl url)
{
    qCDebug(dmrLib) << "Entering FileFilter::isSubtitle() with URL:" << url.toString();
    const bool result = probeMediaType(url) == MediaType::Subtitle;
    qCDebug(dmrLib) << "Exiting FileFilter::isSubtitle() with result:" << result;
    return result;
}

bool FileFilter::isVideo(QUrl url)
{
    qCDebug(dmrLib) << "Entering FileFilter::isVideo() with URL:" << url.toString();
    const bool result = probeMediaType(url) == MediaType::Video;
    qCDebug(dmrLib) << "Exiting FileFilter::isVideo() with result:" << result;
    return result;
}

FileFilter::MediaType FileFilter::typeJudgeByFFmpeg(const QUrl &url)
{
    return probeMediaType(url);
}

FileFilter::MediaType FileFilter::typeJudgeByGst(const QUrl &url)
{
    return probeMediaType(url);
}

bool FileFilter::isFormatSupported(const QUrl &url)
{
    if (!url.isLocalFile())
        return false;
    const QFileInfo fi(url.toLocalFile());
    if (!fi.exists() || !fi.isFile())
        return false;

    const QString suffix = fi.suffix().toLower();
    if (s_subtitleExts.contains(suffix))
        return false;

    QString error;
    std::unique_ptr<dmr::media::MediaSource> source(dmr::media::createMediaSource(fi.absoluteFilePath(), &error));
    if (source) {
        bool hasVideo = false;
        bool supportedVideo = false;
        bool supportedAudio = false;
        for (const dmr::media::StreamInfo &stream : source->streams()) {
            if (stream.type == dmr::media::StreamInfo::Video) {
                hasVideo = true;
                if (dmr::media::isVideoCodec(stream.video.codec))
                    supportedVideo = true;
            } else if (stream.type == dmr::media::StreamInfo::Audio) {
                if (dmr::media::AudioDecoder::isSupported(stream.audio.codec))
                    supportedAudio = true;
            }
        }
        return hasVideo ? supportedVideo : supportedAudio;
    }

    // Elementary audio streams are decoded without a container demuxer.
    static const QSet<QString> elementaryAudio = {
        "mp3", "flac", "wav", "aac", "ac3", "eac3", "dts", "opus", "ogg", "oga"
    };
    return elementaryAudio.contains(suffix);
}

void FileFilter::stopThread()
{
    qCDebug(dmrLib) << "Entering FileFilter::stopThread()";
    m_stopRunningThread = true;
}
