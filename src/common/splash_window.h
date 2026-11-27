// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_SPLASH_WINDOW_H
#define DMR_SPLASH_WINDOW_H

#include <QWidget>

class QLabel;

namespace dmr {

/**
 * @brief 启动占位窗
 *
 * 在主窗口构造完成前先显示应用图标，避免冷启动时长时间没有任何界面反馈。
 * 主窗口第一次绘制后自动关闭。
 */
class SplashWindow : public QWidget
{
    Q_OBJECT

public:
    explicit SplashWindow(QWidget *parent = nullptr);

    /**
     * @brief finish 在主窗口首次绘制后关闭占位窗
     * @param mainWindow 主窗口，需在 show() 之前调用
     */
    void finish(QWidget *mainWindow);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void closeSplash();

    QLabel *m_iconLabel {nullptr};
    QWidget *m_mainWindow {nullptr};
    bool m_closed {false};
};

} // namespace dmr

#endif // DMR_SPLASH_WINDOW_H
