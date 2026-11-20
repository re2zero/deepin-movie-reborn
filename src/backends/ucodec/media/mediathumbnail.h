// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_THUMBNAIL_H
#define DMR_MEDIA_THUMBNAIL_H

#include <QImage>
#include <QSize>
#include <QString>

namespace dmr {
namespace media {

// Decodes a single frame near positionUs using libucodec (software path) and
// returns it as a QImage. Returns a null image when the file cannot be opened
// or does not contain a supported H.264/HEVC video stream. If targetSize is
// valid the result is scaled with KeepAspectRatioByExpanding.
QImage generateThumbnail(const QString &path, qint64 positionUs,
                         const QSize &targetSize = QSize());

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_THUMBNAIL_H
