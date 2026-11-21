// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_SUPTRACK_H
#define DMR_MEDIA_SUPTRACK_H

#include "pgsdecoder.h"

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QVector>

namespace dmr {
namespace media {

// Random access to a standalone ".sup"/PGS subtitle file. Display set
// boundaries are indexed up front, but images are decoded on demand and only
// the active display set is kept in memory. Backward seeks restart decoding
// at the latest epoch start, which keeps display sets self-contained.
class SupTrack
{
public:
    bool load(const QString &path);

    // Image shown at positionUs; null when there is no active display set or
    // the active display set is a clear screen.
    QImage frameAt(qint64 positionUs);

    int displaySetCount() const { return m_sets.size(); }

private:
    struct DisplaySet {
        qint64 ptsUs = 0;
        int offset = 0;
        int length = 0;
        int epochStart = 0;
    };

    QByteArray m_data;
    QVector<DisplaySet> m_sets;
    PgsDecoder m_decoder;
    int m_decodedIndex = -1;
    QImage m_image;
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_SUPTRACK_H
