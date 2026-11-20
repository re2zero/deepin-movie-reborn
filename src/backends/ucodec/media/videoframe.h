// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_VIDEO_FRAME_H
#define DMR_MEDIA_VIDEO_FRAME_H

#include "mediatypes.h"

#include <QByteArray>
#include <QImage>

extern "C" {
#include <ucodec/ucodec.h>
}

namespace dmr {
namespace media {

// Tightly packed planar frame (YUV420P/YUV422P) or BGRA.
struct VideoFrame {
    int width = 0;
    int height = 0;
    int chromaWidth = 0;
    int chromaHeight = 0;
    int format = UCODEC_FMT_NONE;
    QByteArray y;
    QByteArray u;
    QByteArray v;
    qint64 pts = 0;
    ColorSpace color = ColorSpace::BT709;
    bool fullRange = false;

    bool isValid() const
    {
        return width > 0 && height > 0 && !y.isEmpty() &&
               (format == UCODEC_FMT_BGRA || (!u.isEmpty() && !v.isEmpty()));
    }
};

// Copies (and, for NV12/NV16, de-interleaves) a ucodec RAM frame. Buffers
// returned by ucodec are only valid during the callback.
VideoFrame videoFrameFromUcodec(const ucodec_frame *frame, ColorSpace color, bool fullRange);

// CPU conversion for screenshots and thumbnails.
QImage videoFrameToImage(const VideoFrame &frame, int rotation = 0);

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_VIDEO_FRAME_H
