// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "videoframe.h"

#include <QTransform>
#include <cstring>

namespace dmr {
namespace media {

namespace {

void copyPlane(const quint8 *src, int stride, int width, int height, QByteArray &dst)
{
    if (!src || width <= 0 || height <= 0)
        return;
    dst.resize(width * height);
    char *out = dst.data();
    for (int row = 0; row < height; ++row) {
        std::memcpy(out + row * width, src + row * stride, size_t(width));
    }
}

// 16-bit planar -> 8-bit planar. `shift` maps the stored word onto the
// high 8 bits (2 for yuv420p10le's low-bit samples, 8 for P010's
// left-aligned 10-bit samples).
void copyPlane16(const quint8 *src, int stride, int width, int height, int shift,
                 QByteArray &dst)
{
    if (!src || width <= 0 || height <= 0)
        return;
    dst.resize(width * height);
    char *out = dst.data();
    for (int row = 0; row < height; ++row) {
        const quint8 *line = src + row * stride;
        char *o = out + row * width;
        for (int x = 0; x < width; ++x) {
            quint16 v = 0;
            std::memcpy(&v, line + x * 2, sizeof(v));
            o[x] = char(v >> shift);
        }
    }
}

// P010 chroma: interleaved U/V 16-bit words, top 10 bits significant.
void splitUv16(const quint8 *src, int stride, int width, int height,
               QByteArray &u, QByteArray &v)
{
    if (!src || width <= 0 || height <= 0)
        return;
    u.resize(width * height);
    v.resize(width * height);
    char *pu = u.data();
    char *pv = v.data();
    for (int row = 0; row < height; ++row) {
        const quint8 *line = src + row * stride;
        for (int x = 0; x < width; ++x) {
            quint16 uu = 0, vv = 0;
            std::memcpy(&uu, line + x * 4, sizeof(uu));
            std::memcpy(&vv, line + x * 4 + 2, sizeof(vv));
            pu[row * width + x] = char(uu >> 8);
            pv[row * width + x] = char(vv >> 8);
        }
    }
}

void splitUv(const quint8 *src, int stride, int width, int height, QByteArray &u,
             QByteArray &v)
{
    if (!src || width <= 0 || height <= 0)
        return;
    const int pairs = (width + 1) / 2;
    u.resize(pairs * height);
    v.resize(pairs * height);
    char *pu = u.data();
    char *pv = v.data();
    for (int row = 0; row < height; ++row) {
        const quint8 *line = src + row * stride;
        for (int x = 0; x < pairs; ++x) {
            pu[row * pairs + x] = char(line[x * 2]);
            pv[row * pairs + x] = char(x * 2 + 1 < width ? line[x * 2 + 1] : 128);
        }
    }
}

inline quint8 clamp8(int v)
{
    return quint8(v < 0 ? 0 : (v > 255 ? 255 : v));
}

} // namespace

VideoFrame videoFrameFromUcodec(const ucodec_frame *frame, ColorSpace color, bool fullRange)
{
    VideoFrame out;
    if (!frame || frame->width <= 0 || frame->height <= 0)
        return out;
    out.width = frame->width;
    out.height = frame->height;
    out.format = frame->format;
    out.pts = frame->pts;
    out.color = color;
    out.fullRange = fullRange;

    switch (frame->format) {
    case UCODEC_FMT_YUV420P:
        out.chromaWidth = (frame->width + 1) / 2;
        out.chromaHeight = (frame->height + 1) / 2;
        copyPlane(frame->data[0], frame->linesize[0], frame->width, frame->height, out.y);
        copyPlane(frame->data[1], frame->linesize[1], out.chromaWidth, out.chromaHeight, out.u);
        copyPlane(frame->data[2], frame->linesize[2], out.chromaWidth, out.chromaHeight, out.v);
        break;
    case UCODEC_FMT_NV12:
        out.chromaWidth = (frame->width + 1) / 2;
        out.chromaHeight = (frame->height + 1) / 2;
        copyPlane(frame->data[0], frame->linesize[0], frame->width, frame->height, out.y);
        splitUv(frame->data[1], frame->linesize[1], frame->width, out.chromaHeight, out.u, out.v);
        out.format = UCODEC_FMT_YUV420P;
        break;
    case UCODEC_FMT_YUV422P:
        out.chromaWidth = (frame->width + 1) / 2;
        out.chromaHeight = frame->height;
        copyPlane(frame->data[0], frame->linesize[0], frame->width, frame->height, out.y);
        copyPlane(frame->data[1], frame->linesize[1], out.chromaWidth, out.chromaHeight, out.u);
        copyPlane(frame->data[2], frame->linesize[2], out.chromaWidth, out.chromaHeight, out.v);
        break;
    case UCODEC_FMT_NV16:
        out.chromaWidth = (frame->width + 1) / 2;
        out.chromaHeight = frame->height;
        copyPlane(frame->data[0], frame->linesize[0], frame->width, frame->height, out.y);
        splitUv(frame->data[1], frame->linesize[1], frame->width, out.chromaHeight, out.u, out.v);
        out.format = UCODEC_FMT_YUV422P;
        break;
    case UCODEC_FMT_P010:
        // 10-bit VAAPI delivery: Y + interleaved UV, top 10 bits. The GL
        // renderer and screenshot path are 8-bit; downconvert by keeping
        // the high 8 bits (word >> 8). Range/colorspace still come from
        // the container, so limited/full and BT.2020 remain correct.
        out.chromaWidth = (frame->width + 1) / 2;
        out.chromaHeight = (frame->height + 1) / 2;
        copyPlane16(frame->data[0], frame->linesize[0], frame->width, frame->height,
                    8, out.y);
        splitUv16(frame->data[1], frame->linesize[1], out.chromaWidth, out.chromaHeight,
                  out.u, out.v);
        out.format = UCODEC_FMT_YUV420P;
        break;
    case UCODEC_FMT_YUV420P10:
        // Software 10-bit delivery (yuv420p10le): three planar 16-bit
        // planes with the sample in the low bits; >> 2 gives the 8-bit
        // display value.
        out.chromaWidth = (frame->width + 1) / 2;
        out.chromaHeight = (frame->height + 1) / 2;
        copyPlane16(frame->data[0], frame->linesize[0], frame->width, frame->height,
                    2, out.y);
        copyPlane16(frame->data[1], frame->linesize[1], out.chromaWidth, out.chromaHeight,
                    2, out.u);
        copyPlane16(frame->data[2], frame->linesize[2], out.chromaWidth, out.chromaHeight,
                    2, out.v);
        out.format = UCODEC_FMT_YUV420P;
        break;
    case UCODEC_FMT_BGRA:
        out.format = UCODEC_FMT_BGRA;
        copyPlane(frame->data[0], frame->linesize[0], frame->width * 4, frame->height, out.y);
        break;
    default:
        return VideoFrame();
    }
    return out;
}

QImage videoFrameToImage(const VideoFrame &frame, int rotation)
{
    if (!frame.isValid())
        return QImage();

    QImage image;
    if (frame.format == UCODEC_FMT_BGRA) {
        image = QImage(frame.width, frame.height, QImage::Format_RGB32);
        for (int row = 0; row < frame.height; ++row) {
            const uchar *src = reinterpret_cast<const uchar *>(frame.y.constData()) + row * frame.width * 4;
            QRgb *dst = reinterpret_cast<QRgb *>(image.scanLine(row));
            for (int x = 0; x < frame.width; ++x) {
                const uchar b = src[x * 4];
                const uchar g = src[x * 4 + 1];
                const uchar r = src[x * 4 + 2];
                dst[x] = qRgb(r, g, b);
            }
        }
        if (rotation)
            image = image.transformed(QTransform().rotate(rotation));
        return image;
    }

    image = QImage(frame.width, frame.height, QImage::Format_RGB32);
    const bool limited = !frame.fullRange;
    const double yScale = limited ? 1.1643835616 : 1.0;
    const double uScale = limited ? 1.1383928571 : 1.0;
    const double vScale = uScale;
    const double yBlack = limited ? 16.0 : 0.0;

    double kr = 0.299, kb = 0.114;
    if (frame.color == ColorSpace::BT709) {
        kr = 0.2126;
        kb = 0.0722;
    } else if (frame.color == ColorSpace::BT2020) {
        kr = 0.2627;
        kb = 0.0593;
    }
    const double kg = 1.0 - kr - kb;
    const double rv = 2.0 * (1.0 - kr);
    const double bu = 2.0 * (1.0 - kb);
    const double gu = -2.0 * kb * (1.0 - kb) / kg;
    const double gv = -2.0 * kr * (1.0 - kr) / kg;

    const int cw = frame.chromaWidth;
    const int ch = frame.chromaHeight;
    const uchar *yp = reinterpret_cast<const uchar *>(frame.y.constData());
    const uchar *up = reinterpret_cast<const uchar *>(frame.u.constData());
    const uchar *vp = reinterpret_cast<const uchar *>(frame.v.constData());
    for (int row = 0; row < frame.height; ++row) {
        QRgb *dst = reinterpret_cast<QRgb *>(image.scanLine(row));
        const uchar *yline = yp + row * frame.width;
        const uchar *uline = up + (ch > 0 ? (row * ch / frame.height) : 0) * cw;
        const uchar *vline = vp + (ch > 0 ? (row * ch / frame.height) : 0) * cw;
        for (int x = 0; x < frame.width; ++x) {
            const double yy = (double(yline[x]) - yBlack) * yScale;
            const int cx = cw > 0 ? (x * cw / frame.width) : 0;
            const double uu = (double(uline[cx]) - 128.0) * uScale;
            const double vv = (double(vline[cx]) - 128.0) * vScale;
            const int r = int(yy + rv * vv + 0.5);
            const int g = int(yy + gu * uu + gv * vv + 0.5);
            const int b = int(yy + bu * uu + 0.5);
            dst[x] = qRgb(clamp8(r), clamp8(g), clamp8(b));
        }
    }
    if (rotation)
        image = image.transformed(QTransform().rotate(rotation));
    return image;
}

} // namespace media
} // namespace dmr
