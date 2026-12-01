// Copyright (C) 2020 ~ 2021, Deepin Technology Co., Ltd. <support@deepin.org>
// SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _DMR_HWDEC_PROBE
#define _DMR_HWDEC_PROBE

#include <QtCore>

namespace dmr {

/**
 * @file 用于硬解探测的单例类（基于 libucodec）
 */
class HwdecProbe
{
public:
    /**
     * @brief 获取对象指针
     * @return 对象指针
     */
    static HwdecProbe& get();

    /**
     * @brief 判断文件是否可以用硬解播放
     * @param url 文件路径
     * @param hwList 可以使用的硬解名字List
     * @return 是返回true,否则返回false
     */
    bool isFileCanHwdec(const QUrl& url, QList<QString>& hwList);

private:
    HwdecProbe();

    static HwdecProbe m_probe;
};

}

#endif
