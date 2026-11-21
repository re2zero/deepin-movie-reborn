// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_THUMBNAIL_H
#define DMR_MEDIA_THUMBNAIL_H

#include <QImage>
#include <QSize>
#include <QString>
#include <memory>

namespace dmr {
namespace media {

class MediaSource;

// Reuses one opened demuxer across a burst of thumbnail requests. Opening and
// indexing a large file is often more expensive than decoding one frame, so
// filmstrip generation should keep a Thumbnailer alive for all its cells.
class Thumbnailer
{
public:
    explicit Thumbnailer(const QString &path);
    ~Thumbnailer();

    Thumbnailer(const Thumbnailer &) = delete;
    Thumbnailer &operator=(const Thumbnailer &) = delete;

    QImage frameAt(qint64 positionUs, const QSize &targetSize = QSize());
    bool isValid() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// Decodes a single frame near positionUs using libucodec (software path) and
// returns it as a QImage. Returns a null image when the file cannot be opened
// or does not contain a supported H.264/HEVC video stream. If targetSize is
// valid the result is scaled with KeepAspectRatioByExpanding.
QImage generateThumbnail(const QString &path, qint64 positionUs,
                         const QSize &targetSize = QSize());

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_THUMBNAIL_H
