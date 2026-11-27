// Copyright (C) 2020 ~ 2021, Deepin Technology Co., Ltd. <support@deepin.org>
// SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "playlist_model.h"
#include "ddlog.h"
#include "player_engine.h"
#include "utils.h"
#ifndef _LIBDMR_
#include "dmr_settings.h"
#endif
#include "dvd_utils.h"
#include "compositing_manager.h"
#include "sysutils.h"

#include "media/mediasource.h"
#include "media/mediathumbnail.h"

#include <QSvgRenderer>

#include <algorithm>
#include <memory>
#include <random>

DGUI_USE_NAMESPACE

namespace dmr {

namespace {

// Fills MovieInfo from the in-tree demuxer metadata. Kept free of FFmpeg
// types so both PlaylistModel and MovieInfo::parseFromFile share it.
bool fillMovieInfoFromFile(const QFileInfo &fi, MovieInfo *mi)
{
    if (!mi)
        return false;
    mi->valid = false;
    if (!fi.exists())
        return false;

    QString error;
    std::unique_ptr<media::MediaSource> source(media::createMediaSource(fi.absoluteFilePath(), &error));
    if (!source) {
        qCWarning(dmrLib) << "Cannot probe" << fi.absoluteFilePath() << ":" << error;
        return false;
    }

    bool hasVideo = false;
    bool hasAudio = false;
    for (const media::StreamInfo &stream : source->streams()) {
        if (stream.type == media::StreamInfo::Video && !hasVideo) {
            hasVideo = true;
            int width = stream.video.width;
            int height = stream.video.height;
            const int rotation = ((stream.video.rotation % 360) + 360) % 360;
            mi->raw_rotate = rotation;
            if (rotation == 90 || rotation == 270)
                std::swap(width, height);
            mi->width = width;
            mi->height = height;
            mi->vCodecID = static_cast<int>(stream.video.codec);
            mi->vCodeRate = stream.video.bitrate;
            mi->fps = stream.video.fps > 0.0 ? int(stream.video.fps + 0.5) : 0;
            mi->proportion = (height > 0) ? float(width) / float(height) : 0.0f;
        } else if (stream.type == media::StreamInfo::Audio && !hasAudio) {
            hasAudio = true;
            mi->aCodeID = static_cast<int>(stream.audio.codec);
            mi->aCodeRate = stream.audio.bitrate;
            mi->aDigit = stream.audio.bitsPerSample;
            mi->channels = stream.audio.channels;
            mi->sampling = stream.audio.sampleRate;
        }
    }

    if (!hasVideo && !hasAudio)
        return false;

    const qint64 durationUs = source->durationUs();
    mi->duration = durationUs > 0 ? durationUs / 1000000 : 0;
    mi->resolution = QStringLiteral("%1x%2").arg(mi->width).arg(mi->height);
    mi->title = fi.fileName();
    mi->filePath = fi.canonicalFilePath();
    mi->fileSize = fi.size();
    mi->fileType = fi.suffix();
#ifdef _MOVIE_USE_
    mi->strFmtName = source->formatName();
#endif

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    mi->creation = fi.created().toString();
#else
    mi->creation = fi.birthTime().toString();
#endif
    const QMap<QString, QString> metadata = source->metadata();
    for (auto it = metadata.constBegin(); it != metadata.constEnd(); ++it) {
        if (it.key().compare(QLatin1String("creation_time"), Qt::CaseInsensitive) == 0 ||
                it.key().compare(QLatin1String("creationdate"), Qt::CaseInsensitive) == 0) {
            const QDateTime dt = QDateTime::fromString(it.value(), Qt::ISODate);
            if (dt.isValid())
                mi->creation = dt.toString();
            break;
        }
    }

    mi->valid = true;
    return true;
}

} // namespace
QDataStream &operator<< (QDataStream &st, const MovieInfo &mi)
{
    st << mi.valid;
    st << mi.title;
    st << mi.fileType;
    st << mi.resolution;
    st << mi.filePath;
    st << mi.creation;
    st << mi.raw_rotate;
    st << mi.fileSize;
    st << mi.duration;
    st << mi.width;
    st << mi.height;
    st << mi.vCodecID;
    st << mi.vCodeRate;
    st << mi.fps;
    st << mi.proportion;
    st << mi.aCodeID;
    st << mi.aCodeRate;
    st << mi.aDigit;
    st << mi.channels;
    st << mi.sampling;
#ifdef _MOVIE_USE_
    st << mi.strFmtName;
#endif
    return st;
}

QDataStream &operator>> (QDataStream &st, MovieInfo &mi)
{
    st >> mi.valid;
    st >> mi.title;
    st >> mi.fileType;
    st >> mi.resolution;
    st >> mi.filePath;
    st >> mi.creation;
    st >> mi.raw_rotate;
    st >> mi.fileSize;
    st >> mi.duration;
    st >> mi.width;
    st >> mi.height;
    st >> mi.vCodecID;
    st >> mi.vCodeRate;
    st >> mi.fps;
    st >> mi.proportion;
    st >> mi.aCodeID;
    st >> mi.aCodeRate;
    st >> mi.aDigit;
    st >> mi.channels;
    st >> mi.sampling;
#ifdef _MOVIE_USE_
    st >> mi.strFmtName;
#endif
    return st;
}

static class PersistentManager *_persistentManager = nullptr;

static const qint32 CACHE_MAGIC = 0x444D5243;  // "DMRC" (Deepin Movie Replay Cache)
static const qint32 CACHE_VERSION = 2;  // v2: lastModified

static QString hashUrl(const QUrl &url)
{
    qCDebug(dmrLib) << "Entering hashUrl() with URL:" << url.toString();
    QString ret = QString(QCryptographicHash::hash(url.toEncoded(), QCryptographicHash::Sha256).toHex());
    qCDebug(dmrLib) << "Exiting hashUrl() with hashed URL:" << ret;
    return ret;
}

//TODO: clean cache periodically
class PersistentManager: public QObject
{
    Q_OBJECT
public:
    static PersistentManager &get()
    {
        if (!_persistentManager) {
            qCDebug(dmrLib) << "_persistentManager is null, creating new instance.";
            _persistentManager = new PersistentManager;
        }
        return *_persistentManager;
    }

    struct CacheInfo {
        struct MovieInfo mi;
        QPixmap thumb;
        QPixmap thumb_dark;
        qint64 lastModified {0};
        bool mi_valid {false};
        bool thumb_valid {false};
//        char m_padding [6];//占位符
        CacheInfo() {
            qCDebug(dmrLib) << "Entering PersistentManager::CacheInfo::CacheInfo() constructor.";
            thumb = QPixmap();
            thumb_dark = QPixmap();
            lastModified = 0;
            mi_valid = false;
            thumb_valid = false;
            qCDebug(dmrLib) << "Exiting PersistentManager::CacheInfo::CacheInfo() constructor.";
        }
    };

    CacheInfo loadFromCache(const QUrl &url)
    {
        qCDebug(dmrLib) << "Entering PersistentManager::loadFromCache() with URL:" << url.toString();

        // Get current file modification time for cache validation
        qint64 currentLastModified = 0;
        if (url.isLocalFile()) {
            QFileInfo fi(url.toLocalFile());
            if (fi.exists()) {
                currentLastModified = fi.lastModified().toMSecsSinceEpoch();
            }
        }

        auto h = hashUrl(url);
        CacheInfo ci;

        {
            auto filename = QString("%1/%2").arg(_cacheInfoPath).arg(h);
            QFile f(filename);
            if (!f.exists()) {
                qCDebug(dmrLib) << "Cache info file does not exist:" << filename << ", returning empty CacheInfo.";
                return ci;
            }

            if (f.open(QIODevice::ReadOnly)) {
                qCDebug(dmrLib) << "Cache info file opened for reading:" << filename;
                QDataStream ds(&f);

                qint32 magic = 0;
                qint32 cacheVersion = 0;
                ds >> magic;
                ds >> cacheVersion;

                if (magic != CACHE_MAGIC || cacheVersion < CACHE_VERSION) {
                    qCInfo(dmrLib) << "Old cache format detected (magic:" << Qt::hex << magic << ", version:" << Qt::dec << cacheVersion
                            << "), invalidating cache for:" << url.fileName();
                    f.close();
                    f.remove();
                    return ci;
                }

                ds >> ci.mi;
                ds >> ci.lastModified;
                ci.mi_valid = ci.mi.valid;

                if (ci.mi_valid && currentLastModified > 0 && ci.lastModified != currentLastModified) {
                    qCInfo(dmrLib) << "File modified, cache invalid for:" << url.fileName()
                            << "(cached:" << ci.lastModified << ", current:" << currentLastModified << ")";
                    ci.mi_valid = false;
                    ci.thumb_valid = false;
                    return ci;
                }
            } else {
                qCWarning(dmrLib) << f.errorString();
            }
            f.close();
            qCDebug(dmrLib) << "Cache info file closed.";
        }

        if (ci.mi_valid) {
            qCDebug(dmrLib) << "MovieInfo is valid, checking pixmap cache.";
            auto filename = QString("%1/%2").arg(_pixmapCachePath).arg(h);
            QFile f(filename);
            if (!f.exists()) {
                qCDebug(dmrLib) << "Pixmap cache file does not exist:" << filename << ", returning CacheInfo.";
                return ci;
            }

            if (f.open(QIODevice::ReadOnly)) {
                qCDebug(dmrLib) << "Pixmap cache file opened for reading:" << filename;
                QDataStream ds(&f);
                ds >> ci.thumb;
                ds >> ci.thumb_dark;
                ci.thumb.setDevicePixelRatio(qApp->devicePixelRatio());
                ci.thumb_dark.setDevicePixelRatio(qApp->devicePixelRatio());
                if (DGuiApplicationHelper::DarkType == DGuiApplicationHelper::instance()->themeType()) {
                    qCDebug(dmrLib) << "Dark theme detected, setting thumb_valid based on thumb_dark.";
                    ci.thumb_valid = !ci.thumb_dark.isNull();
                } else {
                    qCDebug(dmrLib) << "Light theme detected, setting thumb_valid based on thumb.";
                    ci.thumb_valid = !ci.thumb.isNull();
                }
            } else {
                qCWarning(dmrLib) << f.errorString();
            }
            f.close();
            qCDebug(dmrLib) << "Pixmap cache file closed.";
        }

        qCDebug(dmrLib) << "Exiting PersistentManager::loadFromCache() with CacheInfo. mi_valid:" << ci.mi_valid << ", thumb_valid:" << ci.thumb_valid;
        return ci;
    }

    void save(const PlayItemInfo &pif)
    {
        qCDebug(dmrLib) << "Entering PersistentManager::save() with PlayItemInfo.";

        // Get file modification time for cache, used to validate cache later
        qint64 lastModified = 0;
        if (pif.url.isLocalFile() && pif.info.exists()) {
            lastModified = pif.info.lastModified().toMSecsSinceEpoch();
        }

        auto h = hashUrl(pif.url);

        bool mi_saved = false;

        {
            auto filename = QString("%1/%2").arg(_cacheInfoPath).arg(h);
            QFile f(filename);
            if (f.open(QIODevice::WriteOnly)) {
                QDataStream ds(&f);
                ds << CACHE_MAGIC;
                ds << CACHE_VERSION;
                ds << pif.mi;
                ds << lastModified;
                mi_saved = true;
                qCInfo(dmrLib) << "cache" << pif.url << "->" << h;
            } else {
                qCWarning(dmrLib) << f.errorString();
            }
            f.close();
        }

        if (mi_saved) {
            qCDebug(dmrLib) << "MovieInfo saved successfully.";
            auto filename = QString("%1/%2").arg(_pixmapCachePath).arg(h);
            QFile f(filename);
            if (f.open(QIODevice::WriteOnly)) {
                QDataStream ds(&f);
                ds << pif.thumbnail;
                ds << pif.thumbnail_dark;
            } else {
                qCWarning(dmrLib) << f.errorString();
            }
            f.close();
        }
        qCDebug(dmrLib) << "Exiting PersistentManager::save() with PlayItemInfo.";
    }

private:
    PersistentManager()
    {
        qCDebug(dmrLib) << "Entering PersistentManager constructor.";
        auto tmpl = QString("%1/%2/%3/%4")
                    .arg(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation))
                    .arg(qApp->organizationName())
                    .arg(qApp->applicationName());
        {
            _cacheInfoPath = tmpl.arg("cacheinfo");
            QDir d;
            d.mkpath(_cacheInfoPath);
        }
        {
            _pixmapCachePath = tmpl.arg("thumbs");
            QDir d;
            d.mkpath(_pixmapCachePath);
        }
        qCDebug(dmrLib) << "Exiting PersistentManager constructor.";
    }

    QString _pixmapCachePath;
    QString _cacheInfoPath;

};

struct MovieInfo PlaylistModel::parseFromFile(const QFileInfo &fi, bool *ok)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::parseFromFile() with file:" << fi.filePath();
    MovieInfo mi;
    const bool valid = fillMovieInfoFromFile(fi, &mi);
    if (ok)
        *ok = valid;
    if (!valid) {
        qCWarning(dmrLib) << "Could not parse media info for" << fi.filePath();
        return MovieInfo();
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::parseFromFile() with valid:" << mi.valid;
    return mi;
}

MovieInfo PlaylistModel::parseFromFileByQt(const QFileInfo &fi, bool *ok)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::parseFromFileByQt() with file:" << fi.filePath();
    MovieInfo mi;
    const bool valid = fillMovieInfoFromFile(fi, &mi);
    if (ok)
        *ok = valid;
    qCDebug(dmrLib) << "Exiting PlaylistModel::parseFromFileByQt().";
    return valid ? mi : MovieInfo();
}

bool PlayItemInfo::refresh()
{
    if (url.isLocalFile()) {
        //FIXME: it seems that info.exists always gets refreshed
        auto o = this->info.exists();
        auto sz = this->info.size();

        this->info.refresh();
        this->valid = this->info.exists();

        return (o != this->info.exists()) || sz != this->info.size();
    }
    return false;
}

void PlaylistModel::slotStateChanged()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::slotStateChanged().";
    PlayerEngine *e = dynamic_cast<PlayerEngine *>(sender());
    if (!e) {
        qCDebug(dmrLib) << "Sender is not a PlayerEngine instance, returning.";
        return;
    }
    qCInfo(dmrLib) << "model" << "_userRequestingItem" << _userRequestingItem << "state" << e->state();
    switch (e->state()) {
    case PlayerEngine::Playing: {
        qCDebug(dmrLib) << "Player state changed to Playing.";
        auto &pif = currentInfo();
        if (!pif.url.isLocalFile() && !pif.loaded) {
            qCDebug(dmrLib) << "Not a local file or not loaded, updating MovieInfo.";
            pif.mi.width = e->videoSize().width();
            pif.mi.height = e->videoSize().height();
            pif.mi.duration = e->duration();
            pif.loaded = true;
            emit itemInfoUpdated(_current);
        }
        _userRequestingItem = false;
        break;
    }
    case PlayerEngine::Paused:
        qCDebug(dmrLib) << "Player state changed to Paused.";
        break;

    case PlayerEngine::Idle:
        qCDebug(dmrLib) << "Player state changed to Idle.";
        if (!_userRequestingItem) {
            qCDebug(dmrLib) << "Not a user requesting item, stopping and playing next.";
            stop();
            //WINID方式渲染结束时，保证gpu渲染资源的正常释放与切换，延时5ms执行下部视频的播放
            if(!CompositingManager::get().composited()) {
                qCDebug(dmrLib) << "Compositing manager not composited, delaying playNext.";
                QTimer::singleShot(5, [=]() {
                    playNext(false);
                });
            } else {
                qCDebug(dmrLib) << "Compositing manager composited, playing next immediately.";
                playNext(false);
            }
        }
        break;
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::slotStateChanged().";
}

PlaylistModel::PlaylistModel(PlayerEngine *e)
    : _engine(e)
{
    qCDebug(dmrLib) << "Initializing PlaylistModel";
    m_pdataMutex = new QMutex();
    m_ploadThread = nullptr;
    m_brunning = false;

    _playlistFile = QString("%1/%2/%3/playlist")
                    .arg(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation))
                    .arg(qApp->organizationName())
                    .arg(qApp->applicationName());

    connect(e, &PlayerEngine::stateChanged, this, &PlaylistModel::slotStateChanged);

    stop();

#ifdef _LIBDMR_
    qCDebug(dmrLib) << "Initializing thumbnail and FFmpeg in LIBDMR mode";
    initThumb();
    initFFmpeg();
#endif
#ifndef _LIBDMR_
    qCDebug(dmrLib) << "Running in non-LIBDMR mode";
    if (Settings::get().isSet(Settings::ResumeFromLast)) {
        int restore_pos = Settings::get().internalOption("playlist_pos").toInt();
        _last = restore_pos;
        qCInfo(dmrLib) << "Restoring last position:" << restore_pos;
    }
#endif
    qCDebug(dmrLib) << "PlaylistModel initialization completed";
}


void PlaylistModel::initThumb()
{
    // Thumbnails are decoded on demand with libucodec; nothing to initialise.
    m_bInitThumb = true;
}

void PlaylistModel::initFFmpeg()
{
    // Kept as a no-op for source compatibility: media parsing no longer uses
    // libavformat, the in-tree demuxers replace it.
    m_initFFmpeg = true;
}

qint64 PlaylistModel::getUrlFileTotalSize(QUrl url, int tryTimes) const
{
    qCDebug(dmrLib) << "Entering PlaylistModel::getUrlFileTotalSize()";
    qint64 size = -1;

    if (tryTimes <= 0) {
        qCDebug(dmrLib) << "tryTimes <= 0, set to 1";
        tryTimes = 1;
    }

    do {
        QNetworkAccessManager manager;
        // 事件循环，等待请求文件头信息结束;
        QEventLoop loop;
        // 超时，结束事件循环;
        QTimer timer;

        //发出请求，获取文件地址的头部信息;
        QNetworkReply *reply = manager.head(QNetworkRequest(QUrl(url)));//QNetworkRequest(url)
        if (!reply)
            continue;

        QObject::connect(reply, SIGNAL(finished()), &loop, SLOT(quit()));
        QObject::connect(&timer, SIGNAL(timeout()), &loop, SLOT(quit()));

        timer.start(5000);
        loop.exec();

        if (reply->error() != QNetworkReply::NoError) {
            qCInfo(dmrLib) << reply->errorString();
            continue;
        }
        QVariant var = reply->header(QNetworkRequest::ContentLengthHeader);
        size = var.toLongLong();
        reply->deleteLater();
        break;
    } while (tryTimes--);

    qCDebug(dmrLib) << "Exiting PlaylistModel::getUrlFileTotalSize(), size:" << size;
    return size;
}

void PlaylistModel::clearPlaylist()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::clearPlaylist()";

    QSettings cfg(_playlistFile, QSettings::NativeFormat);
    cfg.beginGroup("playlist");
    cfg.remove("");
    cfg.endGroup();
}

void PlaylistModel::savePlaylist()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::savePlaylist()";

    QSettings cfg(_playlistFile, QSettings::NativeFormat);
    cfg.beginGroup("playlist");
    cfg.remove("");
    qCDebug(dmrLib) << "Cleared existing playlist entries";

    for (int i = 0; i < count(); ++i) {
        const auto &pif = _infos[i];
        cfg.setValue(QString::number(i), pif.url);
        qCInfo(dmrLib) << "save " << pif.url;
    }
    cfg.endGroup();
    cfg.sync();
    qCDebug(dmrLib) << "Exiting PlaylistModel::savePlaylist()";
}

void PlaylistModel::loadPlaylist()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::loadPlaylist()";

    if (!m_initFFmpeg) {
        qCDebug(dmrLib) << "FFmpeg not initialized, initializing now";
        initFFmpeg();
    }
    if (!m_bInitThumb) {
        qCDebug(dmrLib) << "Thumbnail generator not initialized, initializing now";
        initThumb();
    }
    QList<QUrl> urls;

    QSettings cfg(_playlistFile, QSettings::NativeFormat);
    cfg.beginGroup("playlist");
    auto keys = cfg.childKeys();
    qCDebug(dmrLib) << "Found" << keys.size() << "items in saved playlist";

    for (int i = 0; i < keys.size(); ++i) {
        auto url = cfg.value(QString::number(i)).toUrl();
        if (indexOf(url) >= 0) continue;
        urls.append(url);
        qCDebug(dmrLib) << "Added URL from saved playlist:" << url.toString();
    }
    cfg.endGroup();
    delayedAppendAsync(urls);
    qCDebug(dmrLib) << "Exiting PlaylistModel::loadPlaylist()";
}

bool PlaylistModel::hasPendingAppends()
{
    return _pendingJob.size() > 0 || !_pendingAppendReq.isEmpty() || !m_tempList.isEmpty()
           || (m_getThumbnail && m_getThumbnail->isRunning());
}

bool PlaylistModel::getThumbnailRunning()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::getThumbnailRunning()";
    if (m_getThumbnail) {
        if (m_getThumbnail->isRunning()) {
            qCDebug(dmrLib) << "m_getThumbnail is running";
            return true;
        } else {
            qCDebug(dmrLib) << "m_getThumbnail is not running";
            return false;
        }
    } else {
        qCDebug(dmrLib) << "m_getThumbnail is null";
        return false;
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::getThumbnailRunning()";
}

MovieInfo PlaylistModel::getMovieInfo(const QUrl &url, bool *is)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::getMovieInfo()";
    if (url.isLocalFile()) {
        qCDebug(dmrLib) << "url is local file";
        QFileInfo fi(url.toLocalFile());
        if (fi.exists()) {
            qCDebug(dmrLib) << "fi exists";
            return parseFromFile(fi, is);
        } else {
            qCDebug(dmrLib) << "fi not exists";
            *is = false;
            return MovieInfo();
        }
    } else {
        qCDebug(dmrLib) << "url is not local file";
        *is = false;
        return MovieInfo();
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::getMovieInfo()";
}

QImage PlaylistModel::getMovieCover(const QUrl &url)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::getMovieCover()";
    if (!url.isLocalFile())
        return QImage();
    const QString file = QFileInfo(url.toLocalFile()).absoluteFilePath();
    QImage img = media::generateThumbnail(file, 1000000LL);
    qCDebug(dmrLib) << "Exiting PlaylistModel::getMovieCover()";
    return img;
}


PlaylistModel::PlayMode PlaylistModel::playMode() const
{
    qCDebug(dmrLib) << "Entering PlaylistModel::playMode()";
    return _playMode;
}

void PlaylistModel::setPlayMode(PlaylistModel::PlayMode pm)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::setPlayMode()";
    if (_playMode != pm) {
        _playMode = pm;
        reshuffle();
        emit playModeChanged(pm);
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::setPlayMode()";
}

void PlaylistModel::reshuffle()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::reshuffle()";
    if (_playMode != PlayMode::ShufflePlay || _infos.size() == 0) {
        qCDebug(dmrLib) << "playMode is not ShufflePlay or infos.size() is 0, return";
        return;
    }

    _shufflePlayed = 0;
    _playOrder.clear();
    for (int i = 0, sz = _infos.size(); i < sz; ++i) {
        _playOrder.append(i);
    }

    std::random_device rd;
    std::mt19937 g(rd());

    std::shuffle(_playOrder.begin(), _playOrder.end(), g);
    qCDebug(dmrLib) << "Exiting PlaylistModel::reshuffle()";
}

void PlaylistModel::clear()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::clear()";

    _infos.clear();
    qCDebug(dmrLib) << "Cleared playlist items";

    _engine->stop();
    qCDebug(dmrLib) << "Stopped playback engine";

    _engine->waitLastEnd();
    qCDebug(dmrLib) << "Waited for engine to finish";

    _current = -1;
    _last = -1;
    qCDebug(dmrLib) << "Reset current and last positions";

    savePlaylist();
    qCDebug(dmrLib) << "Saved empty playlist to disk";

    emit emptied();
    emit currentChanged();
    emit countChanged();

    qCDebug(dmrLib) << "Exiting PlaylistModel::clear()";
}

void PlaylistModel::remove(int pos)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::remove() - position:" << pos;
    
    if (pos < 0 || pos >= count()) {
        qCWarning(dmrLib) << "Invalid position to remove:" << pos << "playlist size:" << count();
        return;
    }

    _userRequestingItem = true;
    qCDebug(dmrLib) << "Set userRequestingItem flag to prevent auto-advance";

    m_loadFile.removeOne(_infos[pos].url);
    _infos.removeAt(pos);
    reshuffle();
    qCDebug(dmrLib) << "Reshuffled playlist after removal";

    _last = _current;
    if (_engine->state() != PlayerEngine::Idle) {
        qCDebug(dmrLib) << "Engine is active, adjusting current position";
        if (_current == pos) {
            qCDebug(dmrLib) << "Removed currently playing item, resetting position";
            _current = -1;
            _last = _current;
            _engine->waitLastEnd();

        } else if (pos < _current) {
            qCDebug(dmrLib) << "Removed item before current, adjusting current from" << _current << "to" << (_current-1);
            _current--;
            _last = _current;
        }
    } else {
        qCDebug(dmrLib) << "Engine is idle";
        if (_current == pos) {
            qCDebug(dmrLib) << "Removed current item, resetting position";
            _current = -1;
            _last = _current;
            _engine->waitLastEnd();
        }
    }

    if (_last >= count()) {
        qCDebug(dmrLib) << "Last position" << _last << "is now out of bounds, resetting";
        _last = -1;
    }

    emit itemRemoved(pos);
    if (_last != _current) {
        qCDebug(dmrLib) << "Current position changed, emitting signal";
        emit currentChanged();
    }
    emit countChanged();


    qCInfo(dmrLib) << _last << _current;
    _userRequestingItem = false;
    savePlaylist();

    qCDebug(dmrLib) << "Exiting PlaylistModel::remove()";
}

void PlaylistModel::stop()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::stop()";
    _current = -1;
    emit currentChanged();
    qCDebug(dmrLib) << "Exiting PlaylistModel::stop()";
}

void PlaylistModel::tryPlayCurrent(bool next)
{
    qCInfo(dmrLib) << "Attempting to play current item";
    auto &pif = _infos[_current];
    if (pif.refresh()) {
        qCInfo(dmrLib) << "File changed:" << pif.url.fileName();
    }
    emit itemInfoUpdated(_current);
    if (pif.valid) {
        qCDebug(dmrLib) << "Playing valid item:" << pif.url.fileName();
        _engine->requestPlay(_current);
        emit currentChanged();
    } else {
        qCWarning(dmrLib) << "Current item is invalid:" << pif.url.fileName();
        _current = -1;
        bool canPlay = false;
        //循环播放时，无效文件播放闪退
        if (_playMode == PlayMode::SingleLoop) {
            qCDebug(dmrLib) << "SingleLoop mode - adjusting last position for invalid file";
            if ((_last < count() - 1) && next) {
                _last++;
                qCDebug(dmrLib) << "Moving to next item, new last:" << _last;
            } else if ((_last > 0) && !next) {
                _last--;
                qCDebug(dmrLib) << "Moving to previous item, new last:" << _last;
            } else if (next) {
                _last = 0;
                qCDebug(dmrLib) << "Wrapping to first item";
            } else if (!next) {
                _last = count() - 1;
                qCDebug(dmrLib) << "Wrapping to last item";
            }
        }

        qCDebug(dmrLib) << "Checking if any valid items exist in playlist";
        bool result = std::any_of(_infos.begin(), _infos.end(), [](const PlayItemInfo & info) {
            return info.valid;
        });
        if (result) {
            canPlay = true;
            qCDebug(dmrLib) << "Found at least one valid item in playlist";
        } else {
            qCDebug(dmrLib) << "No valid items found in playlist";
        }

        if (canPlay) {
            qCDebug(dmrLib) << "Found valid item to play";
            emit currentChanged();
            if (next) playNext(false);
            else playPrev(false);
        } else {
            qCWarning(dmrLib) << "No valid items found to play";
        }
    }

    qCDebug(dmrLib) << "Exiting PlaylistModel::tryPlayCurrent()";
}

void PlaylistModel::clearLoad()
{
    m_loadFile.clear();
}

void PlaylistModel::playNext(bool fromUser)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::playNext() - fromUser:" << fromUser;

    if (count() == 0) {
        qCDebug(dmrLib) << "Playlist is empty, cannot play next";
        return;
    }
    qCInfo(dmrLib) << "Playing next - mode:" << _playMode << "fromUser:" << fromUser
            << "last:" << _last << "current:" << _current;

    _userRequestingItem = true;

    switch (_playMode) {
    case SinglePlay:
        qCDebug(dmrLib) << "Processing SinglePlay mode";
        if (fromUser) {
            if (_last + 1 >= count()) {
                qCDebug(dmrLib) << "Reached end of playlist, resetting to beginning";
                _last = -1;
            }
            _engine->waitLastEnd();
            _current = _last + 1;
            _last = _current;
            qCDebug(dmrLib) << "Playing next item at position:" << _current;
            tryPlayCurrent(true);
        } else {
            qCDebug(dmrLib) << "Auto-advance in SinglePlay mode ignored";
        }
        break;

    case SingleLoop:
        qCDebug(dmrLib) << "Processing SingleLoop mode";
        if (fromUser) {
            if (_engine->state() == PlayerEngine::Idle) {
                _last = _last == -1 ? 0 : _last;
                _current = _last;
                qCDebug(dmrLib) << "Engine idle, playing current item at position:" << _current;
                tryPlayCurrent(true);
            } else {
                if (_last + 1 >= count()) {
                    qCDebug(dmrLib) << "Reached end of playlist in single loop mode";
                    _last = -1;
                }
                _engine->waitLastEnd();
                _current = _last + 1;
                _last = _current;
                qCDebug(dmrLib) << "Playing next item at position:" << _current;
                tryPlayCurrent(true);
            }
        } else {
            if (_engine->state() == PlayerEngine::Idle) {
                _last = _last < 0 ? 0 : _last;
                _current = _last;
                qCDebug(dmrLib) << "Engine idle, playing current item at position:" << _current;
                tryPlayCurrent(true);
            } else {
                // 等待播放状态的真正结束，避免时序问题
                _engine->waitLastEnd();
                qCDebug(dmrLib) << "Replaying current item in single loop mode";
                tryPlayCurrent(true);
            }
        }
        break;

    case ShufflePlay: {
        qCDebug(dmrLib) << "Processing ShufflePlay mode";
        if (_shufflePlayed >= _playOrder.size()) {
            qCDebug(dmrLib) << "Reshuffling playlist";
            _shufflePlayed = 0;
            reshuffle();
        }
        _shufflePlayed++;
        qCInfo(dmrLib) << "Playing shuffled item" << _shufflePlayed - 1;
        _engine->waitLastEnd();
        _last = _current = _playOrder[_shufflePlayed - 1];
        tryPlayCurrent(true);
        break;
    }

    case OrderPlay:
        qCDebug(dmrLib) << "Processing OrderPlay mode";
        _last++;
        if (_last == count()) {
            if (fromUser) {
                qCDebug(dmrLib) << "Reached end of playlist in order play mode, restarting from beginning";
                _last = 0;
            } else {
                qCDebug(dmrLib) << "Reached end of playlist in order play mode";
                _last--;
                break;
            }
        }

        _engine->waitLastEnd();
        _current = _last;
        qCDebug(dmrLib) << "Playing next item at position:" << _current;
        tryPlayCurrent(true);
        break;

    case ListLoop:
        qCDebug(dmrLib) << "Processing ListLoop mode";
        _last++;
        if (_last == count()) {
            _loopCount++;
            qCDebug(dmrLib) << "Completed playlist loop" << _loopCount;
            _last = 0;
        }

        _engine->waitLastEnd();
        _current = _last;
        qCDebug(dmrLib) << "Playing next item at position:" << _current;
        tryPlayCurrent(true);
        break;
    }

    qCDebug(dmrLib) << "Exiting PlaylistModel::playNext()";
}

void PlaylistModel::playPrev(bool fromUser)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::playPrev()";
    if (count() == 0) {
        qCDebug(dmrLib) << "Playlist is empty, cannot play previous";
        return;
    }
    qCInfo(dmrLib) << "playmode" << _playMode << "fromUser" << fromUser
            << "last" << _last << "current" << _current;

    _userRequestingItem = true;

    switch (_playMode) {
    case SinglePlay:
        if (fromUser) {
            if (_last - 1 < 0) {
                _last = count();
            }
            _engine->waitLastEnd();
            _current = _last - 1;
            _last = _current;
            tryPlayCurrent(false);
        }
        break;

    case SingleLoop:
        if (fromUser) {
            if (_engine->state() == PlayerEngine::Idle) {
                _last = _last == -1 ? 0 : _last;
                _current = _last;
                tryPlayCurrent(false);
            } else {
                if (_last - 1 < 0) {
                    _last = count();
                }
                _engine->waitLastEnd();
                _current = _last - 1;
                _last = _current;
                tryPlayCurrent(false);
            }
        } else {
            if (_engine->state() == PlayerEngine::Idle) {
                _last = _last < 0 ? 0 : _last;
                _current = _last;
                tryPlayCurrent(false);
            } else {
                // replay current
                tryPlayCurrent(false);
            }
        }
        break;

    case ShufflePlay: { // this must comes from user
        if (_shufflePlayed <= 1) {
            reshuffle();
            _shufflePlayed = _playOrder.size();
        }
        _shufflePlayed--;
        qCInfo(dmrLib) << "shuffle prev " << _shufflePlayed - 1;
        _engine->waitLastEnd();
        _last = _current = _playOrder[_shufflePlayed - 1];
        tryPlayCurrent(false);
        break;
    }

    case OrderPlay:
        _last--;
        if (_last < 0) {
            _last = count() - 1;
        }

        _engine->waitLastEnd();
        _current = _last;
        tryPlayCurrent(false);
        break;

    case ListLoop:
        _last--;
        if (_last < 0) {
            _loopCount++;
            _last = count() - 1;
        }

        _engine->waitLastEnd();
        _current = _last;
        tryPlayCurrent(false);
        break;
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::playPrev()";
}

static QDebug operator<<(QDebug s, const QFileInfoList &v)
{
    std::for_each(v.begin(), v.end(), [&](const QFileInfo & fi) {
        s << fi.fileName();
    });
    return s;
}

void PlaylistModel::appendSingle(const QUrl &url)
{
    qCInfo(dmrLib) << "Appending single file:" << url.toString();
    if (indexOf(url) >= 0) {
        qCDebug(dmrLib) << "File already exists in playlist, skipping";
        return;
    }

    if (url.isLocalFile()) {
        QFileInfo fi(url.toLocalFile());
        if (!fi.exists()) {
            qCWarning(dmrLib) << "File does not exist:" << url.toString();
            return;
        }
        auto pif = calculatePlayInfo(url, fi);
        if (!pif.valid) {
            qCWarning(dmrLib) << "Invalid play info for file:" << url.toString();
            return;
        }
        _infos.append(pif);
        qCDebug(dmrLib) << "Added local file to playlist:" << fi.fileName();

#ifndef _LIBDMR_
        if (Settings::get().isSet(Settings::AutoSearchSimilar)) {
            QFileInfoList fil = utils::FindSimilarFiles(fi);
            qCInfo(dmrLib) << "Found" << fil.size() << "similar files";
            std::for_each(fil.begin(), fil.end(), [ = ](const QFileInfo & fi) {
                auto url = QUrl::fromLocalFile(fi.absoluteFilePath());
                if (indexOf(url) < 0 && _engine->isPlayableFile(fi.absoluteFilePath())) {
                    auto playitem_info = calculatePlayInfo(url, fi);
                    if (playitem_info.valid) {
                        _infos.append(playitem_info);
                        qCDebug(dmrLib) << "Added similar file to playlist:" << fi.fileName();
                    }
                }
            });
        }
#endif
    } else {
        qCDebug(dmrLib) << "Adding non-local file to playlist";
        auto pif = calculatePlayInfo(url, QFileInfo(), true);
        _infos.append(pif);
    }
}

void PlaylistModel::collectionJob(const QList<QUrl> &urls, QList<QUrl> &inputUrls)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::collectionJob()";
    for (const auto &url : urls) {
        int aa = indexOf(url);
        if (m_loadFile.contains(url))
            continue;
        if (!url.isValid() || indexOf(url) >= 0 || _urlsInJob.contains(url.toLocalFile()))
            continue;

        m_loadFile.append(url);
        qCInfo(dmrLib) << __func__ << _infos.size() << "index is" << aa << url;

        if(url.isLocalFile()) {
            QFileInfo fi(url.toLocalFile());
            if (!_firstLoad && (!fi.exists() || !fi.isFile())) continue;
            _pendingJob.append(qMakePair(url, fi));
            _urlsInJob.insert(url.toLocalFile());
            inputUrls.append(url);
            qCInfo(dmrLib) << "append " << url.fileName();

    #ifndef _LIBDMR_
            //去除加载多个文件是自动加载相似文件功能
            //fix: 101698
            //powered by xxxxp
            if (!_firstLoad && Settings::get().isSet(Settings::AutoSearchSimilar) && (urls.size() == 1)) {
                QFileInfoList fil = utils::FindSimilarFiles(fi);
                //NOTE: The searched files are out of order, so they are sorted here
                struct {
                    bool operator()(const QFileInfo& fi1, const QFileInfo& fi2) const {
                        return utils::CompareNames(fi1.fileName(), fi2.fileName());
                    }
                } SortByDigits;
                std::sort(fil.begin(), fil.end(), SortByDigits);
                qCInfo(dmrLib) << "auto search similar files" << fil;

                for (const QFileInfo &fileinfo : fil) {
                    if (fileinfo.isFile()) {
                        auto file_url = QUrl::fromLocalFile(fileinfo.absoluteFilePath());

                        if (!_urlsInJob.contains(file_url.toLocalFile()) && indexOf(file_url) < 0 &&
                                _engine->isPlayableFile(fileinfo.absoluteFilePath())) {
                            _pendingJob.append(qMakePair(file_url, fileinfo));
                            _urlsInJob.insert(file_url.toLocalFile());
                            inputUrls.append(file_url);
                            //handleAsyncAppendResults(QList<PlayItemInfo>()<<calculatePlayInfo(url,fi));
                        }
                    }
                }
            }
    #endif
        } else {
            _pendingJob.append(qMakePair(url, QFileInfo()));
            _urlsInJob.insert(url.toString());
            inputUrls.append(url);
        }
    }

    qCInfo(dmrLib) << "input size" << urls.size() << "output size" << _urlsInJob.size()
            << "_pendingJob: " << _pendingJob.size();
}

void PlaylistModel::appendAsync(const QList<QUrl> &urls, bool skipThumbnail)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::appendAsync()";
    if (!m_initFFmpeg) {
        qCDebug(dmrLib) << "Initializing FFmpeg";
        initFFmpeg();
    }
    if (!m_bInitThumb) {
        qCDebug(dmrLib) << "Initializing thumbnail";
        initThumb();
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::appendAsync()";
    delayedAppendAsync(urls, skipThumbnail);
    qCDebug(dmrLib) << "Exiting PlaylistModel::appendAsync()";
}

void PlaylistModel::delayedAppendAsync(const QList<QUrl> &urls, bool skipThumbnail)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::delayedAppendAsync()";
    if (_pendingJob.size() > 0) {
        //TODO: may be automatically schedule later
        qCWarning(dmrLib) << "there is a pending append going on, enqueue";
        m_pdataMutex->lock();
        _pendingAppendReq.enqueue({urls, skipThumbnail});
        m_pdataMutex->unlock();
        qCDebug(dmrLib) << "_pendingJob > 0, return";
        return;
    }

    QList<QUrl> t_urls;
    m_pdataMutex->lock();
    collectionJob(urls, t_urls);
    m_pdataMutex->unlock();

    if (!_pendingJob.size()) {
        qCDebug(dmrLib) << "_pendingJob.size() is 0, return";
        return;
    }

    struct MapFunctor {
        PlaylistModel *_model = nullptr;
        using result_type = PlayItemInfo;
        explicit MapFunctor(PlaylistModel *model): _model(model) {}

        struct PlayItemInfo operator()(const AppendJob &a)
        {
            qCDebug(dmrLib) << "mapping " << a.first.fileName();
            return _model->calculatePlayInfo(a.first, a.second);
        }
    };

    qCInfo(dmrLib) << "not wayland";
    if (QThread::idealThreadCount() > 1) {
        if (!m_getThumbnail) {
            m_getThumbnail = new GetThumbnail(this, t_urls, skipThumbnail);
            connect(m_getThumbnail, &GetThumbnail::finished, this, &PlaylistModel::onAsyncFinished);
            connect(m_getThumbnail, &GetThumbnail::updateItem, this, &PlaylistModel::onAsyncUpdate, Qt::BlockingQueuedConnection);
            m_getThumbnail->start();
        } else {
            if (m_getThumbnail->isRunning()) {
                m_tempList.append({t_urls, skipThumbnail});
            } else {
                m_getThumbnail->setUrls(t_urls, skipThumbnail);
                m_getThumbnail->start();
            }
        }
        _pendingJob.clear();
        _urlsInJob.clear();
    } else {
        PlayItemInfoList pil;
        for (const auto &a : _pendingJob) {
            qCInfo(dmrLib) << "sync mapping " << a.first.fileName();
            pil.append(calculatePlayInfo(a.first, a.second, false, skipThumbnail));
            if (m_ploadThread && m_ploadThread->isRunning()) {
                m_ploadThread->msleep(10);
            }
        }
        _pendingJob.clear();
        _urlsInJob.clear();
        handleAsyncAppendResults(pil);
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::delayedAppendAsync()";
}

static QList<PlayItemInfo> &SortSimilarFiles(QList<PlayItemInfo> &fil)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::SortSimilarFiles()";
    //sort names by digits inside, take care of such a possible:
    //S01N04, S02N05, S01N12, S02N04, etc...
    struct {
        bool operator()(const PlayItemInfo &fi1, const PlayItemInfo &fi2) const
        {
            if (!fi1.valid)
                return true;
            if (!fi2.valid)
                return false;

            QString fileName1 = fi1.url.fileName();
            QString fileName2 = fi2.url.fileName();

            if (utils::IsNamesSimilar(fileName1, fileName2)) {
                return utils::CompareNames(fileName1, fileName2);
            }
            return fileName1.localeAwareCompare(fileName2) < 0;
        }
    } SortByDigits;
    std::sort(fil.begin(), fil.end(), SortByDigits);
    qCDebug(dmrLib) << "Exiting PlaylistModel::SortSimilarFiles()";
    return fil;
}

/*not used yet*/
/*void PlaylistModel::onAsyncAppendFinished()
{
    qCInfo(dmrLib) << __func__;
//    auto f = _jobWatcher->future();
    _pendingJob.clear();
    _urlsInJob.clear();

    //auto fil = f.results();
    //handleAsyncAppendResults(fil);
}*/

void PlaylistModel::onAsyncFinished()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::onAsyncFinished()";
    //qCInfo(dmrLib) << fil.size();
    m_getThumbnail->clearItem();
    //handleAsyncAppendResults(fil);
    if (!m_tempList.isEmpty()) {
        qCDebug(dmrLib) << "m_tempList is not empty, set urls and start";
        const AppendRequest request = m_tempList.takeFirst();
        m_getThumbnail->setUrls(request.urls, request.skipThumbnail);
        m_getThumbnail->start();
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::onAsyncFinished()";
}

void PlaylistModel::onAsyncUpdate(PlayItemInfo fil)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::onAsyncUpdate()";
    QList<PlayItemInfo> fils;
    fils.append(fil);
    //since _infos are modified only at the same thread, the lock is not necessary
    auto last = std::remove_if(fils.begin(), fils.end(), [](const PlayItemInfo & pif) {
        return !pif.mi.valid;
    });
    fils.erase(last, fils.end());

    if (!_firstLoad)
        _infos += SortSimilarFiles(fils);
    else
        _infos += fils;
    reshuffle();
    _firstLoad = false;
    emit itemsAppended();
    emit countChanged();
    _firstLoad = false;
    emit asyncAppendFinished(fils);

    if (_pendingAppendReq.size()) {
        qCDebug(dmrLib) << "_pendingAppendReq.size() is not 0, dequeue";
        auto job = _pendingAppendReq.dequeue();
        delayedAppendAsync(job.urls, job.skipThumbnail);
    }
    savePlaylist();
    qCDebug(dmrLib) << "Exiting PlaylistModel::onAsyncUpdate()";
}

void PlaylistModel::handleAsyncAppendResults(QList<PlayItemInfo> &fil)
{
    qCInfo(dmrLib) << __func__ << fil.size();
    if (!fil.size())
        return;
    //since _infos are modified only at the same thread, the lock is not necessary
    auto last = std::remove_if(fil.begin(), fil.end(), [](const PlayItemInfo & pif) {
        return !pif.mi.valid;
    });
    fil.erase(last, fil.end());

    qCInfo(dmrLib) << "collected items" << fil.count();
    if (fil.size()) {
        if (!_firstLoad)
            _infos += SortSimilarFiles(fil);
        else
            _infos += fil;
        reshuffle();
        savePlaylist();
        _firstLoad = false;
        emit itemsAppended();
        emit countChanged();
    }
    _firstLoad = false;
    emit asyncAppendFinished(fil);

    QTimer::singleShot(0, [&]() {
        if (_pendingAppendReq.size()) {
            auto job = _pendingAppendReq.dequeue();
            delayedAppendAsync(job.urls, job.skipThumbnail);
        }
    });
    savePlaylist();
    qCDebug(dmrLib) << "Exiting PlaylistModel::onAsyncUpdate()";
}

/*bool PlaylistModel::hasPendingAppends()
{
    return _pendingAppendReq.size() > 0 || _pendingJob.size() > 0;
}*/

//TODO: what if loadfile failed
void PlaylistModel::append(const QUrl &url)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::append()";
    if (!url.isValid()) return;

    appendSingle(url);
    reshuffle();
    savePlaylist();
    emit itemsAppended();
    emit countChanged();
    qCDebug(dmrLib) << "Exiting PlaylistModel::append()";
}

void PlaylistModel::changeCurrent(int pos)
{
    qCInfo(dmrLib) << __func__ << pos;
    if (pos < 0 || pos >= count()) return;
    auto mi = items().at(pos).mi;
    if (mi.fileType == "webm") {
        auto pif = calculatePlayInfo(items().at(pos).url, items().at(pos).info);
        items().removeAt(pos);
        items().insert(pos, pif);
        emit updateDuration();
    } else {
        if (_current == pos) {
            return;
        }
    }

    _userRequestingItem = true;

    _engine->waitLastEnd();
    _current = pos;
    _last = _current;
    tryPlayCurrent(true);
    emit currentChanged();
    qCDebug(dmrLib) << "Exiting PlaylistModel::changeCurrent()";
}

void PlaylistModel::switchPosition(int src, int target)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::switchPosition()";
    //Q_ASSERT_X(0, "playlist", "not implemented");
    Q_ASSERT(src < _infos.size() && target < _infos.size());
    _infos.move(src, target);

    int min = qMin(src, target);
    int max = qMax(src, target);
    if (_current >= min && _current <= max) {
        qCDebug(dmrLib) << "_current is between min and max";
        if (_current == src) {
            _current = target;
            _last = _current;
        } else {
            if (src < target) {
                _current--;
                _last = _current;
            } else if (src > target) {
                _current++;
                _last = _current;
            }
        }
        emit currentChanged();
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::switchPosition()";
}

PlayItemInfo &PlaylistModel::currentInfo()
{
    qCDebug(dmrLib) << "Entering PlaylistModel::currentInfo()";
    //Q_ASSERT (_infos.size() > 0 && _current >= 0);
    Q_ASSERT(_infos.size() > 0);

    if (_current >= 0)
        return _infos[_current];
    if (_last >= 0 && _last < _infos.size())
        return _infos[_last];
    return _infos[0];
}

int PlaylistModel::size() const
{
    return _infos.size();
}

const PlayItemInfo &PlaylistModel::currentInfo() const
{
    Q_ASSERT(_infos.size() > 0 && _current >= 0);
    return _infos[_current];
}

int PlaylistModel::count() const
{
    return _infos.count();
}

int PlaylistModel::current() const
{
    return _current;
}

bool PlaylistModel::getthreadstate()
{
    if (m_ploadThread) {
        m_brunning = m_ploadThread->isRunning();
    } else {
        m_brunning = false;
    }
    return m_brunning;
}

//获取音乐缩略图
bool PlaylistModel::getMusicPix(const QFileInfo &fi, QPixmap &rImg)
{
    Q_UNUSED(fi)
    Q_UNUSED(rImg)
    // The in-tree demuxers do not extract attached cover art yet; the UI uses
    // its generic music placeholder in that case.
    return false;
}

struct PlayItemInfo PlaylistModel::calculatePlayInfo(const QUrl &url, const QFileInfo &fi,
                                                    bool isDvd, bool skipThumbnail)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::calculatePlayInfo()";
    bool ok = false;
    bool useCachedMi = false;
    struct MovieInfo mi;

    // Try to load from cache first
    // loadFromCache already validates lastModified to detect file changes
    auto ci = PersistentManager::get().loadFromCache(url);

    // Use cached video info if cache is valid
    // lastModified check is done in loadFromCache
    if (ci.mi_valid) {
        qCInfo(dmrLib) << "Using cached video info for:" << url.fileName();
        mi = ci.mi;
        ok = true;
        useCachedMi = true;
    }

    // Only parse with FFmpeg if cache is not valid or file changed
    if (!useCachedMi) {
        mi = parseFromFile(fi, &ok);
    }
    if (isDvd && url.scheme().startsWith("dvd")) {
        qCDebug(dmrLib) << "isDvd and url.scheme().startsWith(\"dvd\")";
        QString dev = url.path();
        if (dev.isEmpty()) dev = "/dev/sr0";
#ifdef heyi
        dmr::dvd::RetrieveDvdThread::get()->startDvd(dev);
#endif
    } else if (!url.isLocalFile()) {
        QString msg = url.fileName();
        if (msg != "sr0" || msg != "cdrom") {
            if (msg.isEmpty()) msg = url.path();
            mi.title = msg;
            mi.valid = true;
        }
    } else {
        mi.title = fi.fileName();
    }

    QPixmap pm = QPixmap();
    QPixmap dark_pm = QPixmap();
    if (ci.thumb_valid) {
        pm = ci.thumb;
        dark_pm = ci.thumb_dark;

        qCInfo(dmrLib) << "load cached thumb" << url;
    } else if (ok && !skipThumbnail) {
        //如果打开的是音乐就读取音乐缩略图
        bool isMusic = false;
        foreach (QString sf, _engine->audio_filetypes) {
            if (sf.right(sf.size() - 2) == mi.fileType) {
                isMusic = true;
            }
        }

        //此处判断导致非播放状态下导入无视频流视频加载缩略图错误
        //暂时去掉，后期如有异常请排查此处逻辑
        //by xxxx
        if (/*_engine->state() != dmr::PlayerEngine::Idle && */mi.width < 0 || mi.height < 0) { //如果没有视频流，就当做音乐播放
            isMusic = true;
        }

        if (!isMusic && fi.exists() && mi.width > 0 && mi.height > 0) {
            QImage img = media::generateThumbnail(fi.absoluteFilePath(), 1000000LL);
            if (!img.isNull()) {
                pm = QPixmap::fromImage(img);
                dark_pm = pm;
            }
        }
        pm.setDevicePixelRatio(qApp->devicePixelRatio());
        dark_pm.setDevicePixelRatio(qApp->devicePixelRatio());
    }

    PlayItemInfo pif { fi.exists() || !url.isLocalFile(), ok, url, fi, pm, dark_pm, mi };

    // Only save to cache if:
    // 1. We successfully parsed the file (ok is true)
    // 2. This is a local file
    // 3. Either cache doesn't exist cache is invalid, or we re-parsed the file
    if (ok && url.isLocalFile() && (!ci.mi_valid || !ci.thumb_valid || !useCachedMi)) {
        qCInfo(dmrLib) << "Saving to cache:" << url.fileName() << "(useCachedMi:" << useCachedMi << ")";
        PersistentManager::get().save(pif);
    }
    if (!url.isLocalFile() && !url.scheme().startsWith("dvd") && CompositingManager::isMpvExists()) {
        pif.mi.filePath = pif.url.path();

        pif.mi.width = _engine->_current->width();
        pif.mi.height = _engine->_current->height();
        pif.mi.resolution = QString::number(_engine->_current->width()) + "x"
                            + QString::number(_engine->_current->height());

        pif.mi.duration = _engine->_current->duration();
        auto suffix = pif.mi.title.mid(pif.mi.title.lastIndexOf('.'));
        suffix.replace(QString("."), QString(""));
        pif.mi.fileType = suffix;
        pif.mi.fileSize = getUrlFileTotalSize(url, 3);
        pif.mi.filePath = url.toDisplayString();
    }
    qCDebug(dmrLib) << "Exiting PlaylistModel::calculatePlayInfo()";
    return pif;
}

int PlaylistModel::indexOf(const QUrl &url)
{
    qCDebug(dmrLib) << "Entering PlaylistModel::indexOf()";
    auto p = std::find_if(_infos.begin(), _infos.end(), [&](const PlayItemInfo & pif) {
        return pif.url == url;
    });

    if (p == _infos.end()) return -1;
    return static_cast<int>(std::distance(_infos.begin(), p));
}

PlaylistModel::~PlaylistModel()
{
    qCDebug(dmrLib) << "Entering PlaylistModel destructor";

    delete m_pdataMutex;
    qCDebug(dmrLib) << "Deleted data mutex";

#ifndef _LIBDMR_
    if (Settings::get().isSet(Settings::ClearWhenQuit)) {
        qCDebug(dmrLib) << "ClearWhenQuit is set, clearing playlist";
        clearPlaylist();
    } else {
        qCDebug(dmrLib) << "Preserving playlist on exit";
    }
#endif
    if (m_getThumbnail) {
        if (m_getThumbnail->isRunning()) {
            qCDebug(dmrLib) << "Stopping running thumbnail generation thread";
            m_getThumbnail->stop();
        }
        m_getThumbnail->deleteLater();
        m_getThumbnail = nullptr;
        qCDebug(dmrLib) << "Thumbnail generator scheduled for deletion";
    }

    qCDebug(dmrLib) << "Exiting PlaylistModel destructor";
}

LoadThread::LoadThread(PlaylistModel *model, const QList<QUrl> &urls): _urls(urls)
{
    qCDebug(dmrLib) << "Entering LoadThread constructor";
    _pModel = nullptr;
    _pModel = model;
//    _urls = urls;
}
LoadThread::~LoadThread()
{
    qCDebug(dmrLib) << "Exiting LoadThread destructor";
    _pModel = nullptr;
}

void LoadThread::run()
{
    qCDebug(dmrLib) << "Entering LoadThread run";
    if (_pModel) {
        _pModel->delayedAppendAsync(_urls);
    }
}
#ifdef _LIBDMR_
MovieInfo MovieInfo::parseFromFile(const QFileInfo &fi, bool *ok)
{
    qCDebug(dmrLib) << "Entering MovieInfo::parseFromFile";
    MovieInfo mi;
    const bool valid = fillMovieInfoFromFile(fi, &mi);
    if (ok)
        *ok = valid;
    if (!valid)
        return MovieInfo();
    qCDebug(dmrLib) << "Exiting MovieInfo::parseFromFile";
    return mi;
}
#endif
}

#include "playlist_model.moc"

