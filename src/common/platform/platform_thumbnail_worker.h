// SPDX-FileCopyrightText: 2022 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _DMR_Platform_THUMBNAIL_WORKER_H
#define _DMR_Platform_THUMBNAIL_WORKER_H

#include <QtWidgets>
#include <atomic>
#include <mutex>

namespace dmr {

class PlayerEngine;

class Platform_ThumbnailWorker: public QThread
{
    Q_OBJECT
public:
    ~Platform_ThumbnailWorker();
    static Platform_ThumbnailWorker &get();
    // expected size for ui
    static QSize thumbSize()
    {
        return {178, 101};
    }
    bool isThumbGenerated(const QUrl &url, int secs);
    QPixmap getThumb(const QUrl &url, int secs);
    void stop()
    {
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
        _quit.store(1);
#else
        _quit.storeRelaxed(1);
#endif
        quit();
    }
    void setPlayerEngine(PlayerEngine *pPlayerEngline);
public slots:
    void requestThumb(const QUrl &url, int secs);

signals:
    void thumbGenerated(const QUrl &url, int secs);

private:
    QList<QPair<QUrl, int>> _wq;
    QHash<QUrl, QMap<int, QPixmap>> _cache;
    QAtomicInt _quit{0};
    qint64 _cacheSize {0};
    PlayerEngine *_engine {nullptr};

    Platform_ThumbnailWorker();
    void run() override;
    void runSingle(QPair<QUrl, int> w);
    QPixmap genThumb(const QUrl &url, int secs);

private:
    static std::atomic<Platform_ThumbnailWorker *> m_instance;
    static QMutex m_instLock;
    static QMutex m_thumbLock;
    static QWaitCondition m_cond;
};

}

#endif /* ifndef _DMR_Platform_THUMBNAIL_WORKER_H */
