// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "splash_window.h"
#include "ddlog.h"

#include <QGraphicsDropShadowEffect>
#include <QGuiApplication>
#include <QIcon>
#include <QLabel>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>

namespace dmr {

namespace {
constexpr int kIconSize = 130;
constexpr int kShadowMargin = 56;
}

SplashWindow::SplashWindow(QWidget *parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::SplashScreen | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    // The shadow and the icon's rounded shape need per-pixel alpha. Without a
    // compositor the alpha falls back to black, which keeps the icon readable.
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setFocusPolicy(Qt::NoFocus);
    setObjectName("SplashWindow");

    const qreal dpr = QGuiApplication::primaryScreen()
            ? QGuiApplication::primaryScreen()->devicePixelRatio()
            : 1.0;
    const int pixelSize = qRound(kIconSize * dpr);

    QPixmap iconPixmap = QIcon::fromTheme("deepin-movie").pixmap(QSize(kIconSize, kIconSize), dpr);
    if (iconPixmap.isNull() && qApp)
        iconPixmap = qApp->windowIcon().pixmap(QSize(kIconSize, kIconSize), dpr);
    if (iconPixmap.isNull())
        iconPixmap = QPixmap(":/resources/icons/dark/init-splash.svg");
    if (!iconPixmap.isNull()) {
        if (iconPixmap.width() != pixelSize || iconPixmap.height() != pixelSize) {
            iconPixmap = iconPixmap.scaled(pixelSize, pixelSize,
                                           Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        iconPixmap.setDevicePixelRatio(dpr);
    }

    m_iconLabel = new QLabel(this);
    m_iconLabel->setPixmap(iconPixmap);
    m_iconLabel->setFixedSize(kIconSize, kIconSize);
    m_iconLabel->setAlignment(Qt::AlignCenter);
    m_iconLabel->setAttribute(Qt::WA_TransparentForMouseEvents);

    // A soft drop shadow separates the icon from the wallpaper and matches the
    // icon's own subtle shadow instead of looking flat.
    auto *shadow = new QGraphicsDropShadowEffect(m_iconLabel);
    shadow->setBlurRadius(46);
    shadow->setOffset(0, 10);
    shadow->setColor(QColor(0, 0, 0, 170));
    m_iconLabel->setGraphicsEffect(shadow);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(kShadowMargin, kShadowMargin, kShadowMargin, kShadowMargin);
    layout->setSpacing(0);
    layout->addWidget(m_iconLabel, 0, Qt::AlignCenter);

    setFixedSize(kIconSize + kShadowMargin * 2, kIconSize + kShadowMargin * 2);
    qCInfo(appMovie) << "Splash window created";
}

void SplashWindow::finish(QWidget *mainWindow)
{
    if (m_closed)
        return;
    if (!mainWindow) {
        closeSplash();
        return;
    }

    m_mainWindow = mainWindow;
    mainWindow->installEventFilter(this);

    // Safety net: never leave the splash on screen if the main window fails
    // to paint (for example, it is hidden by the window manager).
    QTimer::singleShot(3000, this, [this]() {
        closeSplash();
    });
    qCInfo(appMovie) << "Splash waiting for main window paint";
}

bool SplashWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_mainWindow && event->type() == QEvent::Paint) {
        closeSplash();
        return false;
    }
    return QWidget::eventFilter(watched, event);
}

void SplashWindow::closeSplash()
{
    if (m_closed)
        return;

    m_closed = true;
    if (m_mainWindow) {
        m_mainWindow->removeEventFilter(this);
        m_mainWindow = nullptr;
    }
    qCInfo(appMovie) << "Splash closed";
    close();
}

} // namespace dmr
