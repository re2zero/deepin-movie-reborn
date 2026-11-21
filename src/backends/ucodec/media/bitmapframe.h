// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_BITMAPFRAME_H
#define DMR_MEDIA_BITMAPFRAME_H

#include <QImage>

namespace dmr {
namespace media {

// One bitmap subtitle display set (PGS or DVB). image is the full presentation
// canvas in ARGB32 and is null when the display set clears the screen.
struct BitmapSubtitleFrame {
    qint64 ptsUs = 0;
    // Display end time. 0 means "until the next display set"; DVB pages use
    // their page_time_out here.
    qint64 endUs = 0;
    int canvasWidth = 0;
    int canvasHeight = 0;
    QImage image;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_BITMAPFRAME_H
