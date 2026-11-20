// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_BYTES_H
#define DMR_MEDIA_BYTES_H

#include <QByteArray>
#include <QFile>
#include <QtEndian>
#include <cstring>

namespace dmr {
namespace media {

// Bounds-checked big/little endian reader over an in-memory buffer.
class BufferReader
{
public:
    BufferReader() = default;
    explicit BufferReader(const QByteArray &data, qint64 pos = 0, qint64 limit = -1)
        : m_data(data), m_pos(pos), m_limit(limit < 0 ? data.size() : qMin<qint64>(limit, data.size()))
    {
    }

    bool ok() const { return m_ok; }
    qint64 pos() const { return m_pos; }
    qint64 limit() const { return m_limit; }
    qint64 remaining() const { return m_limit - m_pos; }
    const QByteArray &data() const { return m_data; }

    bool seek(qint64 p)
    {
        if (p < 0 || p > m_limit) {
            m_ok = false;
            return false;
        }
        m_pos = p;
        return true;
    }

    bool skip(qint64 n)
    {
        if (n < 0 || m_pos + n > m_limit) {
            m_ok = false;
            return false;
        }
        m_pos += n;
        return true;
    }

    quint8 u8()
    {
        if (m_pos + 1 > m_limit) {
            m_ok = false;
            return 0;
        }
        return static_cast<quint8>(m_data.at(static_cast<int>(m_pos++)));
    }

    quint16 u16()
    {
        if (m_pos + 2 > m_limit) {
            m_ok = false;
            return 0;
        }
        const uchar *p = reinterpret_cast<const uchar *>(m_data.constData()) + m_pos;
        m_pos += 2;
        return quint16((quint16(p[0]) << 8) | p[1]);
    }

    quint32 u24()
    {
        if (m_pos + 3 > m_limit) {
            m_ok = false;
            return 0;
        }
        const uchar *p = reinterpret_cast<const uchar *>(m_data.constData()) + m_pos;
        m_pos += 3;
        return (quint32(p[0]) << 16) | (quint32(p[1]) << 8) | quint32(p[2]);
    }

    quint32 u32()
    {
        if (m_pos + 4 > m_limit) {
            m_ok = false;
            return 0;
        }
        const uchar *p = reinterpret_cast<const uchar *>(m_data.constData()) + m_pos;
        m_pos += 4;
        return (quint32(p[0]) << 24) | (quint32(p[1]) << 16) |
               (quint32(p[2]) << 8) | quint32(p[3]);
    }

    quint64 u64()
    {
        if (m_pos + 8 > m_limit) {
            m_ok = false;
            return 0;
        }
        const uchar *p = reinterpret_cast<const uchar *>(m_data.constData()) + m_pos;
        m_pos += 8;
        quint64 v = 0;
        for (int i = 0; i < 8; ++i)
            v = (v << 8) | quint64(p[i]);
        return v;
    }

    quint16 le16()
    {
        quint16 v = 0;
        if (m_pos + 2 > m_limit) {
            m_ok = false;
            return 0;
        }
        std::memcpy(&v, m_data.constData() + m_pos, 2);
        m_pos += 2;
        return qFromLittleEndian(v);
    }

    quint32 le32()
    {
        quint32 v = 0;
        if (m_pos + 4 > m_limit) {
            m_ok = false;
            return 0;
        }
        std::memcpy(&v, m_data.constData() + m_pos, 4);
        m_pos += 4;
        return qFromLittleEndian(v);
    }

    quint64 le64()
    {
        quint64 v = 0;
        if (m_pos + 8 > m_limit) {
            m_ok = false;
            return 0;
        }
        std::memcpy(&v, m_data.constData() + m_pos, 8);
        m_pos += 8;
        return qFromLittleEndian(v);
    }

    quint32 fourcc()
    {
        if (m_pos + 4 > m_limit) {
            m_ok = false;
            return 0;
        }
        const uchar *p = reinterpret_cast<const uchar *>(m_data.constData()) + m_pos;
        m_pos += 4;
        return (quint32(p[0]) << 24) | (quint32(p[1]) << 16) | (quint32(p[2]) << 8) | quint32(p[3]);
    }

    QByteArray bytes(int n)
    {
        if (n < 0 || m_pos + n > m_limit) {
            m_ok = false;
            return QByteArray();
        }
        QByteArray out = m_data.mid(static_cast<int>(m_pos), n);
        m_pos += n;
        return out;
    }

    QByteArray remainingBytes()
    {
        return bytes(static_cast<int>(qMin<qint64>(remaining(), 1 << 30)));
    }

    // Convenience for box walking: current position, then skip n bytes.
    bool skipZeros(qint64 n)
    {
        return skip(n);
    }

private:
    QByteArray m_data;
    qint64 m_pos = 0;
    qint64 m_limit = 0;
    bool m_ok = true;
};

// Random access file reader. Keeps no cache: callers read whole headers /
// clusters, which is what all demuxers here do.
class FileReader
{
public:
    bool open(const QString &path)
    {
        m_file.setFileName(path);
        if (!m_file.open(QIODevice::ReadOnly)) {
            m_error = m_file.errorString();
            return false;
        }
        m_size = m_file.size();
        return true;
    }

    void close() { m_file.close(); }
    bool isOpen() const { return m_file.isOpen(); }
    qint64 size() const { return m_size; }
    QString errorString() const { return m_error; }

    QByteArray readAt(qint64 pos, qint64 n)
    {
        if (pos < 0 || n <= 0 || pos >= m_size)
            return QByteArray();
        n = qMin(n, m_size - pos);
        if (!m_file.seek(pos))
            return QByteArray();
        return m_file.read(n);
    }

    bool readAt(qint64 pos, void *dst, qint64 n)
    {
        if (pos < 0 || n < 0 || pos + n > m_size)
            return false;
        if (!m_file.seek(pos))
            return false;
        return m_file.read(static_cast<char *>(dst), n) == n;
    }

private:
    QFile m_file;
    qint64 m_size = 0;
    QString m_error;
};

// MSB-first bit reader over an RBSP buffer (emulation prevention removed).
class BitReader
{
public:
    BitReader(const uchar *data, int size) : m_data(data), m_size(size) {}
    BitReader(const QByteArray &data)
        : m_data(reinterpret_cast<const uchar *>(data.constData())), m_size(data.size())
    {
    }

    bool ok() const { return m_ok; }
    int bitsLeft() const { return m_size * 8 - m_bitPos; }
    int bitPos() const { return m_bitPos; }

    bool u1()
    {
        if (m_bitPos >= m_size * 8) {
            m_ok = false;
            return false;
        }
        bool v = (m_data[m_bitPos >> 3] >> (7 - (m_bitPos & 7))) & 1;
        ++m_bitPos;
        return v;
    }

    quint32 u(int n)
    {
        if (n < 0 || n > 32 || m_bitPos + n > m_size * 8) {
            m_ok = false;
            return 0;
        }
        quint32 v = 0;
        for (int i = 0; i < n; ++i)
            v = (v << 1) | (u1() ? 1u : 0u);
        return v;
    }

    void skipBits(int n)
    {
        if (n < 0 || m_bitPos + n > m_size * 8) {
            m_ok = false;
            return;
        }
        m_bitPos += n;
    }

    // Unsigned Exp-Golomb.
    quint32 ue()
    {
        int zeros = 0;
        while (m_ok && zeros < 32 && !u1())
            ++zeros;
        if (!m_ok || zeros >= 32) {
            m_ok = false;
            return 0;
        }
        quint32 v = 0;
        for (int i = 0; i < zeros; ++i)
            v = (v << 1) | (u1() ? 1u : 0u);
        return (1u << zeros) - 1 + v;
    }

    // Signed Exp-Golomb.
    qint32 se()
    {
        quint32 v = ue();
        if (v & 1)
            return static_cast<qint32>((v + 1) >> 1);
        return -static_cast<qint32>(v >> 1);
    }

private:
    const uchar *m_data = nullptr;
    int m_size = 0;
    int m_bitPos = 0;
    bool m_ok = true;
};

// Remove H.264/HEVC emulation prevention bytes (0x000003 -> 0x0000).
inline QByteArray rbspFromNal(const QByteArray &nal)
{
    QByteArray out;
    out.reserve(nal.size());
    const uchar *p = reinterpret_cast<const uchar *>(nal.constData());
    int zeros = 0;
    for (int i = 0; i < nal.size(); ++i) {
        uchar b = p[i];
        if (zeros >= 2 && b == 0x03) {
            // Skip emulation prevention byte; a following 0x00-0x03 is data.
            if (i + 1 < nal.size() && p[i + 1] <= 0x03) {
                zeros = 0;
                continue;
            }
        }
        out.append(static_cast<char>(b));
        zeros = (b == 0x00) ? zeros + 1 : 0;
    }
    return out;
}

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_BYTES_H
