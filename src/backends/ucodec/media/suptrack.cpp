// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "suptrack.h"

#include <QFile>

#include <algorithm>

namespace dmr {
namespace media {

namespace {

inline int readBe16(const QByteArray &data, int pos)
{
    return (quint8(data.at(pos)) << 8) | quint8(data.at(pos + 1));
}

inline quint32 readBe32(const QByteArray &data, int pos)
{
    return (quint32(quint8(data.at(pos))) << 24) |
           (quint32(quint8(data.at(pos + 1))) << 16) |
           (quint32(quint8(data.at(pos + 2))) << 8) |
           quint32(quint8(data.at(pos + 3)));
}

} // namespace

bool SupTrack::load(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    m_data = file.readAll();
    m_sets.clear();
    m_decoder.reset();
    m_decodedIndex = -1;
    m_image = QImage();
    if (m_data.size() < 13)
        return false;

    int pos = 0;
    int setStart = -1;
    qint64 setPtsUs = -1;
    int epochStart = 0;
    while (pos + 13 <= m_data.size()) {
        if (quint8(m_data.at(pos)) != 'P' || quint8(m_data.at(pos + 1)) != 'G') {
            // Tolerate junk between segments; a following PCS starts cleanly.
            if (setStart >= 0) {
                m_sets.append({qMax<qint64>(0, setPtsUs), setStart,
                               pos - setStart, epochStart});
                setStart = -1;
                setPtsUs = -1;
            }
            ++pos;
            continue;
        }
        const int type = quint8(m_data.at(pos + 10));
        const int length = readBe16(m_data, pos + 11);
        const int end = pos + 13 + length;
        if (end > m_data.size())
            break;

        const quint32 pts90k = readBe32(m_data, pos + 2);
        const qint64 ptsUs = pts90k == 0xffffffffu
                ? -1 : qint64(pts90k) * 100 / 9;

        // A PCS begins a display set; an END segment closes it. Files that
        // omit END are closed at the next PCS instead.
        if (type == 0x16 || setStart < 0) {
            if (setStart >= 0) {
                m_sets.append({qMax<qint64>(0, setPtsUs), setStart,
                               pos - setStart, epochStart});
            }
            setStart = pos;
            setPtsUs = ptsUs;
            if (type == 0x16 && length > 7) {
                // Composition state bits: 0 = normal, 2/3 = epoch start.
                const int payload = pos + 13;
                if ((quint8(m_data.at(payload + 7)) >> 6) != 0)
                    epochStart = m_sets.size();
            }
        } else if (setPtsUs < 0 && ptsUs >= 0) {
            setPtsUs = ptsUs;
        }

        pos = end;
        if (type == 0x80) {
            m_sets.append({qMax<qint64>(0, setPtsUs), setStart,
                           pos - setStart, epochStart});
            setStart = -1;
            setPtsUs = -1;
        }
    }
    if (setStart >= 0) {
        m_sets.append({qMax<qint64>(0, setPtsUs), setStart,
                       int(m_data.size()) - setStart, epochStart});
    }
    return !m_sets.isEmpty();
}

QImage SupTrack::frameAt(qint64 positionUs)
{
    auto it = std::upper_bound(
            m_sets.cbegin(), m_sets.cend(), positionUs,
            [](qint64 value, const DisplaySet &set) { return value < set.ptsUs; });
    if (it == m_sets.cbegin())
        return QImage();
    const int index = int(it - m_sets.cbegin()) - 1;

    if (index < m_decodedIndex) {
        // Display sets only reference objects and palettes from their own
        // epoch, so replaying can start at the latest epoch boundary.
        const int restart = qBound(0, m_sets.at(index).epochStart, index);
        m_decoder.reset();
        m_decodedIndex = restart - 1;
        m_image = QImage();
    }
    for (int i = m_decodedIndex + 1; i <= index; ++i) {
        const DisplaySet &set = m_sets.at(i);
        const QVector<BitmapSubtitleFrame> frames = m_decoder.feed(
                m_data.mid(set.offset, set.length), set.ptsUs);
        for (const BitmapSubtitleFrame &frame : frames)
            m_image = frame.image;
        m_decodedIndex = i;
    }
    return m_image;
}

} // namespace media
} // namespace dmr
