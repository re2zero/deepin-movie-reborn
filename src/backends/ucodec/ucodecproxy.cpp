// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ucodecproxy.h"
#include "ucodecglwidget.h"

#include "media/h26x.h"

#include "ddlog.h"
#include "movie_configuration.h"

#ifndef _LIBDMR_
#include "dmr_settings.h"
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QPainter>
#include <QPainterPath>
#include <QRandomGenerator>
#include <QThread>
#include <QUrl>
#include <QtMath>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>

namespace dmr {

namespace {

const int kRenderIntervalMs = 10;
const int kVideoPacketQueueSize = 256;
const int kAudioPacketQueueSize = 64;
const int kFrameQueueSize = 8;
const int kFrameHistorySize = 8;
const int kSubtitleDefaultDurationUs = 3000000;
const int kFirstExternalSubtitleId = 1000000;
// Packets a decoder may consume without producing one picture before
// playback is declared failed (longest reorder chains stay far below this).
const int kNoFramePacketLimit = 120;
// Upper bound on the keyframe wait after a ucodec path fallback.
const int kFallbackKeyWaitMax = 300;
// Upper bound on the keyframe wait after a seek (packets, not frames).
const int kSeekKeyWaitMax = 900;

bool isTextSubtitleFormat(const QString &format)
{
    const QString f = format.toLower();
    return f.isEmpty() || f == QLatin1String("srt") || f == QLatin1String("ass") ||
           f == QLatin1String("ssa") || f == QLatin1String("tx3g") ||
           f == QLatin1String("webvtt") || f == QLatin1String("text") ||
           f == QLatin1String("subrip");
}

bool isPgsSubtitleFormat(const QString &format)
{
    const QString f = format.toLower();
    return f == QLatin1String("pgs") || f == QLatin1String("sup") ||
           f == QLatin1String("hdmv_pgs") ||
           f == QLatin1String("hdmv_pgs_subtitle") ||
           f == QLatin1String("s_hdmv/pgs");
}

bool isDvbSubtitleFormat(const QString &format)
{
    const QString f = format.toLower();
    return f == QLatin1String("dvb") || f == QLatin1String("dvbsub") ||
           f == QLatin1String("dvb_subtitle") ||
           f == QLatin1String("dvb_subtitles");
}

bool isBitmapSubtitleFormat(const QString &format)
{
    return isPgsSubtitleFormat(format) || isDvbSubtitleFormat(format);
}

bool isSupportedSubtitleFormat(const QString &format)
{
    return isTextSubtitleFormat(format) || isBitmapSubtitleFormat(format);
}

QString trackTitle(const media::StreamInfo &stream, bool subtitle)
{
    if (!stream.title.trimmed().isEmpty())
        return stream.title;
    if (!stream.language.trimmed().isEmpty() && stream.language != QLatin1String("und"))
        return stream.language;
    return subtitle ? UcodecProxy::tr("Internal") : QStringLiteral("[internal]");
}

} // namespace

// ---------------------------------------------------------------------------
// Bounded queues shared by the demux/decode/audio threads.
// ---------------------------------------------------------------------------

struct UcodecProxy::PacketQueue {
    explicit PacketQueue(size_t capacity)
        : m_capacity(capacity)
    {
    }

    bool push(media::Packet packet)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_notFull.wait(lock, [this] { return m_aborted || m_queue.size() < m_capacity; });
        if (m_aborted)
            return false;
        m_queue.push_back(std::move(packet));
        m_notEmpty.notify_one();
        return true;
    }

    // Returns false when the queue was aborted or the timeout expired while
    // empty. An empty timeout is not an error: callers check m_demuxDone.
    bool pop(media::Packet &packet, int timeoutMs)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_notEmpty.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                 [this] { return m_aborted || !m_queue.empty(); }))
            return false;
        if (m_queue.empty())
            return false;
        packet = std::move(m_queue.front());
        m_queue.pop_front();
        m_notFull.notify_one();
        return true;
    }

    bool empty() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_queue.empty();
    }

    void abort()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_aborted = true;
        m_notEmpty.notify_all();
        m_notFull.notify_all();
    }

private:
    std::deque<media::Packet> m_queue;
    size_t m_capacity;
    mutable std::mutex m_mutex;
    std::condition_variable m_notEmpty;
    std::condition_variable m_notFull;
    bool m_aborted = false;
};

struct UcodecProxy::FrameQueue {
    explicit FrameQueue(size_t capacity)
        : m_capacity(capacity)
    {
    }

    bool push(const media::VideoFrame &frame)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        // Block instead of dropping the oldest frame: dropping lets the
        // decoder race to EOF, after which the presenter only ever sees the
        // final frames of the file (black/mismatched video during playback).
        m_notFull.wait(lock, [this] { return m_aborted || m_queue.size() < m_capacity; });
        if (m_aborted)
            return false;
        m_queue.push_back(frame);
        return true;
    }

    bool peek(media::VideoFrame &frame) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_queue.empty())
            return false;
        frame = m_queue.front();
        return true;
    }

    bool tryPop(media::VideoFrame &frame)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_queue.empty())
            return false;
        frame = std::move(m_queue.front());
        m_queue.pop_front();
        m_notFull.notify_one();
        return true;
    }

    size_t size() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_queue.size();
    }

    bool empty() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_queue.empty();
    }

    void abort()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_aborted = true;
        m_queue.clear();
        m_notFull.notify_all();
    }

private:
    std::deque<media::VideoFrame> m_queue;
    size_t m_capacity;
    mutable std::mutex m_mutex;
    std::condition_variable m_notFull;
    bool m_aborted = false;
};

// ---------------------------------------------------------------------------
// Construction and backend-wide state
// ---------------------------------------------------------------------------

UcodecProxy::UcodecProxy(QWidget *parent)
    : Backend(parent)
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_gl = new UcodecGLWidget(this);
    m_gl->setFocusPolicy(Qt::NoFocus);
    m_gl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_gl->setSubtitleStyle(QString(), m_subFontSize, QColor(Qt::white));
    layout->addWidget(m_gl);

    m_renderTimer.setTimerType(Qt::PreciseTimer);
    m_renderTimer.setInterval(kRenderIntervalMs);
    connect(&m_renderTimer, &QTimer::timeout, this, &UcodecProxy::onRenderTick);
    m_renderTimer.start();

    qCInfo(dmrUcodec) << "ucodec backend created";
}

UcodecProxy::~UcodecProxy()
{
    m_renderTimer.stop();
    closeMedia();
}

void UcodecProxy::setDecodeModel(const QVariant &value)
{
    const int mode = qBound(int(DecodeMode::AUTO), value.toInt(), int(DecodeMode::CUSTOM));
    if (m_decodeMode.exchange(mode) == mode)
        return;
    qCInfo(dmrUcodec) << "Decode mode:" << mode;
    refreshDecode();
}

QVariant UcodecProxy::getDecodeModel()
{
    return QVariant(m_decodeMode.load());
}

void UcodecProxy::refreshDecode()
{
    if (!m_source || _state == PlayState::Stopped)
        return;
    seekInternal(currentPositionUs(), m_pausedFlag.load());
}

void UcodecProxy::updateRoundClip(bool roundClip)
{
    if (m_gl)
        m_gl->setRoundedClip(roundClip);
}

void UcodecProxy::pollingEndOfPlayback()
{
    // stop() is synchronous in this backend, so the playlist can switch items
    // immediately after this call returns.
    if (_state != PlayState::Stopped || m_source)
        stop();
}

void UcodecProxy::firstInit()
{
}

const PlayingMovieInfo &UcodecProxy::playingMovieInfo()
{
    return m_movieInfo;
}

bool UcodecProxy::isPlayable() const
{
    return true;
}

qint64 UcodecProxy::duration() const
{
    if (!m_source)
        return 0;
    return m_durationUs.load() / 1000000;
}

qint64 UcodecProxy::elapsed() const
{
    if (_state == PlayState::Stopped)
        return 0;
    return currentPositionUs() / 1000000;
}

QSize UcodecProxy::videoSize() const
{
    if (_state == PlayState::Stopped)
        return QSize(-1, -1);
    int w = m_videoWidth.load();
    int h = m_videoHeight.load();
    if (w <= 0 || h <= 0)
        return QSize();
    const int rotation = (m_userRotation + m_containerRotation) % 360;
    if (rotation == 90 || rotation == 270)
        return QSize(h, w);
    return QSize(w, h);
}

void UcodecProxy::setPlaySpeed(double times)
{
    const double speed = qBound(0.1, times, 4.0);
    if (qFuzzyCompare(speed, m_speed.load()))
        return;

    qint64 pos = currentPositionUs();
    m_speed = speed;
    {
        QMutexLocker lock(&m_clockMutex);
        m_clockBaseUs = pos;
        m_clock.restart();
    }
    applyAudioSettings();
    qCInfo(dmrUcodec) << "Playback speed:" << speed;
}

void UcodecProxy::savePlaybackPosition()
{
    if (_file.isEmpty())
        return;
    // Nothing loaded and no completed playback: this is a failed open, do not
    // clobber a previously saved position.
    if (!m_source && !m_eofReached.load())
        return;

    qint64 positionUs = 0;
    if (_state != PlayState::Stopped)
        positionUs = currentPositionUs();
    else
        positionUs = m_lastElapsedUs.load();
    if (positionUs < 0)
        positionUs = 0;

    // A finished (or almost finished) item starts from the beginning next
    // time. Previously this branch stored elapsed-1, which made the next
    // open seek straight back to the end.
    const qint64 durationUs = m_durationUs.load();
    if (m_eofReached.load() ||
            (durationUs > 0 && positionUs >= durationUs - 5000000LL)) {
        positionUs = 0;
    }

#ifndef _LIBDMR_
    MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubId, sid());
    MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::StartPos,
                                        positionUs / 1000000LL);
#endif
}

// ---------------------------------------------------------------------------
// Subtitles
// ---------------------------------------------------------------------------

void UcodecProxy::updateSubStyle(const QString &font, int sz)
{
    m_subFont = font;
    m_subFontSize = qBound(8, sz, 200);
    if (m_gl)
        m_gl->setSubtitleStyle(m_subFont, m_subFontSize, QColor(Qt::white));
}

void UcodecProxy::setSubCodepage(const QString &cp)
{
    if (cp.isEmpty() || cp == m_subCodepage)
        return;
    m_subCodepage = cp;
#ifndef _LIBDMR_
    MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubCodepage, cp);
#endif
    // Reload external subtitles with the new encoding. Embedded packets use
    // the new encoding for cues collected from now on.
    for (ExternalSubtitle &sub : m_externalSubs) {
        if (sub.bitmap)
            continue;
        QVector<media::SubtitleCue> cues;
        QString format;
        if (media::SubtitleParser::loadFile(sub.path, &cues, &format, m_subCodepage)) {
            sub.cues = cues;
            sub.format = format;
        }
    }

    if (m_source && _state != PlayState::Stopped && m_subtitleStreamIndex >= 0) {
        // Embedded cues are decoded when their packets arrive; re-read from
        // the current position so they pick up the new encoding.
        {
            QMutexLocker lock(&m_cueMutex);
            m_embeddedCues.clear();
        }
        seekInternal(currentPositionUs(), m_pausedFlag.load());
    } else {
        updateSubtitleWidget(currentPositionUs());
    }
}

QString UcodecProxy::subCodepage()
{
    return m_subCodepage;
}

void UcodecProxy::addSubSearchPath(const QString &path)
{
    qCDebug(dmrUcodec) << "Ignoring subtitle search path (online subtitles are not used):" << path;
}

void UcodecProxy::restoreExternalSubtitles()
{
#ifndef _LIBDMR_
    if (!m_source)
        return;
    const QUrl url = _file;
    const QMap<QString, QVariant> cfg = MovieConfiguration::get().queryByUrl(url);
    const QString delayKey = MovieConfiguration::knownKey2String(ConfigKnownKey::SubDelay);
    if (cfg.contains(delayKey))
        m_subDelaySecs = cfg.value(delayKey).toDouble();
    const QString codepageKey = MovieConfiguration::knownKey2String(ConfigKnownKey::SubCodepage);
    if (cfg.contains(codepageKey) && !cfg.value(codepageKey).toString().isEmpty())
        m_subCodepage = cfg.value(codepageKey).toString();

    const QStringList subs = MovieConfiguration::get().getListByUrl(url, ConfigKnownKey::ExternalSubs);
    for (const QString &path : subs) {
        if (!m_source || _file != url)
            return;
        QFileInfo fi(path);
        if (fi.exists())
            loadSubtitle(fi);
        else
            MovieConfiguration::get().removeFromListUrl(url, ConfigKnownKey::ExternalSubs, path);
    }

    // Sidecar subtitles: match "movie.srt", "movie.en.srt", "movie.zh_CN.ass",
    // as well as the conventional "Subs/" folder used by many releases.
    const QFileInfo mediaInfo(url.toLocalFile());
    const QString baseName = mediaInfo.completeBaseName();
    if (!baseName.isEmpty() && m_source && _file == url) {
        static const QSet<QString> sidecarExts = {
            QStringLiteral("srt"), QStringLiteral("ass"), QStringLiteral("ssa"),
            QStringLiteral("sub"), QStringLiteral("smi"), QStringLiteral("vtt"),
            QStringLiteral("aqt"), QStringLiteral("jss"), QStringLiteral("gsub"),
            QStringLiteral("ssf"), QStringLiteral("usf"),
            QStringLiteral("sup"), QStringLiteral("pgs")
        };
        QList<QDir> dirs;
        const QDir mediaDir = mediaInfo.absoluteDir();
        dirs.append(mediaDir);
        for (const QString &subDirName : {QStringLiteral("Subs"), QStringLiteral("subs")}) {
            const QDir subDir(mediaDir.filePath(subDirName));
            if (subDir.exists() && subDir.absolutePath() != mediaDir.absolutePath())
                dirs.append(subDir);
        }

        for (const QDir &dir : dirs) {
            if (!m_source || _file != url)
                return;
            const QFileInfoList entries = dir.entryInfoList(QDir::Files, QDir::Name);
            for (const QFileInfo &fi : entries) {
                if (!sidecarExts.contains(fi.suffix().toLower()))
                    continue;
                const QString candidate = fi.completeBaseName();
                if (!candidate.startsWith(baseName, Qt::CaseInsensitive))
                    continue;
                if (candidate.size() > baseName.size()) {
                    const QChar sep = candidate.at(baseName.size());
                    if (sep != QLatin1Char('.') && sep != QLatin1Char('_') &&
                            sep != QLatin1Char('-') && sep != QLatin1Char(' '))
                        continue;
                }
                bool alreadyLoaded = false;
                for (const ExternalSubtitle &loaded : m_externalSubs) {
                    if (loaded.path == fi.absoluteFilePath()) {
                        alreadyLoaded = true;
                        break;
                    }
                }
                if (!alreadyLoaded)
                    loadSubtitle(fi);
            }
        }
    }

    const QString sidKey = MovieConfiguration::knownKey2String(ConfigKnownKey::SubId);
    if (cfg.contains(sidKey))
        selectSubtitle(cfg.value(sidKey).toInt());
#endif
}

bool UcodecProxy::loadSubtitle(const QFileInfo &fi)
{
    if (!fi.exists())
        return false;
    QVector<media::SubtitleCue> cues;
    QString format;
    std::shared_ptr<media::SupTrack> bitmap;
    const QString suffix = fi.suffix().toLower();
    if (suffix == QLatin1String("sup") || suffix == QLatin1String("pgs")) {
        // Standalone PGS bitmaps are indexed and decoded on demand instead of
        // preloading a full canvas image per display set.
        bitmap = std::make_shared<media::SupTrack>();
        if (!bitmap->load(fi.absoluteFilePath()) || bitmap->displaySetCount() == 0) {
            qCWarning(dmrUcodec) << "Failed to parse bitmap subtitle file:"
                                 << fi.absoluteFilePath();
            return false;
        }
        format = QStringLiteral("sup");
    } else if (!media::SubtitleParser::loadFile(fi.absoluteFilePath(), &cues, &format,
                                                m_subCodepage)) {
        qCWarning(dmrUcodec) << "Failed to parse subtitle file:" << fi.absoluteFilePath();
        return false;
    }

    ExternalSubtitle sub;
    sub.id = m_nextExternalId++;
    sub.path = fi.absoluteFilePath();
    sub.title = fi.fileName();
    sub.format = format;
    sub.cues = cues;
    sub.bitmap = bitmap;
    m_externalSubs.append(sub);
    m_activeExternal = m_externalSubs.size() - 1;
    m_sid = sub.id;
    m_subVisible = true;
    resetBitmapSubtitles();

    updateMovieInfo();
    emit tracksChanged();
    emit sidChanged();
    updateSubtitleWidget(currentPositionUs());
#ifndef _LIBDMR_
    MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubId, m_sid);
#endif
    qCInfo(dmrUcodec) << "Loaded subtitle" << sub.path
                      << (bitmap ? bitmap->displaySetCount() : cues.size()) << "entries";
    return true;
}

void UcodecProxy::toggleSubtitle()
{
    if (_state == PlayState::Stopped)
        return;
    if (m_subVisible) {
        m_subVisible = false;
    } else {
        if (m_sid < 0) {
            if (!m_externalSubs.isEmpty()) {
                m_activeExternal = 0;
                m_sid = m_externalSubs.first().id;
            } else if (m_subtitleStreamIndex >= 0) {
                m_sid = m_subtitleStreamIndex;
            }
        }
        m_subVisible = m_sid >= 0;
    }
    updateMovieInfo();
    emit sidChanged();
    updateSubtitleWidget(currentPositionUs());
}

bool UcodecProxy::isSubVisible()
{
    return m_subVisible;
}

void UcodecProxy::selectSubtitle(int id)
{
    if (_state == PlayState::Stopped)
        return;

    if (id >= kFirstExternalSubtitleId) {
        for (int i = 0; i < m_externalSubs.size(); ++i) {
            if (m_externalSubs[i].id == id) {
                m_activeExternal = i;
                m_sid = id;
                m_subVisible = true;
                resetBitmapSubtitles();
                updateMovieInfo();
                emit sidChanged();
                emit tracksChanged();
                updateSubtitleWidget(currentPositionUs());
#ifndef _LIBDMR_
                MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubId, m_sid);
#endif
                return;
            }
        }
        qCWarning(dmrUcodec) << "Unknown external subtitle id" << id;
        return;
    }

    if (id < 0) {
        m_sid = -1;
        m_subVisible = false;
        m_activeExternal = -1;
        resetBitmapSubtitles();
        updateMovieInfo();
        emit sidChanged();
        emit tracksChanged();
        updateSubtitleWidget(currentPositionUs());
#ifndef _LIBDMR_
        MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubId, m_sid);
#endif
        return;
    }

    for (const media::StreamInfo &stream : m_streams) {
        if (stream.type != media::StreamInfo::Subtitle || stream.index != id)
            continue;
        if (!isSupportedSubtitleFormat(stream.subtitle.format))
            return;

        const bool reselect = (m_subtitleStreamIndex != id);
        m_sid = id;
        m_subVisible = true;
        m_activeExternal = -1;
        m_subtitleStreamIndex = id;
        m_subInfo = stream;
        // Re-selecting the already active embedded track (the UI does this
        // after loading) must not discard bitmap frames decoded so far.
        if (reselect)
            resetBitmapSubtitles();
        if (m_source)
            reselectStreams();
        updateMovieInfo();
        emit sidChanged();
        emit tracksChanged();
        if (reselect && m_source) {
            // Embedded subtitle packets prior to the current position were
            // not demuxed for the new track; restart at the current position
            // so cues start flowing immediately. Drop cues from the previous
            // track so they cannot leak into the new selection.
            {
                QMutexLocker lock(&m_cueMutex);
                m_embeddedCues.clear();
            }
            seekInternal(currentPositionUs(), m_pausedFlag.load());
        } else {
            updateSubtitleWidget(currentPositionUs());
        }
#ifndef _LIBDMR_
        MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubId, m_sid);
#endif
        return;
    }
}

void UcodecProxy::setSubDelay(double secs)
{
    m_subDelaySecs = secs;
#ifndef _LIBDMR_
    MovieConfiguration::get().updateUrl(_file, ConfigKnownKey::SubDelay, secs);
#endif
    updateSubtitleWidget(currentPositionUs());
}

double UcodecProxy::subDelay() const
{
    return m_subDelaySecs;
}

int UcodecProxy::aid() const
{
    return m_audioStreamIndex;
}

int UcodecProxy::sid() const
{
    return m_sid;
}

void UcodecProxy::handleSubtitlePacket(const media::Packet &packet)
{
    if (m_subtitleStreamIndex < 0)
        return;
    const QString format = m_subInfo.subtitle.format;

    if (isBitmapSubtitleFormat(format)) {
        QMutexLocker lock(&m_bitmapMutex);
        QVector<media::BitmapSubtitleFrame> frames;
        const qint64 pts = qMax<qint64>(0, packet.pts);
        if (isPgsSubtitleFormat(format)) {
            if (!m_pgsDecoder)
                m_pgsDecoder.reset(new media::PgsDecoder);
            frames = m_pgsDecoder->feed(packet.data, pts);
        } else {
            if (!m_dvbDecoder) {
                m_dvbDecoder.reset(new media::DvbSubDecoder);
                const int width = m_videoWidth.load();
                const int height = m_videoHeight.load();
                if (width > 0 && height > 0)
                    m_dvbDecoder->setFallbackCanvasSize(QSize(width, height));
            }
            frames = m_dvbDecoder->feed(packet.data, pts);
        }
        for (const media::BitmapSubtitleFrame &frame : frames) {
            auto it = std::upper_bound(
                    m_bitmapFrames.begin(), m_bitmapFrames.end(), frame.ptsUs,
                    [](qint64 value, const media::BitmapSubtitleFrame &item) {
                        return value < item.ptsUs;
                    });
            m_bitmapFrames.insert(it, frame);
        }
        return;
    }

    if (!isTextSubtitleFormat(format))
        return;

    media::SubtitleCue cue = media::SubtitleParser::makePacketCue(
            packet.data, format, packet.pts, packet.duration, m_subCodepage,
            m_subInfo.subtitle.extradata);
    if (cue.text.trimmed().isEmpty() && cue.drawing.isEmpty())
        return;
    if (cue.endUs <= cue.startUs)
        cue.endUs = cue.startUs + kSubtitleDefaultDurationUs;

    QMutexLocker lock(&m_cueMutex);
    auto it = std::upper_bound(m_embeddedCues.begin(), m_embeddedCues.end(), cue.startUs,
                               [](qint64 value, const media::SubtitleCue &item) {
                                   return value < item.startUs;
                               });
    m_embeddedCues.insert(it, cue);
}

QVector<media::SubtitleCue> UcodecProxy::activeSubtitles(qint64 positionUs) const
{
    if (!m_subVisible)
        return {};

    if (m_activeExternal >= 0 && m_activeExternal < m_externalSubs.size()) {
        return media::SubtitleParser::activeCues(
                m_externalSubs[m_activeExternal].cues, positionUs);
    }

    QMutexLocker lock(&m_cueMutex);
    return media::SubtitleParser::activeCues(m_embeddedCues, positionUs);
}

QImage UcodecProxy::activeBitmapFrame(qint64 positionUs)
{
    QMutexLocker lock(&m_bitmapMutex);
    int active = -1;
    for (int i = 0; i < m_bitmapFrames.size(); ++i) {
        if (m_bitmapFrames.at(i).ptsUs <= positionUs)
            active = i;
        else
            break;
    }
    if (active < 0)
        return QImage();

    const media::BitmapSubtitleFrame &frame = m_bitmapFrames.at(active);
    const bool expired = frame.endUs > 0 && positionUs >= frame.endUs;
    const QImage image = frame.image;
    // Keep the active frame and one predecessor; seeking resets the queue, so
    // older frames are not needed again.
    if (active > 1)
        m_bitmapFrames.remove(0, active - 1);
    return expired ? QImage() : image;
}

void UcodecProxy::resetBitmapSubtitles()
{
    QMutexLocker lock(&m_bitmapMutex);
    if (m_pgsDecoder)
        m_pgsDecoder->reset();
    if (m_dvbDecoder)
        m_dvbDecoder->reset();
    m_bitmapFrames.clear();
}

void UcodecProxy::trimBitmapSubtitles(qint64 targetUs)
{
    QMutexLocker lock(&m_bitmapMutex);
    if (m_pgsDecoder)
        m_pgsDecoder->reset();
    if (m_dvbDecoder)
        m_dvbDecoder->reset();
    // A display set issued before the seek target stays on screen until the
    // next one, so keep it instead of clearing the overlay on every seek.
    for (int i = m_bitmapFrames.size() - 1; i >= 0; --i) {
        if (m_bitmapFrames.at(i).ptsUs > targetUs)
            m_bitmapFrames.remove(i);
    }
}

void UcodecProxy::seedBitmapSubtitles(qint64 targetUs)
{
    if (targetUs <= 0 || !_file.isLocalFile() || !m_subVisible ||
        m_activeExternal >= 0 || m_subtitleStreamIndex < 0 ||
        !isBitmapSubtitleFormat(m_subInfo.subtitle.format)) {
        return;
    }

    // Display sets are sparse: a PCS issued before the seek point remains on
    // screen until the next one. Re-read a window of subtitle packets from a
    // second demuxer so the newly started playback has that state.
    const qint64 lookbackUs = 60 * 1000000LL;
    const qint64 scanFromUs = qMax<qint64>(0, targetUs - lookbackUs);

    auto runScan = [&](qint64 fromUs, bool rebuild) -> int {
        QString error;
        std::unique_ptr<media::MediaSource> scanner(
                media::createMediaSource(_file.toLocalFile(), &error));
        if (!scanner) {
            qCDebug(dmrUcodec) << "Bitmap subtitle seek scan unavailable:" << error;
            return -1;
        }
        scanner->selectStreams(-1, -1, m_subtitleStreamIndex);
        // A demuxer seek picks a video keyframe. At the start of the file that
        // can be after a subtitle packet, so only seek when scanning a later
        // window.
        if (fromUs > 0 && !scanner->seek(fromUs))
            return -1;
        if (rebuild) {
            QMutexLocker lock(&m_bitmapMutex);
            if (m_pgsDecoder)
                m_pgsDecoder->reset();
            if (m_dvbDecoder)
                m_dvbDecoder->reset();
            m_bitmapFrames.clear();
        }

        QElapsedTimer timer;
        timer.start();
        int subtitlePackets = 0;
        int scannedPackets = 0;
        while (timer.elapsed() < 2000 && scannedPackets++ < 200000) {
            media::Packet packet;
            if (!scanner->readPacket(packet))
                break;
            if (packet.stream != m_subtitleStreamIndex)
                continue;
            if (packet.pts > targetUs)
                break;
            ++subtitlePackets;
            handleSubtitlePacket(packet);

            // Only the most recent display sets can still be active at the
            // target; keep decoder memory bounded while scanning.
            QMutexLocker lock(&m_bitmapMutex);
            while (m_bitmapFrames.size() > 8)
                m_bitmapFrames.removeFirst();
        }
        return subtitlePackets;
    };

    int scanned = runScan(scanFromUs, false);
    if (scanned == 0 && scanFromUs > 0) {
        // No display set in the lookback window. PGS pages can stay up much
        // longer than that, so rebuild the state from the start of the file.
        scanned = runScan(0, true);
    }
    qCDebug(dmrUcodec) << "Seeded bitmap subtitles for" << targetUs / 1000000.0
                       << "s:" << scanned << "packets," << m_bitmapFrames.size() << "frames";
}

void UcodecProxy::updateSubtitleWidget(qint64 positionUs)
{
    if (!m_gl)
        return;
    const qint64 delayed = qMax<qint64>(0, positionUs + qint64(m_subDelaySecs * 1000000.0));

    if (m_subVisible && m_activeExternal >= 0 &&
        m_activeExternal < m_externalSubs.size() &&
        m_externalSubs.at(m_activeExternal).bitmap) {
        m_gl->setSubtitleCues({});
        m_gl->setSubtitleImage(
                m_externalSubs.at(m_activeExternal).bitmap->frameAt(delayed));
        return;
    }

    if (m_subVisible && m_activeExternal < 0 &&
        isBitmapSubtitleFormat(m_subInfo.subtitle.format)) {
        m_gl->setSubtitleCues({});
        m_gl->setSubtitleImage(activeBitmapFrame(delayed));
        return;
    }

    m_gl->setSubtitleImage(QImage());
    QVector<media::SubtitleCue> cues = activeSubtitles(delayed);
    for (media::SubtitleCue &cue : cues)
        cue.layout = cue.layoutAt(delayed);
    m_gl->setSubtitleCues(cues);
}

// ---------------------------------------------------------------------------
// Audio settings / tracks
// ---------------------------------------------------------------------------

void UcodecProxy::selectTrack(int id)
{
    if (_state == PlayState::Stopped || !m_source)
        return;
    if (id == m_audioStreamIndex)
        return;

    for (const media::StreamInfo &stream : m_streams) {
        if (stream.type != media::StreamInfo::Audio || stream.index != id)
            continue;
        if (!media::AudioDecoder::isSupported(stream.audio.codec)) {
            qCWarning(dmrUcodec) << "Audio codec not supported:" << media::codecName(stream.audio.codec);
            return;
        }
        m_audioStreamIndex = id;
        m_audioInfo = stream;
        reselectStreams();
        updateMovieInfo();
        emit aidChanged();
        emit tracksChanged();
        seekInternal(currentPositionUs(), m_pausedFlag.load());
        return;
    }
}

void UcodecProxy::changeSoundMode(SoundMode mode)
{
    m_soundMode = int(mode);
    applyAudioSettings();
}

int UcodecProxy::volume() const
{
    return m_volume.load();
}

bool UcodecProxy::muted() const
{
    return m_muted.load();
}

void UcodecProxy::applyAudioSettings()
{
    QMutexLocker lock(&m_mixerMutex);
    m_mixer.setSpeed(m_speed.load());
    m_mixer.setVolume(m_muted.load() ? 0 : m_volume.load());
    m_mixer.setSoundMode(static_cast<media::AudioMixer::SoundMode>(m_soundMode.load()));
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

void UcodecProxy::setVideoAspect(double r)
{
    m_aspect = r > 0.01 ? r : 0.0;
    if (m_gl)
        m_gl->setAspectRatio(m_aspect);
}

double UcodecProxy::videoAspect() const
{
    return m_aspect > 0.01 ? m_aspect : -1.0;
}

int UcodecProxy::videoRotation() const
{
    return m_userRotation;
}

void UcodecProxy::setVideoRotation(int degree)
{
    int rotation = ((degree % 360) + 360) % 360;
    if (rotation % 90 != 0)
        rotation = 0;
    const bool wasSideways = ((m_userRotation + m_containerRotation) % 180) != 0;
    m_userRotation = rotation;
    const bool isSideways = ((m_userRotation + m_containerRotation) % 180) != 0;
    if (m_gl) {
        m_gl->setRotation((m_userRotation + m_containerRotation) % 360);
        m_gl->setVideoSize(videoSize());
    }
    if (wasSideways != isSideways)
        emit videoSizeChanged();
}

// ---------------------------------------------------------------------------
// Playback control
// ---------------------------------------------------------------------------

void UcodecProxy::play()
{
    if (m_pausedFlag.load() && m_source) {
        pauseResume();
        return;
    }
    openMedia();
}

void UcodecProxy::pauseResume()
{
    if (_state == PlayState::Stopped || !m_source)
        return;

    const qint64 pos = currentPositionUs();
    if (!m_pausedFlag.load()) {
        m_pausedFlag = true;
        setState(PlayState::Paused);
        {
            QMutexLocker lock(&m_clockMutex);
            m_pausedPositionUs = pos;
            m_clockBaseUs = pos;
        }
        m_lastElapsedUs = pos;
        m_audioSyncUs = pos;
        {
            QMutexLocker lock(&m_audioOutputMutex);
            m_audioOutput.flush(pos);
        }
        emit elapsedChanged();
        qCDebug(dmrUcodec) << "Paused at" << pos / 1000000.0 << "s";
    } else {
        {
            QMutexLocker lock(&m_clockMutex);
            m_pausedPositionUs = pos;
            m_clockBaseUs = pos;
            m_clock.restart();
        }
        m_audioSyncUs = pos;
        m_audioStarted = false;
        m_lastElapsedUs = pos;
        m_pausedFlag = false;
        {
            QMutexLocker lock(&m_audioOutputMutex);
            m_audioOutput.reset(pos);
        }
        setState(PlayState::Playing);
        qCDebug(dmrUcodec) << "Resumed at" << pos / 1000000.0 << "s";
    }
}

void UcodecProxy::stop()
{
    const bool wasActive = (_state != PlayState::Stopped) || m_source;
    if (!wasActive)
        return;
    const bool stateChangedNeeded = (_state != PlayState::Stopped);

    // Preserve the position for user-initiated stops, and write 0 when the
    // item already reached EOF, before closeMedia() clears the clock.
    if (m_source)
        savePlaybackPosition();

    // Tear down before announcing Stopped: the playlist may start the next
    // item synchronously from the stateChanged slot.
    closeMedia();
    _state = PlayState::Stopped;
    if (stateChangedNeeded)
        emit stateChanged();
    emit elapsedChanged();
}

void UcodecProxy::seekForward(int secs)
{
    if (_state == PlayState::Stopped || !m_source)
        return;
    seekInternal(currentPositionUs() + qint64(secs) * 1000000LL, m_pausedFlag.load());
}

void UcodecProxy::seekBackward(int secs)
{
    if (_state == PlayState::Stopped || !m_source)
        return;
    seekInternal(currentPositionUs() - qint64(secs) * 1000000LL, m_pausedFlag.load());
}

void UcodecProxy::seekAbsolute(int pos)
{
    if (_state == PlayState::Stopped || !m_source)
        return;
    seekInternal(qint64(pos) * 1000000LL, m_pausedFlag.load());
}

void UcodecProxy::volumeUp()
{
    changeVolume(volume() + 10);
}

void UcodecProxy::volumeDown()
{
    changeVolume(volume() - 10);
}

void UcodecProxy::changeVolume(int value)
{
    const int vol = qBound(0, value, 100);
    if (m_volume.exchange(vol) == vol)
        return;
    applyAudioSettings();
    emit volumeChanged();
}

void UcodecProxy::toggleMute()
{
    setMute(!m_muted.load());
}

void UcodecProxy::setMute(bool mute)
{
    if (m_muted.exchange(mute) == mute)
        return;
    applyAudioSettings();
    emit muteChanged();
}

void UcodecProxy::nextFrame()
{
    if (_state == PlayState::Stopped || !m_source)
        return;
    if (!m_pausedFlag.load())
        pauseResume();
    m_pendingStep = 1;
    qCDebug(dmrUcodec) << "Frame step requested";
}

void UcodecProxy::previousFrame()
{
    if (_state == PlayState::Stopped || !m_source)
        return;
    if (!m_pausedFlag.load())
        pauseResume();

    if (m_frameHistory.size() >= 2) {
        m_frameHistory.pop_back();
        media::VideoFrame previous = m_frameHistory.back();
        m_frameHistory.pop_back();
        displayFrame(previous);
        const qint64 pos = previous.pts;
        {
            QMutexLocker lock(&m_clockMutex);
            m_pausedPositionUs = pos;
            m_clockBaseUs = pos;
            m_clock.restart();
        }
        m_lastElapsedUs = pos;
        m_audioSyncUs = pos;
        {
            QMutexLocker lock(&m_audioOutputMutex);
            m_audioOutput.flush(pos);
        }
        updateSubtitleWidget(pos);
        emit elapsedChanged();
    } else {
        const qint64 current = m_lastPresentedPts.load();
        const qint64 target = qMax<qint64>(0, current - 100000);
        seekInternal(target, true);
        m_presentAfterSeek = true;
    }
}

void UcodecProxy::makeCurrent()
{
    if (m_gl)
        m_gl->makeCurrent();
}

void UcodecProxy::changehwaccelMode(hwaccelMode mode)
{
    DecodeMode target = DecodeMode::AUTO;
    if (mode == hwaccelOpen)
        target = DecodeMode::HARDWARE;
    else if (mode == hwaccelClose)
        target = DecodeMode::SOFTWARE;
    setDecodeModel(QVariant(int(target)));
}

// ---------------------------------------------------------------------------
// Properties and screenshots
// ---------------------------------------------------------------------------

QVariant UcodecProxy::getProperty(const QString &name)
{
    if (name == QLatin1String("keep-open"))
        return true;
    if (name == QLatin1String("eof-reached"))
        return m_eofReached.load();
    if (name == QLatin1String("panscan"))
        return 0.0;
    if (name == QLatin1String("hwdec")) {
        const int mode = m_decodeMode.load();
        if (mode == DecodeMode::HARDWARE)
            return QStringLiteral("vaapi");
        if (mode == DecodeMode::SOFTWARE || mode == DecodeMode::CUSTOM)
            return QStringLiteral("no");
        return QStringLiteral("auto");
    }
    if (name == QLatin1String("pause-on-start"))
        return m_pauseOnStart.load();
    if (name == QLatin1String("video-rotate"))
        return m_userRotation;
    if (name == QLatin1String("video-aspect-override") || name == QLatin1String("video-aspect"))
        return videoAspect();
    if (name == QLatin1String("sub-delay"))
        return m_subDelaySecs;
    if (name == QLatin1String("sub-visibility"))
        return m_subVisible;
    if (name == QLatin1String("volume"))
        return volume();
    if (name == QLatin1String("mute"))
        return muted();
    if (name == QLatin1String("aid"))
        return aid();
    if (name == QLatin1String("sid"))
        return sid();
    if (name == QLatin1String("speed"))
        return m_speed.load();
    if (name == QLatin1String("duration"))
        return double(duration());
    if (name == QLatin1String("time-pos"))
        return double(elapsed());
    qCDebug(dmrUcodec) << "Unknown property read:" << name;
    return QVariant();
}

void UcodecProxy::setProperty(const QString &name, const QVariant &value)
{
    if (name == QLatin1String("pause-on-start")) {
        m_pauseOnStart = value.toBool();
        return;
    }
    if (name == QLatin1String("hwdec")) {
        const QString mode = value.toString().toLower();
        if (mode == QLatin1String("no") || mode == QLatin1String("software"))
            setDecodeModel(QVariant(int(DecodeMode::SOFTWARE)));
        else if (mode == QLatin1String("vaapi") || mode == QLatin1String("nvdec"))
            setDecodeModel(QVariant(int(DecodeMode::HARDWARE)));
        else if (mode == QLatin1String("auto") || mode == QLatin1String("yes"))
            setDecodeModel(QVariant(int(DecodeMode::AUTO)));
        return;
    }
    if (name == QLatin1String("video-rotate")) {
        setVideoRotation(value.toInt());
        return;
    }
    if (name == QLatin1String("video-aspect-override") || name == QLatin1String("video-aspect")) {
        setVideoAspect(value.toDouble());
        return;
    }
    if (name == QLatin1String("sub-delay")) {
        setSubDelay(value.toDouble());
        return;
    }
    if (name == QLatin1String("sub-visibility")) {
        m_subVisible = value.toBool();
        updateMovieInfo();
        updateSubtitleWidget(currentPositionUs());
        return;
    }
    if (name == QLatin1String("volume")) {
        changeVolume(value.toInt());
        return;
    }
    if (name == QLatin1String("mute")) {
        setMute(value.toBool());
        return;
    }
    if (name == QLatin1String("speed")) {
        setPlaySpeed(value.toDouble());
        return;
    }
    if (name == QLatin1String("sid")) {
        selectSubtitle(value.toInt());
        return;
    }
    if (name == QLatin1String("aid")) {
        selectTrack(value.toInt());
        return;
    }
    if (name == QLatin1String("pause")) {
        if (value.toBool() != m_pausedFlag.load())
            pauseResume();
        return;
    }
    // PlayerEngine sets a few mpv-only properties ("vo", "vd", ...). They are
    // meaningless here and safe to ignore.
    qCDebug(dmrUcodec) << "Ignoring property" << name << value;
}

QImage UcodecProxy::screenshotImage(bool withSubtitles)
{
    QImage image;
    if (m_currentFrame.isValid()) {
        const int rotation = (m_userRotation + m_containerRotation) % 360;
        image = media::videoFrameToImage(m_currentFrame, rotation);
    }
    if (!withSubtitles || !m_subVisible || image.isNull())
        return image;

    const qint64 pos = currentPositionUs() + qint64(m_subDelaySecs * 1000000.0);
    if (m_activeExternal >= 0 && m_activeExternal < m_externalSubs.size() &&
        m_externalSubs.at(m_activeExternal).bitmap) {
        const QImage bitmap = m_externalSubs.at(m_activeExternal).bitmap->frameAt(pos);
        if (!bitmap.isNull()) {
            QPainter painter(&image);
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            painter.drawImage(image.rect(), bitmap);
        }
        return image;
    }
    if (m_activeExternal < 0 && isBitmapSubtitleFormat(m_subInfo.subtitle.format)) {
        const QImage bitmap = activeBitmapFrame(pos);
        if (!bitmap.isNull()) {
            QPainter painter(&image);
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            painter.drawImage(image.rect(), bitmap);
        }
        return image;
    }

    QVector<media::SubtitleCue> cues = activeSubtitles(pos);
    if (cues.isEmpty())
        return image;

    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    QFont font(m_subFont.isEmpty() ? painter.font().family() : m_subFont);
    const int widgetHeight = m_gl ? qMax(1, m_gl->height()) : image.height();
    const int pixelSize = qMax(10, int(double(m_subFontSize) * image.height() / widgetHeight));
    font.setPixelSize(pixelSize);
    font.setBold(true);
    for (media::SubtitleCue &cue : cues) {
        cue.layout = cue.layoutAt(pos);
        UcodecGLWidget::paintCue(painter, cue, image.size(), font, Qt::white);
    }
    return image;
}

QImage UcodecProxy::takeScreenshot()
{
    return screenshotImage(true);
}

void UcodecProxy::burstScreenshot()
{
    if (m_bursting || _state == PlayState::Stopped || !m_source)
        return;

    const int dur = int(duration());
    if (dur < 35) {
        qCWarning(dmrUcodec) << "Video too short for burst screenshot:" << dur;
        emit notifyScreenshot(QImage(), 0);
        return;
    }

    m_burstSavedPosUs = currentPositionUs();
    if (!m_pausedFlag.load())
        pauseResume();

    const int segment = qMax(1, dur / 15);
    m_burstTargetsUs.clear();
    m_burstTargetsUs.reserve(15);
    for (int i = 0; i < 15; ++i) {
        int point = segment * i + QRandomGenerator::global()->bounded(segment + 1);
        if (point >= dur)
            point = dur - 5;
        point = qBound(1, point, qMax(1, dur - 1));
        m_burstTargetsUs.append(qint64(point) * 1000000LL);
    }

    m_burstIndex = 0;
    m_burstWaiting = false;
    m_burstLastFrame = media::VideoFrame();
    m_bursting = true;
    QTimer::singleShot(0, this, [this] { startBurstStep(); });
    qCInfo(dmrUcodec) << "Starting burst screenshots at" << m_burstTargetsUs;
}

void UcodecProxy::stopBurstScreenshot()
{
    if (!m_bursting && !m_burstWaiting)
        return;
    m_bursting = false;
    m_burstWaiting = false;
    if (m_source && _state != PlayState::Stopped)
        seekInternal(m_burstSavedPosUs, true);
}

void UcodecProxy::startBurstStep()
{
    if (!m_bursting)
        return;
    if (m_burstIndex >= m_burstTargetsUs.size()) {
        m_bursting = false;
        m_burstWaiting = false;
        if (m_source && _state != PlayState::Stopped)
            seekInternal(m_burstSavedPosUs, true);
        return;
    }

    m_burstTargetUs = m_burstTargetsUs[m_burstIndex];
    m_burstLastFrame = media::VideoFrame();
    m_burstWaitTimer.start();
    m_burstWaiting = true;
    seekInternal(m_burstTargetUs, true);
}

void UcodecProxy::processBurstTick()
{
    if (!m_burstWaiting)
        return;

    if (m_burstWaitTimer.elapsed() > 3000) {
        qCWarning(dmrUcodec) << "Burst screenshot timed out at" << m_burstTargetUs;
        m_burstWaiting = false;
        // A null image tells the UI to abort the burst; it will call
        // stopBurstScreenshot(), which restores the saved position.
        emit notifyScreenshot(QImage(), m_burstTargetUs / 1000000);
        return;
    }

    media::VideoFrame frame;
    bool haveFrame = false;
    while (m_frames && m_frames->tryPop(frame)) {
        if (frame.pts + 40000 < m_burstTargetUs) {
            m_burstLastFrame = frame;
            continue;
        }
        haveFrame = true;
        break;
    }
    if (!haveFrame && m_videoDone.load() && m_burstLastFrame.isValid()) {
        frame = m_burstLastFrame;
        haveFrame = true;
    }
    if (!haveFrame)
        return;

    displayFrame(frame);
    QImage image = screenshotImage(false);
    m_burstWaiting = false;
    ++m_burstIndex;
    qCDebug(dmrUcodec) << "Burst screenshot" << m_burstIndex << "at" << m_burstTargetUs;
    emit notifyScreenshot(image, m_burstTargetUs / 1000000);
    QTimer::singleShot(0, this, [this] { startBurstStep(); });
}

// ---------------------------------------------------------------------------
// Opening/closing media
// ---------------------------------------------------------------------------

void UcodecProxy::openMedia()
{
    closeMedia();

    if (!_file.isLocalFile()) {
        qCWarning(dmrUcodec) << "Only local files are supported:" << _file;
        emit sigMediaError();
        return;
    }

    const QString path = _file.toLocalFile();
    QString error;
    std::unique_ptr<media::MediaSource> source(media::createMediaSource(path, &error));
    if (!source) {
        qCWarning(dmrUcodec) << "Cannot open" << path << ":" << error;
        emit sigMediaError();
        return;
    }

    m_source = std::move(source);
    m_streams = m_source->streams();

    bool hasAnyVideo = false;
    for (const media::StreamInfo &stream : m_streams) {
        if (stream.type != media::StreamInfo::Video)
            continue;
        hasAnyVideo = true;
        if (media::isVideoCodec(stream.video.codec)) {
            m_videoStreamIndex = stream.index;
            m_videoInfo = stream;
            break;
        }
    }
    m_hasVideo = m_videoStreamIndex >= 0;
    if (hasAnyVideo && !m_hasVideo) {
        qCWarning(dmrUcodec) << "Unsupported video codec in" << path
                             << "(supported: H.264/HEVC/VP8/VP9/AV1)";
        m_source.reset();
        m_streams.clear();
        emit sigMediaError();
        return;
    }

    for (const media::StreamInfo &stream : m_streams) {
        if (stream.type != media::StreamInfo::Audio)
            continue;
        if (media::AudioDecoder::isSupported(stream.audio.codec)) {
            m_audioStreamIndex = stream.index;
            m_audioInfo = stream;
            break;
        }
        qCWarning(dmrUcodec) << "Unsupported audio codec:" << media::codecName(stream.audio.codec);
    }
    m_hasAudio = m_audioStreamIndex >= 0;

    for (const media::StreamInfo &stream : m_streams) {
        if (stream.type != media::StreamInfo::Subtitle)
            continue;
        if (!isSupportedSubtitleFormat(stream.subtitle.format))
            continue;
        m_subtitleStreamIndex = stream.index;
        m_subInfo = stream;
        break;
    }

    reselectStreams();

    m_durationUs = m_source->durationUs();
    m_videoWidth = m_videoInfo.video.width;
    m_videoHeight = m_videoInfo.video.height;
    m_videoHeaders.clear();
    if (m_hasVideo && !m_videoInfo.video.extradata.isEmpty()) {
        media::H26xParamSets params;
        if (m_videoInfo.video.codec == media::Codec::H264)
            media::parseAvcC(m_videoInfo.video.extradata, &params);
        else if (m_videoInfo.video.codec == media::Codec::HEVC)
            media::parseHvcC(m_videoInfo.video.extradata, &params);
        m_videoHeaders = params.annexB;
    }
    m_containerRotation = ((m_videoInfo.video.rotation % 360) + 360) % 360;
    m_userRotation = 0;
    m_bursting = false;
    m_burstWaiting = false;
    m_burstTargetsUs.clear();
    m_frameHistory.clear();
    m_currentFrame = media::VideoFrame();
    m_sid = m_subtitleStreamIndex;
    m_subVisible = m_subtitleStreamIndex >= 0;
    m_activeExternal = -1;
    m_externalSubs.clear();
    m_nextExternalId = kFirstExternalSubtitleId;
    m_subDelaySecs = 0.0;
    {
        QMutexLocker lock(&m_cueMutex);
        m_embeddedCues.clear();
    }

    if (m_gl) {
        m_gl->clearFrame();
        QSize displaySize(m_videoWidth.load(), m_videoHeight.load());
        const int rotation = (m_userRotation + m_containerRotation) % 360;
        if ((rotation == 90 || rotation == 270) && displaySize.isValid())
            displaySize.transpose();
        m_gl->setVideoSize(displaySize);
        m_gl->setRotation(rotation);
        m_gl->setAspectRatio(m_aspect);
        m_gl->setSubtitleCues({});
    }

    if (m_hasVideo && !createVideoDecoder()) {
        qCWarning(dmrUcodec) << "Failed to create video decoder for" << path;
        m_source.reset();
        m_streams.clear();
        m_hasVideo = false;
        emit sigMediaError();
        return;
    }

    recreateAudioDecoder();
    if (!m_hasAudio && m_audioStreamIndex >= 0) {
        qCWarning(dmrUcodec) << "Audio decoder unavailable for"
                             << media::codecName(m_audioInfo.audio.codec)
                             << "- continuing without audio";
    }
    if (!m_hasVideo && !m_hasAudio) {
        qCWarning(dmrUcodec) << "No decodable audio or video stream in" << path;
        closeMedia();
        emit sigMediaError();
        return;
    }
    if (m_hasAudio)
        m_audioOutput.open(48000, 2);
    applyAudioSettings();

    qint64 startUs = 0;
#ifndef _LIBDMR_
    if (Settings::get().isSet(Settings::ResumeFromLast)) {
        const QVariant saved = MovieConfiguration::get().getByUrl(_file, ConfigKnownKey::StartPos);
        if (saved.isValid())
            startUs = qint64(saved.toLongLong()) * 1000000LL;
    }
#endif
    startUs = clampPositionUs(startUs);
    if (startUs > 0 && !m_source->seek(startUs)) {
        qCWarning(dmrUcodec) << "Initial seek failed, starting at 0";
        startUs = 0;
    }
    seedBitmapSubtitles(startUs);

    {
        QMutexLocker lock(&m_clockMutex);
        m_clockBaseUs = startUs;
        m_pausedPositionUs = startUs;
        m_clock.start();
    }
    m_lastElapsedUs = startUs;
    m_lastPresentedPts = -1;
    m_audioSyncUs = startUs;
    m_audioStarted = false;
    m_audioOutput.reset(startUs);
    m_eofReached = false;
    m_fatalError = false;
    m_errorEmitted = false;
    m_allDone = false;
    m_stallLastUs = -1;
    m_lastEmittedElapsedUs = -1;
    m_presentAfterSeek = m_pauseOnStart.load();
    // Resume-from-last-position starts on a seeked demuxer; a fresh decoder
    // must still begin on a keyframe.
    m_waitKeyframeAfterSeek = startUs > 0;
    m_seekKeyWait = 0;
    m_pendingStep = 0;
    m_pausedFlag = m_pauseOnStart.load();

    updateMovieInfo();
    emit tracksChanged();
    emit sidChanged();
    emit aidChanged();

    startThreads();

    setState(m_pausedFlag.load() ? PlayState::Paused : PlayState::Playing);
    emit fileLoaded();
    emit videoSizeChanged();
    emit elapsedChanged();

    qCInfo(dmrUcodec) << "Playing" << path << m_source->formatName()
                      << "duration:" << duration() << "s"
                      << "video:" << m_videoStreamIndex << "audio:" << m_audioStreamIndex
                      << "subtitle:" << m_subtitleStreamIndex;

#ifndef _LIBDMR_
    QTimer::singleShot(200, this, &UcodecProxy::restoreExternalSubtitles);
#endif
}

void UcodecProxy::closeMedia()
{
    stopThreads();
    destroyVideoDecoder();

    delete m_audioDecoder;
    m_audioDecoder = nullptr;
    m_audioOutput.close();

    m_source.reset();
    m_streams.clear();
    m_videoInfo = media::StreamInfo();
    m_audioInfo = media::StreamInfo();
    m_subInfo = media::StreamInfo();
    m_videoStreamIndex = -1;
    m_audioStreamIndex = -1;
    m_subtitleStreamIndex = -1;
    m_hasVideo = false;
    m_hasAudio = false;

    {
        QMutexLocker lock(&m_cueMutex);
        m_embeddedCues.clear();
    }
    resetBitmapSubtitles();
    m_externalSubs.clear();
    m_activeExternal = -1;
    m_sid = -1;
    m_subVisible = false;
    m_subDelaySecs = 0.0;
    m_currentFrame = media::VideoFrame();
    m_frameHistory.clear();
    m_bursting = false;
    m_burstWaiting = false;
    m_burstTargetsUs.clear();
    if (m_gl) {
        m_gl->clearFrame();
        m_gl->setSubtitleCues({});
        m_gl->setSubtitleImage(QImage());
    }

    m_durationUs = 0;
    m_videoWidth = 0;
    m_videoHeight = 0;
    m_containerRotation = 0;
    m_userRotation = 0;
    m_eofReached = false;
    m_fatalError = false;
    m_audioStarted = false;
    m_pausedFlag = false;
    m_presentAfterSeek = false;
    m_pendingStep = 0;
    m_lastPresentedPts = -1;
    m_lastElapsedUs = 0;
    m_lastEmittedElapsedUs = -1;
    m_allDone = false;
    m_stallLastUs = -1;
    {
        QMutexLocker lock(&m_clockMutex);
        m_clockBaseUs = 0;
        m_pausedPositionUs = 0;
        m_clock.invalidate();
    }
    {
        QMutexLocker lock(&m_infoMutex);
        m_movieInfo = PlayingMovieInfo();
    }
}

void UcodecProxy::updateMovieInfo()
{
    PlayingMovieInfo info;
    for (const media::StreamInfo &stream : m_streams) {
        if (stream.type == media::StreamInfo::Audio) {
            AudioInfo audio;
            audio["type"] = QStringLiteral("audio");
            audio["id"] = stream.index;
            audio["lang"] = stream.language;
            audio["external"] = false;
            audio["external-filename"] = QString();
            audio["selected"] = (stream.index == m_audioStreamIndex);
            audio["title"] = trackTitle(stream, false);
            info.audios.append(audio);
        } else if (stream.type == media::StreamInfo::Subtitle) {
            if (!isSupportedSubtitleFormat(stream.subtitle.format))
                continue;
            SubtitleInfo subtitle;
            subtitle["type"] = QStringLiteral("sub");
            subtitle["id"] = stream.index;
            subtitle["lang"] = stream.language;
            subtitle["external"] = false;
            subtitle["external-filename"] = QString();
            subtitle["selected"] = (m_sid == stream.index && m_subtitleStreamIndex == stream.index);
            subtitle["title"] = trackTitle(stream, true);
            info.subs.append(subtitle);
        }
    }

    for (const ExternalSubtitle &sub : m_externalSubs) {
        SubtitleInfo subtitle;
        subtitle["type"] = QStringLiteral("sub");
        subtitle["id"] = sub.id;
        subtitle["lang"] = QString();
        subtitle["external"] = true;
        subtitle["external-filename"] = sub.path;
        subtitle["selected"] = (m_sid == sub.id);
        subtitle["title"] = sub.title;
        info.subs.append(subtitle);
    }

    QMutexLocker lock(&m_infoMutex);
    m_movieInfo = info;
}

void UcodecProxy::reselectStreams()
{
    if (!m_source)
        return;
    m_source->selectStreams(m_videoStreamIndex, m_audioStreamIndex, m_subtitleStreamIndex);
}

// ---------------------------------------------------------------------------
// Worker threads
// ---------------------------------------------------------------------------

bool UcodecProxy::createVideoDecoder()
{
    destroyVideoDecoder();
    if (!m_hasVideo)
        return true;

    ucodec_dec_config config;
    std::memset(&config, 0, sizeof(config));
    config.codec = media::codecName(m_videoInfo.video.codec);
    const int mode = m_decodeMode.load();
    config.prefer_hw = (mode == DecodeMode::AUTO || mode == DecodeMode::HARDWARE) ? 1 : 0;
    config.allow_sw_fallback = 1;
    config.max_consecutive_errors = 32;
    config.output = UCODEC_OUTPUT_RAM;

    ucodec_status status = ucodec_decoder_create(&config, &m_decoder);
    if (status != UCODEC_OK || !m_decoder) {
        qCWarning(dmrUcodec) << "ucodec_decoder_create failed:" << status;
        m_decoder = nullptr;
        return false;
    }
    ucodec_decoder_set_ram_cb(m_decoder, &UcodecProxy::ramFrameCallback, this);
    m_decoderPath = int(ucodec_decoder_get_path(m_decoder));
    // A seek can land after the in-band SPS/PPS, so feed the container's
    // parameter sets with the first packet of the new decoder session.
    m_needVideoHeaders = !m_videoHeaders.isEmpty();
    qCInfo(dmrUcodec) << "Video decoder:" << config.codec
                      << "path:" << int(ucodec_decoder_get_path(m_decoder))
                      << ucodec_decoder_get_path_reason(m_decoder);
    return true;
}

void UcodecProxy::destroyVideoDecoder()
{
    if (m_decoder) {
        ucodec_decoder_destroy(m_decoder);
        m_decoder = nullptr;
    }
}

void UcodecProxy::startThreads()
{
    stopThreads();

    m_abort = false;
    m_demuxDone = false;
    m_videoDone = !m_hasVideo;
    m_audioDone = !m_hasAudio;
    m_consecutiveDecodeErrors = 0;
    m_videoPacketsFed = 0;
    m_videoFramesDelivered = 0;
    m_invalidVideoFrames = 0;
    m_waitKeyframeAfterFallback = false;
    m_fallbackKeyWait = 0;
    m_rawDisplayPtsUs = -1;

    m_videoPackets.reset(new PacketQueue(kVideoPacketQueueSize));
    m_audioPackets.reset(new PacketQueue(kAudioPacketQueueSize));
    m_frames.reset(new FrameQueue(kFrameQueueSize));

    m_demuxThread = std::thread(&UcodecProxy::demuxLoop, this);
    if (m_hasVideo)
        m_videoThread = std::thread(&UcodecProxy::videoLoop, this);
    if (m_hasAudio)
        m_audioThread = std::thread(&UcodecProxy::audioLoop, this);
}

void UcodecProxy::stopThreads()
{
    m_abort = true;
    if (m_videoPackets)
        m_videoPackets->abort();
    if (m_audioPackets)
        m_audioPackets->abort();
    if (m_frames)
        m_frames->abort();

    if (m_demuxThread.joinable())
        m_demuxThread.join();
    if (m_videoThread.joinable())
        m_videoThread.join();
    if (m_audioThread.joinable())
        m_audioThread.join();

    m_videoPackets.reset();
    m_audioPackets.reset();
    m_frames.reset();
}

void UcodecProxy::demuxLoop()
{
    while (!m_abort.load()) {
        media::Packet packet;
        if (!m_source->readPacket(packet)) {
            if (!m_source->lastError().isEmpty())
                qCWarning(dmrUcodec) << "Demux error:" << m_source->lastError();
            break;
        }

        if (packet.stream == m_videoStreamIndex) {
            if (!m_hasVideo.load() || !m_videoPackets)
                continue;
            if (!m_videoPackets->push(packet))
                break;
        } else if (packet.stream == m_audioStreamIndex) {
            // A codec can look supported at compile time while the runtime
            // library is missing (or its extradata makes it fail to open).
            // Drop those packets instead of filling a queue nobody drains.
            if (!m_hasAudio.load() || !m_audioPackets)
                continue;
            if (!m_audioPackets->push(packet))
                break;
        } else if (packet.stream == m_subtitleStreamIndex) {
            handleSubtitlePacket(packet);
        }
    }
    m_demuxDone = true;
}

void UcodecProxy::videoLoop()
{
    while (!m_abort.load()) {
        if (m_pausedFlag.load() && m_frames && m_frames->size() >= 2) {
            QThread::msleep(10);
            continue;
        }

        media::Packet packet;
        if (!m_videoPackets->pop(packet, 100)) {
            if (m_demuxDone.load() && m_videoPackets->empty())
                break;
            continue;
        }
        if (packet.data.isEmpty())
            continue;

        // seekInternal() rebuilt the decoder for a new position. Do not feed
        // it anything until the demuxer hands over a keyframe: containers
        // that only index clusters (Matroska) may start mid-GOP, and a fresh
        // decoder cannot decode those frames.
        if (m_waitKeyframeAfterSeek.load()) {
            if (!packet.key && m_seekKeyWait < kSeekKeyWaitMax) {
                ++m_seekKeyWait;
                continue;
            }
            if (m_waitKeyframeAfterSeek.exchange(false))
                m_needVideoHeaders = !m_videoHeaders.isEmpty();
            m_seekKeyWait = 0;
        }

        // ucodec rebuilds a failed hardware session on its software engine
        // and expects the caller to resume on a keyframe; the software DPB
        // also needs the parameter sets back. Stay bounded in case a demuxer
        // does not flag keyframes reliably.
        if (m_waitKeyframeAfterFallback.load()) {
            if (!packet.key && m_fallbackKeyWait < kFallbackKeyWaitMax) {
                ++m_fallbackKeyWait;
                continue;
            }
            if (m_waitKeyframeAfterFallback.exchange(false))
                m_needVideoHeaders = !m_videoHeaders.isEmpty();
            m_fallbackKeyWait = 0;
        }

        // Raw streams: seed the display clock from the first packet (the
        // keyframe after a seek), then ignore packet timestamps in
        // onDecodedFrame.
        if (m_source && m_source->isRaw() && m_rawDisplayPtsUs < 0)
            m_rawDisplayPtsUs = packet.pts;

        QByteArray payload = packet.data;
        if (m_needVideoHeaders.exchange(false))
            payload = m_videoHeaders + payload;
        const int fed = m_videoPacketsFed.fetch_add(1) + 1;
        ucodec_status status = ucodec_decoder_decode(m_decoder,
                                                     reinterpret_cast<const uint8_t *>(payload.constData()),
                                                     payload.size(), packet.pts);
        if (status != UCODEC_OK) {
            // A path switch is ucodec's own recovery (consecutive-error or
            // density-window fallback): do not count that packet against the
            // player's abort budget, which is what made playback die exactly
            // when the library was about to recover.
            const int path = m_decoder ? int(ucodec_decoder_get_path(m_decoder))
                                       : int(UCODEC_PATH_SW);
            if (m_decoder && path != m_decoderPath.exchange(path)) {
                qCWarning(dmrUcodec) << "Video decoder switched to path" << path
                                     << ucodec_decoder_get_path_reason(m_decoder);
                m_consecutiveDecodeErrors = 0;
                m_waitKeyframeAfterFallback = true;
                m_fallbackKeyWait = 0;
            } else {
                const int errors = ++m_consecutiveDecodeErrors;
                if (errors == 1 || errors % 16 == 0)
                    qCWarning(dmrUcodec) << "Video decode error" << status << "count" << errors;
                if (errors >= 32) {
                    qCCritical(dmrUcodec) << "Too many video decode errors, aborting playback";
                    m_fatalError = true;
                    break;
                }
            }
        } else {
            m_consecutiveDecodeErrors = 0;
        }

        // A decoder can accept every packet and still deliver nothing (e.g.
        // a profile/chroma the software engine silently drops). Fail visibly
        // instead of playing black video under audio, and catch short clips
        // at EOF below.
        if (m_videoFramesDelivered.load() == 0 && fed >= kNoFramePacketLimit) {
            qCCritical(dmrUcodec) << "Video decoder produced no frames in the first"
                                  << fed << "packets (unsupported profile or bit depth?)";
            m_fatalError = true;
            break;
        }
    }

    if (!m_abort.load() && m_decoder && !m_fatalError.load())
        ucodec_decoder_flush(m_decoder);
    if (!m_abort.load() && !m_fatalError.load() && m_videoPacketsFed.load() > 0 &&
            m_videoFramesDelivered.load() == 0) {
        qCCritical(dmrUcodec) << "Video decoder produced no frames from"
                              << m_videoPacketsFed.load() << "packets; aborting playback";
        m_fatalError = true;
    }
    m_videoDone = true;
}

void UcodecProxy::audioLoop()
{
    while (!m_abort.load()) {
        if (m_pausedFlag.load()) {
            QThread::msleep(10);
            continue;
        }

        media::Packet packet;
        if (!m_audioPackets->pop(packet, 100)) {
            if (m_demuxDone.load() && m_audioPackets->empty())
                break;
            continue;
        }
        if (m_pausedFlag.load() || m_abort.load())
            continue;
        if (!m_audioDecoder)
            break;

        QByteArray pcm;
        int rate = 0;
        int channels = 0;
        if (!m_audioDecoder->decode(packet.data, pcm, &rate, &channels)) {
            qCWarning(dmrUcodec) << "Audio decode failed";
            continue;
        }
        if (pcm.isEmpty())
            continue;
        if (rate <= 0)
            rate = m_audioDecoder->sampleRate();
        if (channels <= 0)
            channels = m_audioDecoder->channels();
        if (rate <= 0 || channels <= 0)
            continue;

        const qint64 frames = pcm.size() / (qint64(sizeof(float)) * channels);
        qint64 durationUs = frames > 0 ? frames * 1000000LL / rate : packet.duration;
        if (durationUs <= 0)
            durationUs = packet.duration;
        const qint64 endUs = packet.pts + durationUs;
        if (endUs <= m_audioSyncUs.load())
            continue;

        QByteArray s16;
        {
            QMutexLocker lock(&m_mixerMutex);
            if (!m_mixer.process(pcm, rate, channels, s16,
                                 m_audioDecoder->channelOrder()))
                continue;
        }
        if (s16.isEmpty())
            continue;

        m_audioStarted = true;
        QMutexLocker lock(&m_audioOutputMutex);
        m_audioOutput.write(s16, endUs, m_speed.load());
    }
    m_audioDone = true;
}

void UcodecProxy::ramFrameCallback(const ucodec_frame *frame, void *user)
{
    static_cast<UcodecProxy *>(user)->onDecodedFrame(frame);
}

void UcodecProxy::onDecodedFrame(const ucodec_frame *frame)
{
    if (!frame || m_abort.load() || m_seeking.load() || !m_frames)
        return;
    media::VideoFrame videoFrame = media::videoFrameFromUcodec(
            frame, m_videoInfo.video.color, m_videoInfo.video.fullRange);
    if (videoFrame.isValid()) {
        if (m_source && m_source->isRaw() && m_rawDisplayPtsUs >= 0) {
            const double fps = m_videoInfo.video.fps > 1.0 &&
                               m_videoInfo.video.fps < 300.0
                    ? m_videoInfo.video.fps : 25.0;
            videoFrame.pts = m_rawDisplayPtsUs;
            m_rawDisplayPtsUs += qint64(1000000.0 / fps + 0.5);
        }
        m_frames->push(videoFrame);
        m_videoFramesDelivered.fetch_add(1);
    } else {
        // Unknown layout (UCODEC_FMT_NONE and friends): the decode itself
        // "succeeded" but the picture cannot be rendered. Counted so the
        // zero-frame watchdog can explain the black screen.
        const int invalid = m_invalidVideoFrames.fetch_add(1) + 1;
        if (invalid == 1 || invalid % 60 == 0)
            qCWarning(dmrUcodec) << "Dropped decoded frame with unsupported format"
                                 << int(frame->format) << "count" << invalid;
    }
}

// ---------------------------------------------------------------------------
// Clock, seeking and presentation
// ---------------------------------------------------------------------------

qint64 UcodecProxy::clampPositionUs(qint64 us) const
{
    if (us < 0)
        return 0;
    const qint64 durationUs = m_durationUs.load();
    if (durationUs > 0 && us > durationUs)
        return qMax<qint64>(0, durationUs - 100000);
    return us;
}

qint64 UcodecProxy::currentPositionUs() const
{
    if (_state == PlayState::Stopped)
        return 0;

    qint64 position = 0;
    if (m_pausedFlag.load()) {
        QMutexLocker lock(&m_clockMutex);
        position = m_pausedPositionUs;
    } else if (m_hasAudio && m_audioStarted.load()) {
        position = m_audioOutput.clockUs();
        if (position <= 0) {
            QMutexLocker lock(&m_clockMutex);
            position = m_clockBaseUs + qint64(double(m_clock.nsecsElapsed()) / 1000.0 * m_speed.load());
        }
    } else {
        QMutexLocker lock(&m_clockMutex);
        position = m_clockBaseUs + qint64(double(m_clock.nsecsElapsed()) / 1000.0 * m_speed.load());
    }

    const qint64 last = m_lastElapsedUs.load();
    if (position < last && last - position < 500000)
        position = last;
    return clampPositionUs(position);
}

void UcodecProxy::seekInternal(qint64 targetUs, bool keepPaused)
{
    if (!m_source)
        return;

    const bool wasPaused = m_pausedFlag.load() || keepPaused;
    targetUs = clampPositionUs(targetUs);

    m_seeking = true;
    stopThreads();
    trimBitmapSubtitles(targetUs);

    // A flushed ucodec decoder does not reliably resume on a new keyframe
    // (the software path reports UCODEC_ERR_SW_FAILED afterwards), so always
    // rebuild it for the new position.
    if (m_hasVideo && !createVideoDecoder()) {
        m_seeking = false;
        m_hasVideo = false;
        m_fatalError = true;
        return;
    }

    if (!m_source->seek(targetUs))
        qCWarning(dmrUcodec) << "Seek failed to" << targetUs / 1000000.0 << "s";
    seedBitmapSubtitles(targetUs);

    recreateAudioDecoder();
    {
        QMutexLocker lock(&m_mixerMutex);
        m_mixer.reset();
    }
    {
        QMutexLocker lock(&m_audioOutputMutex);
        m_audioOutput.reset(targetUs);
    }

    {
        QMutexLocker lock(&m_clockMutex);
        m_clockBaseUs = targetUs;
        m_pausedPositionUs = targetUs;
        m_clock.restart();
    }
    m_lastElapsedUs = targetUs;
    m_lastPresentedPts = -1;
    m_audioStarted = false;
    m_audioSyncUs = targetUs;
    m_eofReached = false;
    m_fatalError = false;
    m_allDone = false;
    m_stallLastUs = -1;
    m_presentAfterSeek = true;
    m_waitKeyframeAfterSeek = true;
    m_seekKeyWait = 0;
    m_pendingStep = 0;
    m_frameHistory.clear();
    m_pausedFlag = wasPaused;
    m_seeking = false;

    startThreads();
    setState(wasPaused ? PlayState::Paused : PlayState::Playing);
    emit elapsedChanged();
    qCDebug(dmrUcodec) << "Seeked to" << targetUs / 1000000.0 << "s";
}

void UcodecProxy::setState(PlayState state)
{
    if (_state == state)
        return;
    _state = state;
    if (m_gl)
        m_gl->setPlaying(state == PlayState::Playing);
    emit stateChanged();
}

void UcodecProxy::finishPlayback()
{
    const qint64 dur = m_durationUs.load();
    if (dur > 0) {
        QMutexLocker lock(&m_clockMutex);
        m_clockBaseUs = dur;
        m_pausedPositionUs = dur;
    }
    m_lastElapsedUs = dur > 0 ? dur : m_lastElapsedUs.load();
    m_audioSyncUs = m_lastElapsedUs.load();
    m_pausedFlag = false;
    m_eofReached = true;
    savePlaybackPosition();
    setState(PlayState::Stopped);
    emit elapsedChanged();
    qCInfo(dmrUcodec) << "Playback finished";
}

void UcodecProxy::displayFrame(const media::VideoFrame &frame)
{
    if (!frame.isValid())
        return;
    m_currentFrame = frame;
    m_lastPresentedPts = frame.pts;
    m_frameHistory.push_back(frame);
    while (int(m_frameHistory.size()) > kFrameHistorySize)
        m_frameHistory.pop_front();

    const bool sizeChanged = (frame.width != m_videoWidth.load() ||
                              frame.height != m_videoHeight.load());
    m_videoWidth = frame.width;
    m_videoHeight = frame.height;
    if (m_gl) {
        if (sizeChanged) {
            m_gl->setVideoSize(videoSize());
            emit videoSizeChanged();
        }
        m_gl->setFrame(frame);
    }
}

void UcodecProxy::presentPausedFrames()
{
    if (!m_frames)
        return;

    qint64 position = m_pausedPositionUs;

    if (m_presentAfterSeek) {
        media::VideoFrame frame;
        media::VideoFrame chosen;
        bool found = false;
        while (m_frames->tryPop(frame)) {
            if (frame.pts + 40000 < position) {
                chosen = frame;
                continue;
            }
            chosen = frame;
            found = true;
            break;
        }
        if (!found && m_videoDone.load() && chosen.isValid())
            found = true;
        if (found) {
            displayFrame(chosen);
            m_presentAfterSeek = false;
            m_lastElapsedUs = position;
            emit elapsedChanged();
        }
    }

    if (m_pendingStep > 0) {
        media::VideoFrame frame;
        const qint64 current = m_lastPresentedPts.load();
        while (m_frames->tryPop(frame)) {
            if (frame.pts <= current)
                continue;
            displayFrame(frame);
            m_pendingStep = 0;
            const qint64 pos = frame.pts;
            {
                QMutexLocker lock(&m_clockMutex);
                m_pausedPositionUs = pos;
                m_clockBaseUs = pos;
                m_clock.restart();
            }
            m_lastElapsedUs = pos;
            m_audioSyncUs = pos;
            {
                QMutexLocker lock(&m_audioOutputMutex);
                m_audioOutput.flush(pos);
            }
            emit elapsedChanged();
            break;
        }
    }
}

void UcodecProxy::onRenderTick()
{
    if (m_fatalError.load()) {
        if (!m_errorEmitted.exchange(true))
            emit sigMediaError();
        stop();
        return;
    }

    if (!m_source || _state == PlayState::Stopped)
        return;

    if (m_bursting) {
        processBurstTick();
        updateSubtitleWidget(currentPositionUs());
        return;
    }

    if (m_pausedFlag.load()) {
        presentPausedFrames();
        updateSubtitleWidget(m_pausedPositionUs);
        return;
    }

    const qint64 nowUs = currentPositionUs();
    m_presentAfterSeek = false;
    m_pendingStep = 0;
    if (m_frames) {
        media::VideoFrame frame;
        while (m_frames->peek(frame)) {
            if (frame.pts > nowUs + 15000)
                break;
            m_frames->tryPop(frame);
            if (nowUs - frame.pts > 300000 && m_lastPresentedPts.load() >= 0)
                continue;
            displayFrame(frame);
        }
    }

    const qint64 last = m_lastElapsedUs.load();
    if (nowUs > last)
        m_lastElapsedUs = nowUs;

    updateSubtitleWidget(nowUs);

    if (qAbs(nowUs - m_lastEmittedElapsedUs) >= 100000 ||
            (m_lastEmittedElapsedUs < 0 && nowUs > 0)) {
        m_lastEmittedElapsedUs = nowUs;
        emit elapsedChanged();
    }

    const bool allDone = m_demuxDone.load() && m_videoDone.load() &&
                         m_audioDone.load() && (!m_frames || m_frames->empty());
    const qint64 dur = m_durationUs.load();
    if (allDone) {
        if (!m_allDone) {
            m_allDone = true;
            m_stallLastUs = nowUs;
            m_stallTimer.start();
        } else if (nowUs != m_stallLastUs) {
            m_stallLastUs = nowUs;
            m_stallTimer.restart();
        }

        qint64 endUs = dur;
        if (m_hasAudio && m_audioStarted.load()) {
            const qint64 audioEnd = m_audioOutput.writtenEndUs();
            if (audioEnd > 0)
                endUs = endUs > 0 ? qMin(endUs, audioEnd) : audioEnd;
        }
        const bool timeReached = (endUs <= 0) || (nowUs >= endUs - 50000);
        if (timeReached || m_stallTimer.elapsed() > 2000)
            finishPlayback();
    } else {
        m_allDone = false;
    }
}

void UcodecProxy::recreateAudioDecoder()
{
    delete m_audioDecoder;
    m_audioDecoder = nullptr;

    if (!m_hasAudio || m_audioStreamIndex < 0 ||
            !media::AudioDecoder::isSupported(m_audioInfo.audio.codec)) {
        m_hasAudio = false;
        return;
    }

    m_audioDecoder = media::AudioDecoder::create(m_audioInfo.audio.codec);
    if (!m_audioDecoder) {
        m_hasAudio = false;
        return;
    }

    QString error;
    if (!m_audioDecoder->open(m_audioInfo.audio, &error)) {
        qCWarning(dmrUcodec) << "Failed to open audio decoder:"
                             << media::codecName(m_audioInfo.audio.codec) << error;
        delete m_audioDecoder;
        m_audioDecoder = nullptr;
        m_hasAudio = false;
    } else {
        qCInfo(dmrUcodec) << "Audio decoder:"
                          << media::codecName(m_audioInfo.audio.codec)
                          << m_audioDecoder->sampleRate() << "Hz"
                          << m_audioDecoder->channels() << "ch";
    }
}

void UcodecProxy::resizeEvent(QResizeEvent *event)
{
    Backend::resizeEvent(event);
}

void UcodecProxy::showEvent(QShowEvent *event)
{
    Backend::showEvent(event);
}

} // namespace dmr
