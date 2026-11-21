// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audiodecoder.h"

#include <QLibrary>
#include <QMutex>
#include <QMutexLocker>
#include <QVector>
#include <QtEndian>
#include <cstring>

// Vendored public headers (BSD / LGPL / GPL-2+); the libraries themselves are
// loaded at runtime with QLibrary, so no link-time dependency is introduced.
#include <neaacdec.h>
#include <mpg123.h>
#include <FLAC/stream_decoder.h>
#include <vorbis/codec.h>
#include <ogg/ogg.h>
#include <a52dec/a52.h>

namespace dmr {
namespace media {

namespace {

class SharedLib
{
public:
    bool open(const QStringList &names)
    {
        for (const QString &name : names) {
            m_lib.setFileName(name);
            if (m_lib.load())
                return true;
        }
        return false;
    }

    template <typename T>
    T sym(const char *name)
    {
        return reinterpret_cast<T>(m_lib.resolve(name));
    }

    bool isLoaded() const { return m_lib.isLoaded(); }

private:
    QLibrary m_lib;
};

void appendFloat(QByteArray &out, const float *src, int count)
{
    if (count <= 0)
        return;
    const int offset = out.size();
    out.resize(offset + count * int(sizeof(float)));
    std::memcpy(out.data() + offset, src, size_t(count) * sizeof(float));
}

void appendS16(QByteArray &out, const qint16 *src, int count)
{
    if (count <= 0)
        return;
    const int offset = out.size();
    out.resize(offset + count * int(sizeof(float)));
    float *dst = reinterpret_cast<float *>(out.data() + offset);
    for (int i = 0; i < count; ++i)
        dst[i] = float(src[i]) / 32768.0f;
}

void appendS16BE(QByteArray &out, const uchar *src, int count)
{
    if (count <= 0)
        return;
    const int offset = out.size();
    out.resize(offset + count * int(sizeof(float)));
    float *dst = reinterpret_cast<float *>(out.data() + offset);
    for (int i = 0; i < count; ++i) {
        qint16 v = qint16((quint16(src[i * 2]) << 8) | src[i * 2 + 1]);
        dst[i] = float(v) / 32768.0f;
    }
}

float alawToFloat(quint8 a)
{
    a ^= 0x55;
    int t = (a & 0x0f) << 4;
    int seg = (a & 0x70) >> 4;
    if (seg == 0)
        t += 8;
    else if (seg == 1)
        t += 0x108;
    else
        t = (t + 0x108) << (seg - 1);
    return float(a & 0x80 ? t : -t) / 32768.0f;
}

float mulawToFloat(quint8 u)
{
    u = ~u;
    int t = ((u & 0x0f) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return float(u & 0x80 ? (0x84 - t) : (t - 0x84)) / 32768.0f;
}

// ---------------------------------------------------------------- PCM

class PcmDecoder : public AudioDecoder
{
public:
    bool open(const AudioInfo &info, QString *error) override
    {
        m_codec = info.codec;
        m_rate = info.sampleRate;
        m_channels = info.channels > 0 ? info.channels : 2;
        if (m_rate <= 0) {
            if (error)
                *error = QStringLiteral("PCM stream has no sample rate");
            return false;
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        const uchar *p = reinterpret_cast<const uchar *>(packet.constData());
        const int size = packet.size();
        if (size <= 0)
            return true;
        switch (m_codec) {
        case Codec::PCM_S16LE: {
            int n = size / 2;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i)
                d[i] = float(qint16(quint16(p[i * 2]) | (quint16(p[i * 2 + 1]) << 8))) / 32768.0f;
            break;
        }
        case Codec::PCM_S16BE:
            appendS16BE(pcm, p, size / 2);
            break;
        case Codec::PCM_U16LE: {
            int n = size / 2;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i) {
                quint16 v = quint16(quint16(p[i * 2]) | (quint16(p[i * 2 + 1]) << 8));
                d[i] = (float(v) - 32768.0f) / 32768.0f;
            }
            break;
        }
        case Codec::PCM_U16BE: {
            int n = size / 2;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i) {
                quint16 v = quint16((quint16(p[i * 2]) << 8) | p[i * 2 + 1]);
                d[i] = (float(v) - 32768.0f) / 32768.0f;
            }
            break;
        }
        case Codec::PCM_U8: {
            const int offset = pcm.size();
            pcm.resize(offset + size * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < size; ++i)
                d[i] = (float(p[i]) - 128.0f) / 128.0f;
            break;
        }
        case Codec::PCM_S8: {
            const int offset = pcm.size();
            pcm.resize(offset + size * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < size; ++i)
                d[i] = float(qint8(p[i])) / 128.0f;
            break;
        }
        case Codec::PCM_S24LE: {
            int n = size / 3;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i) {
                qint32 v = qint32(quint32(p[i * 3]) | (quint32(p[i * 3 + 1]) << 8) |
                                  (quint32(p[i * 3 + 2]) << 16));
                if (v & 0x800000)
                    v |= qint32(0xff000000);
                d[i] = float(v) / 8388608.0f;
            }
            break;
        }
        case Codec::PCM_S24BE: {
            int n = size / 3;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i) {
                qint32 v = qint32((quint32(p[i * 3]) << 16) | (quint32(p[i * 3 + 1]) << 8) |
                                  quint32(p[i * 3 + 2]));
                if (v & 0x800000)
                    v |= qint32(0xff000000);
                d[i] = float(v) / 8388608.0f;
            }
            break;
        }
        case Codec::PCM_S32LE:
        case Codec::PCM_S32BE: {
            int n = size / 4;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i) {
                quint32 raw;
                if (m_codec == Codec::PCM_S32LE)
                    raw = qFromLittleEndian<quint32>(p + i * 4);
                else
                    raw = qFromBigEndian<quint32>(p + i * 4);
                d[i] = float(qint32(raw)) / 2147483648.0f;
            }
            break;
        }
        case Codec::PCM_F32LE:
        case Codec::PCM_F32BE: {
            int n = size / 4;
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < n; ++i) {
                quint32 raw;
                if (m_codec == Codec::PCM_F32LE)
                    raw = qFromLittleEndian<quint32>(p + i * 4);
                else
                    raw = qFromBigEndian<quint32>(p + i * 4);
                std::memcpy(&d[i], &raw, 4);
            }
            break;
        }
        case Codec::PCM_ALAW: {
            const int offset = pcm.size();
            pcm.resize(offset + size * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < size; ++i)
                d[i] = alawToFloat(p[i]);
            break;
        }
        case Codec::PCM_MULAW: {
            const int offset = pcm.size();
            pcm.resize(offset + size * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (int i = 0; i < size; ++i)
                d[i] = mulawToFloat(p[i]);
            break;
        }
        default:
            return false;
        }
        *rate = m_rate;
        *channels = m_channels;
        return true;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }

private:
    Codec m_codec = Codec::PCM_S16LE;
    int m_rate = 0;
    int m_channels = 2;
};

// ---------------------------------------------------------------- AAC (faad2)

class AacDecoder : public AudioDecoder
{
public:
    ~AacDecoder() override
    {
        if (m_handle && m_close)
            m_close(m_handle);
    }

    bool open(const AudioInfo &info, QString *error) override
    {
        m_extra = info.extradata;
        m_rate = info.sampleRate;
        m_channels = info.channels;
        if (!m_lib.open({QStringLiteral("libfaad.so.2"), QStringLiteral("libfaad.so"),
                         QStringLiteral("libfaad_drm.so.2")})) {
            if (error)
                *error = QStringLiteral("libfaad.so.2 not found");
            return false;
        }
        m_open = m_lib.sym<NeAACDecHandle (*)()>("NeAACDecOpen");
        m_init = m_lib.sym<char (*)(NeAACDecHandle, unsigned char *, unsigned long,
                                    unsigned long *, unsigned char *)>("NeAACDecInit");
        m_init2 = m_lib.sym<char (*)(NeAACDecHandle, unsigned char *, unsigned long,
                                     unsigned long *, unsigned char *)>("NeAACDecInit2");
        m_decode = m_lib.sym<void *(*)(NeAACDecHandle, NeAACDecFrameInfo *,
                                       unsigned char *, unsigned long)>("NeAACDecDecode");
        m_close = m_lib.sym<char (*)(NeAACDecHandle)>("NeAACDecClose");
        if (!m_open || !m_init || !m_decode || !m_close) {
            if (error)
                *error = QStringLiteral("faad2 symbols missing");
            return false;
        }
        m_handle = m_open();
        if (!m_handle) {
            if (error)
                *error = QStringLiteral("faad2 decoder allocation failed");
            return false;
        }
        if (!m_extra.isEmpty()) {
            unsigned long rate = 0;
            unsigned char channels = 0;
            if (m_init2 && m_init2(m_handle,
                                   reinterpret_cast<unsigned char *>(m_extra.data()),
                                   static_cast<unsigned long>(m_extra.size()),
                                   &rate, &channels) >= 0) {
                m_inited = true;
                if (rate)
                    m_rate = int(rate);
                if (channels)
                    m_channels = int(channels);
            }
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        if (!m_handle || packet.isEmpty()) {
            *rate = m_rate;
            *channels = m_channels;
            return true;
        }
        int offset = 0;
        if (!m_inited) {
            unsigned long r = 0;
            unsigned char ch = 0;
            int used = m_init(m_handle,
                              reinterpret_cast<unsigned char *>(const_cast<char *>(packet.constData())),
                              static_cast<unsigned long>(packet.size()), &r, &ch);
            if (used < 0) {
                *rate = m_rate;
                *channels = m_channels;
                return false;
            }
            m_inited = true;
            if (r)
                m_rate = int(r);
            if (ch)
                m_channels = int(ch);
            offset = used;
        }
        while (offset < packet.size()) {
            NeAACDecFrameInfo info;
            std::memset(&info, 0, sizeof(info));
            void *samples = m_decode(m_handle, &info,
                                     reinterpret_cast<unsigned char *>(
                                             const_cast<char *>(packet.constData()) + offset),
                                     static_cast<unsigned long>(packet.size() - offset));
            if (info.bytesconsumed == 0)
                break;
            offset += int(info.bytesconsumed);
            if (!samples || info.error > 0)
                continue;
            if (info.samplerate > 0)
                m_rate = int(info.samplerate);
            if (info.channels > 0) {
                m_channels = int(info.channels);
                buildOrder(info.channel_position, m_channels);
            }
            if (info.samples > 0 && m_channels > 0)
                appendS16(pcm, reinterpret_cast<const qint16 *>(samples), int(info.samples));
        }
        *rate = m_rate;
        *channels = m_channels;
        return true;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }
    const int *channelOrder() const override { return m_hasOrder ? m_order : nullptr; }

private:
    // MPEG-4 channel position codes reported by faad2.
    enum {
        PosFrontCenter = 1,
        PosFrontLeft = 2,
        PosFrontRight = 3,
        PosFrontLeftOfCenter = 4,  // faad2 uses these for the 7.1 side pair
        PosFrontRightOfCenter = 5,
        PosBackLeft = 6,
        PosBackRight = 7,
        PosBackCenter = 8,
        PosLfe = 9,
        PosSideLeft = 10,
        PosSideRight = 11,
    };

    void buildOrder(const unsigned char *positions, int channels)
    {
        m_hasOrder = false;
        if (!positions || channels < 1 || channels > 8)
            return;

        int fl = -1, fr = -1, fc = -1, lfe = -1;
        int bl = -1, br = -1, sl = -1, sr = -1, bc = -1;
        for (int i = 0; i < channels; ++i) {
            switch (positions[i]) {
            case PosFrontLeft: fl = i; break;
            case PosFrontRight: fr = i; break;
            case PosFrontCenter: fc = i; break;
            case PosFrontLeftOfCenter: sl = i; break;
            case PosFrontRightOfCenter: sr = i; break;
            case PosLfe: lfe = i; break;
            case PosBackLeft: bl = i; break;
            case PosBackRight: br = i; break;
            case PosSideLeft: sl = i; break;
            case PosSideRight: sr = i; break;
            case PosBackCenter: bc = i; break;
            default: break;
            }
        }
        if (fl < 0 && fr < 0 && fc < 0 && lfe < 0 && bl < 0 && br < 0 &&
                sl < 0 && sr < 0 && bc < 0) {
            return; // unknown layout: keep the native order
        }

        int order[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
        switch (channels) {
        case 1:
            order[0] = fc;
            break;
        case 2:
            order[0] = fl;
            order[1] = fr;
            break;
        case 3:
            order[0] = fl;
            order[1] = fr;
            order[2] = fc;
            break;
        case 4:
            order[0] = fl;
            order[1] = fr;
            order[2] = bl >= 0 ? bl : bc;
            order[3] = br >= 0 ? br : bc;
            break;
        case 5:
            order[0] = fl;
            order[1] = fr;
            order[2] = fc;
            order[3] = bl;
            order[4] = br;
            break;
        case 6:
            order[0] = fl;
            order[1] = fr;
            order[2] = fc;
            order[3] = lfe;
            order[4] = bl;
            order[5] = br;
            break;
        case 7:
            order[0] = fl;
            order[1] = fr;
            order[2] = fc;
            order[3] = lfe;
            order[4] = bc;
            order[5] = sl;
            order[6] = sr;
            break;
        default:
            order[0] = fl;
            order[1] = fr;
            order[2] = fc;
            order[3] = lfe;
            order[4] = bl;
            order[5] = br;
            order[6] = sl;
            order[7] = sr;
            break;
        }
        for (int i = 0; i < channels; ++i)
            m_order[i] = order[i];
        m_hasOrder = true;
    }

    SharedLib m_lib;
    NeAACDecHandle m_handle = nullptr;
    NeAACDecHandle (*m_open)() = nullptr;
    char (*m_init)(NeAACDecHandle, unsigned char *, unsigned long, unsigned long *,
                   unsigned char *) = nullptr;
    char (*m_init2)(NeAACDecHandle, unsigned char *, unsigned long, unsigned long *,
                    unsigned char *) = nullptr;
    void *(*m_decode)(NeAACDecHandle, NeAACDecFrameInfo *, unsigned char *,
                      unsigned long) = nullptr;
    char (*m_close)(NeAACDecHandle) = nullptr;
    QByteArray m_extra;
    bool m_inited = false;
    int m_rate = 0;
    int m_channels = 0;
    int m_order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    bool m_hasOrder = false;
};

// ---------------------------------------------------------------- MP3 / MPEG audio

class Mpg123Decoder : public AudioDecoder
{
public:
    ~Mpg123Decoder() override
    {
        if (m_handle && m_delete)
            m_delete(m_handle);
    }

    bool open(const AudioInfo &info, QString *error) override
    {
        m_rate = info.sampleRate;
        m_channels = info.channels;
        if (!m_lib.open({QStringLiteral("libmpg123.so.0"), QStringLiteral("libmpg123.so")})) {
            if (error)
                *error = QStringLiteral("libmpg123.so.0 not found");
            return false;
        }
        m_globalInit = m_lib.sym<int (*)()>("mpg123_init");
        m_globalExit = m_lib.sym<void (*)()>("mpg123_exit");
        m_new = m_lib.sym<void *(*)(const char *, int *)>("mpg123_new");
        m_delete = m_lib.sym<void (*)(void *)>("mpg123_delete");
        m_openFeed = m_lib.sym<int (*)(void *)>("mpg123_open_feed");
        m_feed = m_lib.sym<int (*)(void *, const unsigned char *, size_t)>("mpg123_feed");
        m_decodeFrame = m_lib.sym<int (*)(void *, off_t *, unsigned char **, size_t *)>(
                "mpg123_decode_frame");
        m_getFormat = m_lib.sym<int (*)(void *, long *, int *, int *)>("mpg123_getformat");
        m_formatNone = m_lib.sym<int (*)(void *)>("mpg123_format_none");
        m_format = m_lib.sym<int (*)(void *, long, int, int)>("mpg123_format");
        if (!m_new || !m_delete || !m_openFeed || !m_feed || !m_decodeFrame ||
            !m_getFormat) {
            if (error)
                *error = QStringLiteral("libmpg123 symbols missing");
            return false;
        }
        {
            static QMutex initLock;
            static bool initialized = false;
            QMutexLocker lock(&initLock);
            if (!initialized) {
                if (m_globalInit)
                    m_globalInit();
                initialized = true;
            }
        }

        int err = 0;
        m_handle = m_new(nullptr, &err);
        if (!m_handle) {
            if (error)
                *error = QStringLiteral("mpg123_new failed (%1)").arg(err);
            return false;
        }
        if (m_formatNone)
            m_formatNone(m_handle);
        if (m_format) {
            const long rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000,
                                  44100, 48000};
            for (long r : rates)
                m_format(m_handle, r, MPG123_MONO | MPG123_STEREO, MPG123_ENC_FLOAT_32);
        }
        if (m_openFeed(m_handle) != 0) {
            if (error)
                *error = QStringLiteral("mpg123_open_feed failed");
            return false;
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        if (!m_handle || packet.isEmpty()) {
            *rate = m_rate;
            *channels = m_channels;
            return true;
        }
        if (m_feed(m_handle, reinterpret_cast<const unsigned char *>(packet.constData()),
                   size_t(packet.size())) != MPG123_OK) {
            *rate = m_rate;
            *channels = m_channels;
            return false;
        }
        for (;;) {
            off_t num = 0;
            unsigned char *audio = nullptr;
            size_t bytes = 0;
            int ret = m_decodeFrame(m_handle, &num, &audio, &bytes);
            if (ret == MPG123_NEW_FORMAT || ret == MPG123_OK) {
                if (m_getFormat) {
                    long r = 0;
                    int ch = 0;
                    int enc = 0;
                    if (m_getFormat(m_handle, &r, &ch, &enc) == MPG123_OK) {
                        if (r > 0)
                            m_rate = int(r);
                        if (ch > 0)
                            m_channels = int(ch);
                        m_encoding = enc;
                    }
                }
                if (ret == MPG123_NEW_FORMAT)
                    continue;
                if (audio && bytes > 0)
                    appendMpg123(pcm, audio, bytes);
                continue;
            }
            break;
        }
        *rate = m_rate;
        *channels = m_channels;
        return true;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }

private:
    void appendMpg123(QByteArray &pcm, const unsigned char *audio, size_t bytes)
    {
        if (m_encoding & MPG123_ENC_FLOAT_32) {
            appendFloat(pcm, reinterpret_cast<const float *>(audio), int(bytes / sizeof(float)));
        } else if (m_encoding & MPG123_ENC_SIGNED_16) {
            appendS16(pcm, reinterpret_cast<const qint16 *>(audio), int(bytes / 2));
        } else if (m_encoding & MPG123_ENC_SIGNED_32) {
            int n = int(bytes / 4);
            const int offset = pcm.size();
            pcm.resize(offset + n * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            const qint32 *src = reinterpret_cast<const qint32 *>(audio);
            for (int i = 0; i < n; ++i)
                d[i] = float(src[i]) / 2147483648.0f;
        } else if (m_encoding & MPG123_ENC_UNSIGNED_8) {
            const int offset = pcm.size();
            pcm.resize(offset + int(bytes) * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (size_t i = 0; i < bytes; ++i)
                d[i] = (float(audio[i]) - 128.0f) / 128.0f;
        } else if (m_encoding & MPG123_ENC_SIGNED_8) {
            const int offset = pcm.size();
            pcm.resize(offset + int(bytes) * int(sizeof(float)));
            float *d = reinterpret_cast<float *>(pcm.data() + offset);
            for (size_t i = 0; i < bytes; ++i)
                d[i] = float(qint8(audio[i])) / 128.0f;
        }
    }

    SharedLib m_lib;
    void *m_handle = nullptr;
    int (*m_globalInit)() = nullptr;
    void (*m_globalExit)() = nullptr;
    void *(*m_new)(const char *, int *) = nullptr;
    void (*m_delete)(void *) = nullptr;
    int (*m_openFeed)(void *) = nullptr;
    int (*m_feed)(void *, const unsigned char *, size_t) = nullptr;
    int (*m_decodeFrame)(void *, off_t *, unsigned char **, size_t *) = nullptr;
    int (*m_getFormat)(void *, long *, int *, int *) = nullptr;
    int (*m_formatNone)(void *) = nullptr;
    int (*m_format)(void *, long, int, int) = nullptr;
    int m_rate = 0;
    int m_channels = 0;
    int m_encoding = 0;
};

// ---------------------------------------------------------------- Opus

class OpusDecoderImpl : public AudioDecoder
{
public:
    ~OpusDecoderImpl() override
    {
        if (m_dec && m_msDestroy)
            m_msDestroy(m_dec);
        else if (m_dec && m_destroy)
            m_destroy(m_dec);
    }

    bool open(const AudioInfo &info, QString *error) override
    {
        m_channels = info.channels > 0 ? info.channels : 2;
        m_preSkip = 0;
        if (!m_lib.open({QStringLiteral("libopus.so.0"), QStringLiteral("libopus.so")})) {
            if (error)
                *error = QStringLiteral("libopus.so.0 not found");
            return false;
        }
        m_create = m_lib.sym<void *(*)(int, int, int *)>("opus_decoder_create");
        m_destroy = m_lib.sym<void (*)(void *)>("opus_decoder_destroy");
        m_decode = m_lib.sym<int (*)(void *, const unsigned char *, int32_t, float *, int, int)>(
                "opus_decode_float");
        m_msCreate = m_lib.sym<void *(*)(int, int, int, int, const unsigned char *, int *)>(
                "opus_multistream_decoder_create");
        m_msDecode = m_lib.sym<int (*)(void *, const unsigned char *, int32_t, float *, int, int)>(
                "opus_multistream_decode_float");
        m_msDestroy = m_lib.sym<void (*)(void *)>("opus_multistream_decoder_destroy");
        if (!m_create || !m_decode || !m_destroy) {
            if (error)
                *error = QStringLiteral("libopus symbols missing");
            return false;
        }

        int mappingFamily = 0;
        QByteArray extra = info.extradata;
        if (extra.startsWith("OpusHead") && extra.size() >= 19) {
            m_channels = quint8(extra.at(9));
            m_preSkip = int(quint16(quint8(extra.at(10)) | (quint8(extra.at(11)) << 8)));
            m_inputRate = int(quint32(quint8(extra.at(12)) | (quint8(extra.at(13)) << 8) |
                                      (quint8(extra.at(14)) << 16) | (quint8(extra.at(15)) << 24)));
            mappingFamily = quint8(extra.at(18));
        }
        // The audio pipeline downmixes at most 7.1. Reject anything larger:
        // opus_multistream_decode writes 5760 * channels floats into the
        // output buffer, so an unchecked value from OpusHead is a stack/heap
        // overflow waiting to happen.
        if (m_channels < 1 || m_channels > 8) {
            if (error)
                *error = QStringLiteral("unsupported Opus channel count: %1").arg(m_channels);
            return false;
        }
        m_buffer.resize(5760 * m_channels);
        if (mappingFamily == 1)
            buildOrder(m_channels);

        if (mappingFamily != 0 && extra.size() >= 21 + m_channels && m_msCreate && m_msDecode) {
            int streams = quint8(extra.at(19));
            int coupled = quint8(extra.at(20));
            QByteArray mapping = extra.mid(21, m_channels);
            int err = 0;
            m_dec = m_msCreate(48000, m_channels, streams, coupled,
                               reinterpret_cast<const unsigned char *>(mapping.constData()),
                               &err);
            m_isMultistream = true;
            if (!m_dec) {
                if (error)
                    *error = QStringLiteral("opus multistream decoder create failed");
                return false;
            }
            return true;
        }
        if (m_channels <= 0)
            m_channels = 2;
        int err = 0;
        m_dec = m_create(48000, m_channels, &err);
        if (!m_dec) {
            if (error)
                *error = QStringLiteral("opus decoder create failed (%1)").arg(err);
            return false;
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        *rate = 48000;
        *channels = m_channels;
        if (!m_dec || packet.isEmpty())
            return true;
        if (m_buffer.size() < 5760 * m_channels)
            m_buffer.resize(5760 * m_channels);
        float *buffer = m_buffer.data();
        int frames = 0;
        if (m_isMultistream)
            frames = m_msDecode(m_dec,
                                reinterpret_cast<const unsigned char *>(packet.constData()),
                                int32_t(packet.size()), buffer, 5760, 0);
        else
            frames = m_decode(m_dec,
                              reinterpret_cast<const unsigned char *>(packet.constData()),
                              int32_t(packet.size()), buffer, 5760, 0);
        if (frames <= 0)
            return frames == 0;
        int start = 0;
        if (m_preSkip > 0) {
            int skip = qMin(m_preSkip, frames);
            m_preSkip -= skip;
            start = skip;
            frames -= skip;
        }
        if (frames > 0)
            appendFloat(pcm, buffer + start * m_channels, frames * m_channels);
        return true;
    }

    int sampleRate() const override { return 48000; }
    int channels() const override { return m_channels; }
    const int *channelOrder() const override { return m_hasOrder ? m_order : nullptr; }

private:
    void buildOrder(int channels)
    {
        static const int o3[] = {0, 2, 1};
        static const int o5[] = {0, 2, 1, 3, 4};
        static const int o6[] = {0, 2, 1, 5, 3, 4};
        static const int o7[] = {0, 2, 1, 6, 5, 3, 4};
        static const int o8[] = {0, 2, 1, 7, 5, 6, 3, 4};

        const int *order = nullptr;
        int count = 0;
        switch (channels) {
        case 3: order = o3; count = 3; break;
        case 5: order = o5; count = 5; break;
        case 6: order = o6; count = 6; break;
        case 7: order = o7; count = 7; break;
        case 8: order = o8; count = 8; break;
        default: break;
        }
        m_hasOrder = false;
        if (!order || count > 8)
            return;
        for (int i = 0; i < count; ++i)
            m_order[i] = order[i];
        m_hasOrder = true;
    }

    SharedLib m_lib;
    void *m_dec = nullptr;
    void *(*m_create)(int, int, int *) = nullptr;
    int (*m_decode)(void *, const unsigned char *, int32_t, float *, int, int) = nullptr;
    void (*m_destroy)(void *) = nullptr;
    void *(*m_msCreate)(int, int, int, int, const unsigned char *, int *) = nullptr;
    int (*m_msDecode)(void *, const unsigned char *, int32_t, float *, int, int) = nullptr;
    void (*m_msDestroy)(void *) = nullptr;
    int m_channels = 2;
    int m_preSkip = 0;
    int m_inputRate = 48000;
    bool m_isMultistream = false;
    QVector<float> m_buffer;
    int m_order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    bool m_hasOrder = false;
};

// ---------------------------------------------------------------- AC-3 (liba52)

class Ac3Decoder : public AudioDecoder
{
public:
    ~Ac3Decoder() override
    {
        if (m_state && m_free)
            m_free(m_state);
    }

    bool open(const AudioInfo &info, QString *error) override
    {
        m_rate = info.sampleRate;
        m_channels = info.channels > 0 ? info.channels : 2;
        if (!m_lib.open({QStringLiteral("liba52-0.7.4.so"), QStringLiteral("liba52.so.0"),
                         QStringLiteral("liba52.so")})) {
            if (error)
                *error = QStringLiteral("liba52-0.7.4.so not found");
            return false;
        }
        auto init = m_lib.sym<void *(*)(uint32_t)>("a52_init");
        m_syncInfo = m_lib.sym<int (*)(uint8_t *, int *, int *, int *)>("a52_syncinfo");
        m_frame = m_lib.sym<int (*)(void *, uint8_t *, int *, sample_t *, sample_t)>("a52_frame");
        m_block = m_lib.sym<int (*)(void *)>("a52_block");
        m_samples = m_lib.sym<sample_t *(*)(void *)>("a52_samples");
        m_free = m_lib.sym<void (*)(void *)>("a52_free");
        if (!init || !m_syncInfo || !m_frame || !m_block || !m_samples) {
            if (error)
                *error = QStringLiteral("liba52 symbols missing");
            return false;
        }
        m_state = init(0);
        if (!m_state) {
            if (error)
                *error = QStringLiteral("a52_init failed");
            return false;
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        *rate = m_rate;
        *channels = m_channels;
        if (!m_state || packet.isEmpty())
            return true;
        QByteArray data = packet;
        int pos = 0;
        while (pos + 8 <= data.size()) {
            const uchar *p = reinterpret_cast<const uchar *>(data.constData()) + pos;
            if (!(p[0] == 0x0b && p[1] == 0x77)) {
                int idx = data.indexOf(QByteArray("\x0b\x77", 2), pos);
                if (idx < 0)
                    break;
                pos = idx;
                p = reinterpret_cast<const uchar *>(data.constData()) + pos;
            }
            int flags = 0;
            int rateHz = 0;
            int bitrate = 0;
            if (m_syncInfo(const_cast<uint8_t *>(p), &flags, &rateHz, &bitrate) < 0 ||
                rateHz <= 0 || bitrate <= 0)
                break;
            int frameSize = bitrate * 1536 / rateHz / 8;
            if (frameSize <= 0 || pos + frameSize > data.size())
                break;
            if (m_rate <= 0)
                m_rate = rateHz;
            int frameFlags = flags;
            sample_t level = 1.0f;
            if (m_frame(m_state, const_cast<uint8_t *>(p), &frameFlags, &level, 0.0f) == 0) {
                static const int channelMap[8] = {2, 1, 2, 3, 3, 4, 4, 5};
                int acmod = frameFlags & 0x0f;
                if (acmod < 0 || acmod > 7)
                    acmod = 2;
                const bool hasLfe = (frameFlags & A52_LFE) != 0;
                const int nativeChans = channelMap[acmod] + (hasLfe ? 1 : 0);

                // liba52 returns planar blocks in the order
                //   [LFE,] FL, FC, FR, [BC,] [BL, BR]
                // Build a WAV-order interleave map. If the source has a
                // back-center channel, duplicate it into BL/BR so the
                // stereo downmix keeps it in both speakers.
                int lfePlane = -1;
                int fl = -1, fr = -1, fc = -1, bl = -1, br = -1, bc = -1;
                int plane = 0;
                if (hasLfe)
                    lfePlane = plane++;
                switch (acmod) {
                case 0: // 1+1: two independent mono channels
                case 2: // 2/0
                    fl = plane++;
                    fr = plane++;
                    break;
                case 1: // 1/0
                    fc = plane++;
                    break;
                case 3: // 3/0
                    fl = plane++;
                    fc = plane++;
                    fr = plane++;
                    break;
                case 4: // 2/1
                    fl = plane++;
                    fr = plane++;
                    bc = plane++;
                    break;
                case 5: // 3/1
                    fl = plane++;
                    fc = plane++;
                    fr = plane++;
                    bc = plane++;
                    break;
                case 6: // 2/2
                    fl = plane++;
                    fr = plane++;
                    bl = plane++;
                    br = plane++;
                    break;
                case 7: // 3/2
                    fl = plane++;
                    fc = plane++;
                    fr = plane++;
                    bl = plane++;
                    br = plane++;
                    break;
                }

                int order[6] = {-1, -1, -1, -1, -1, -1};
                int outChans = 0;
                if (nativeChans >= 4 || hasLfe) {
                    // Normalize every surround layout to 5.1 WAV order:
                    // FL, FR, FC, LFE, BL, BR.
                    outChans = 6;
                    order[0] = fl;
                    order[1] = fr;
                    order[2] = fc;
                    order[3] = lfePlane;
                    order[4] = bl >= 0 ? bl : bc;
                    order[5] = br >= 0 ? br : bc;
                } else {
                    outChans = nativeChans;
                    if (acmod == 1) {
                        order[0] = fc;
                    } else if (acmod == 4) {
                        order[0] = fl;
                        order[1] = fr;
                        order[2] = bc;
                    } else {
                        order[0] = fl;
                        order[1] = fr;
                        if (acmod == 3)
                            order[2] = fc;
                    }
                }
                m_channels = outChans;

                for (int b = 0; b < 6; ++b) {
                    if (m_block(m_state) != 0)
                        break;
                    sample_t *samples = m_samples(m_state);
                    if (!samples)
                        continue;
                    const int frames = 256;
                    const int offset = pcm.size();
                    pcm.resize(offset + frames * outChans * int(sizeof(float)));
                    float *dst = reinterpret_cast<float *>(pcm.data() + offset);
                    for (int i = 0; i < frames; ++i) {
                        for (int c = 0; c < outChans; ++c) {
                            const int srcPlane = order[c];
                            dst[i * outChans + c] =
                                    (srcPlane >= 0 && srcPlane < nativeChans)
                                    ? float(samples[srcPlane * frames + i])
                                    : 0.0f;
                        }
                    }
                }
            }
            pos += frameSize;
        }
        *rate = m_rate;
        *channels = m_channels;
        return true;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }

private:
    SharedLib m_lib;
    void *m_state = nullptr;
    int (*m_syncInfo)(uint8_t *, int *, int *, int *) = nullptr;
    int (*m_frame)(void *, uint8_t *, int *, sample_t *, sample_t) = nullptr;
    int (*m_block)(void *) = nullptr;
    sample_t *(*m_samples)(void *) = nullptr;
    void (*m_free)(void *) = nullptr;
    int m_rate = 0;
    int m_channels = 2;
};

// ---------------------------------------------------------------- DTS

// libdca (dca.h) loads at runtime. The API is GPL-2+ compatible with the
// application, and the library ships as libdca0 in the distribution, so DTS
// support does not add a build dependency.
class DtsDecoderImpl : public AudioDecoder
{
public:
    ~DtsDecoderImpl() override
    {
        if (m_state && m_free)
            m_free(m_state);
    }

    bool open(const AudioInfo &info, QString *error) override
    {
        if (m_state && m_free) {
            m_free(m_state);
            m_state = nullptr;
        }
        m_pending.clear();
        m_rate = info.sampleRate > 0 ? info.sampleRate : 48000;
        m_channels = 2;

        if (!m_lib.open({QStringLiteral("libdca.so.0"), QStringLiteral("libdca.so")})) {
            if (error)
                *error = QStringLiteral("libdca.so.0 not found");
            return false;
        }
        m_init = m_lib.sym<void *(*)(uint32_t)>("dca_init");
        m_syncInfo = m_lib.sym<int (*)(void *, uint8_t *, int *, int *, int *, int *)>(
                "dca_syncinfo");
        m_frame = m_lib.sym<int (*)(void *, uint8_t *, int *, float *, float)>("dca_frame");
        m_blocksNum = m_lib.sym<int (*)(void *)>("dca_blocks_num");
        m_block = m_lib.sym<int (*)(void *)>("dca_block");
        m_samples = m_lib.sym<float *(*)(void *)>("dca_samples");
        m_free = m_lib.sym<void (*)(void *)>("dca_free");
        if (!m_init || !m_syncInfo || !m_frame || !m_blocksNum || !m_block ||
                !m_samples || !m_free) {
            if (error)
                *error = QStringLiteral("libdca symbols missing");
            return false;
        }
        m_state = m_init(0);
        if (!m_state) {
            if (error)
                *error = QStringLiteral("dca_init failed");
            return false;
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate,
                int *channels) override
    {
        *rate = m_rate;
        *channels = m_channels;
        if (!m_state)
            return false;
        if (!packet.isEmpty())
            m_pending.append(packet);

        // DTS frames may span packets (PES payloads) or be packed several per
        // packet (MP4/AVI chunks). Keep the tail until the next complete frame.
        int pos = 0;
        while (m_pending.size() - pos >= 14) {
            uint8_t *frame = reinterpret_cast<uint8_t *>(m_pending.data() + pos);
            int flags = 0;
            int rateHz = 0;
            int bitrate = 0;
            int samplesPerFrame = 0;
            const int frameBytes = m_syncInfo(m_state, frame, &flags, &rateHz,
                                              &bitrate, &samplesPerFrame);
            if (frameBytes <= 0 || frameBytes > 32768) {
                ++pos; // resync: DTS headers are 14 bits, scan byte by byte
                continue;
            }
            if (m_pending.size() - pos < frameBytes)
                break;

            int outFlags = DcaStereo | DcaAdjustLevel;
            float level = 1.0f;
            if (m_frame(m_state, frame, &outFlags, &level, 0.0f) == 0) {
                if (rateHz > 0)
                    m_rate = rateHz;
                const int blocks = m_blocksNum(m_state);
                for (int b = 0; b < blocks; ++b) {
                    if (m_block(m_state) != 0)
                        break;
                    const float *samples = m_samples(m_state);
                    if (!samples)
                        continue;
                    // libdca stores each block channel-major (256 samples for
                    // the left channel followed by 256 for the right one).
                    const int offset = pcm.size();
                    pcm.resize(offset + 256 * 2 * int(sizeof(float)));
                    float *dst = reinterpret_cast<float *>(pcm.data() + offset);
                    for (int i = 0; i < 256; ++i) {
                        dst[i * 2] = samples[i];
                        dst[i * 2 + 1] = samples[256 + i];
                    }
                }
            }
            pos += frameBytes;
        }
        if (pos > 0)
            m_pending.remove(0, pos);
        if (m_pending.size() > 65536)
            m_pending.clear(); // garbage between frames must not grow forever
        return true;
    }

    void flush(QByteArray &pcm, int *rate, int *channels) override
    {
        Q_UNUSED(pcm)
        if (m_state && m_free) {
            m_free(m_state);
            m_state = nullptr;
        }
        if (m_init)
            m_state = m_init(0);
        m_pending.clear();
        if (rate)
            *rate = m_rate;
        if (channels)
            *channels = m_channels;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }

private:
    // libdca dca.h speaker flags: request a stereo downmix with the library's
    // level adjustment. The mixer still clamps peaks before S16 conversion.
    enum {
        DcaStereo = 2,
        DcaAdjustLevel = 0x100,
    };

    SharedLib m_lib;
    void *m_state = nullptr;
    void *(*m_init)(uint32_t) = nullptr;
    int (*m_syncInfo)(void *, uint8_t *, int *, int *, int *, int *) = nullptr;
    int (*m_frame)(void *, uint8_t *, int *, float *, float) = nullptr;
    int (*m_blocksNum)(void *) = nullptr;
    int (*m_block)(void *) = nullptr;
    float *(*m_samples)(void *) = nullptr;
    void (*m_free)(void *) = nullptr;
    QByteArray m_pending;
    int m_rate = 48000;
    int m_channels = 2;
};

// ---------------------------------------------------------------- Vorbis

class VorbisDecoderImpl : public AudioDecoder
{
public:
    ~VorbisDecoderImpl() override
    {
        if (m_initedDsp) {
            if (m_blockClear)
                m_blockClear(&m_block);
            if (m_dspClear)
                m_dspClear(&m_dsp);
            m_initedDsp = false;
        }
        if (m_initedComment && m_commentClear)
            m_commentClear(&m_comment);
        if (m_initedInfo && m_infoClear)
            m_infoClear(&m_info);
    }

    bool open(const AudioInfo &info, QString *error) override
    {
        if (!m_lib.open({QStringLiteral("libvorbis.so.0"), QStringLiteral("libvorbis.so")})) {
            if (error)
                *error = QStringLiteral("libvorbis.so.0 not found");
            return false;
        }
        m_infoInit = m_lib.sym<void (*)(vorbis_info *)>("vorbis_info_init");
        m_infoClear = m_lib.sym<void (*)(vorbis_info *)>("vorbis_info_clear");
        m_commentInit = m_lib.sym<void (*)(vorbis_comment *)>("vorbis_comment_init");
        m_commentClear = m_lib.sym<void (*)(vorbis_comment *)>("vorbis_comment_clear");
        m_headerin = m_lib.sym<int (*)(vorbis_info *, vorbis_comment *, ogg_packet *)>(
                "vorbis_synthesis_headerin");
        m_synthesisInit = m_lib.sym<int (*)(vorbis_dsp_state *, vorbis_info *)>(
                "vorbis_synthesis_init");
        m_synthesisBlockin = m_lib.sym<int (*)(vorbis_dsp_state *, vorbis_block *)>(
                "vorbis_synthesis_blockin");
        m_synthesis = m_lib.sym<int (*)(vorbis_block *, ogg_packet *)>("vorbis_synthesis");
        m_pcmout = m_lib.sym<int (*)(vorbis_dsp_state *, float ***)>("vorbis_synthesis_pcmout");
        m_read = m_lib.sym<int (*)(vorbis_dsp_state *, int)>("vorbis_synthesis_read");
        m_blockInit = m_lib.sym<int (*)(vorbis_dsp_state *, vorbis_block *)>(
                "vorbis_block_init");
        m_blockClear = m_lib.sym<int (*)(vorbis_block *)>("vorbis_block_clear");
        m_dspClear = m_lib.sym<void (*)(vorbis_dsp_state *)>("vorbis_dsp_clear");
        if (!m_infoInit || !m_headerin || !m_synthesisInit || !m_synthesis ||
            !m_synthesisBlockin || !m_pcmout || !m_read || !m_blockInit) {
            if (error)
                *error = QStringLiteral("libvorbis symbols missing");
            return false;
        }
        m_infoInit(&m_info);
        m_initedInfo = true;
        m_commentInit(&m_comment);
        m_initedComment = true;

        // CodecPrivate is Xiph-laced: 3 header packets (ident, comment, setup).
        QByteArray cp = info.extradata;
        QVector<QByteArray> headers;
        if (!splitXiphHeaders(cp, &headers) || headers.size() < 3) {
            if (error)
                *error = QStringLiteral("invalid Vorbis header packets");
            return false;
        }
        for (int i = 0; i < 3; ++i) {
            ogg_packet op;
            std::memset(&op, 0, sizeof(op));
            op.packet = reinterpret_cast<unsigned char *>(
                    const_cast<char *>(headers[i].constData()));
            op.bytes = long(headers[i].size());
            op.b_o_s = i == 0 ? 1 : 0;
            op.packetno = i;
            if (m_headerin(&m_info, &m_comment, &op) < 0) {
                if (error)
                    *error = QStringLiteral("vorbis_synthesis_headerin failed");
                return false;
            }
        }
        if (m_synthesisInit(&m_dsp, &m_info) < 0) {
            if (error)
                *error = QStringLiteral("vorbis_synthesis_init failed");
            return false;
        }
        if (m_blockInit(&m_dsp, &m_block) < 0) {
            if (error)
                *error = QStringLiteral("vorbis_block_init failed");
            return false;
        }
        m_initedDsp = true;
        m_rate = int(m_info.rate);
        m_channels = int(m_info.channels);
        buildOrder(m_channels);
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        *rate = m_rate;
        *channels = m_channels;
        if (!m_initedDsp || packet.isEmpty())
            return true;
        ogg_packet op;
        std::memset(&op, 0, sizeof(op));
        op.packet = reinterpret_cast<unsigned char *>(const_cast<char *>(packet.constData()));
        op.bytes = long(packet.size());
        op.granulepos = -1;
        if (m_synthesis(&m_block, &op) < 0)
            return false;
        if (m_synthesisBlockin(&m_dsp, &m_block) < 0)
            return false;
        for (;;) {
            float **pcmOut = nullptr;
            int n = m_pcmout(&m_dsp, &pcmOut);
            if (n <= 0)
                break;
            const int ch = m_channels;
            QByteArray interleaved;
            interleaved.resize(n * ch * int(sizeof(float)));
            float *dst = reinterpret_cast<float *>(interleaved.data());
            for (int i = 0; i < n; ++i)
                for (int c = 0; c < ch; ++c)
                    dst[i * ch + c] = pcmOut[c][i];
            appendFloat(pcm, dst, n * ch);
            m_read(&m_dsp, n);
        }
        return true;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }
    const int *channelOrder() const override { return m_hasOrder ? m_order : nullptr; }

private:
    // Vorbis channel order (also used by Opus mapping family 1):
    //   3: FL FC FR
    //   4: FL FR BL BR
    //   5: FL FC FR BL BR
    //   6: FL FC FR BL BR LFE
    //   7: FL FC FR SL SR BC LFE
    //   8: FL FC FR SL SR BL BR LFE
    void buildOrder(int channels)
    {
        static const int o3[] = {0, 2, 1};
        static const int o5[] = {0, 2, 1, 3, 4};
        static const int o6[] = {0, 2, 1, 5, 3, 4};
        static const int o7[] = {0, 2, 1, 6, 5, 3, 4};
        static const int o8[] = {0, 2, 1, 7, 5, 6, 3, 4};

        const int *order = nullptr;
        int count = 0;
        switch (channels) {
        case 3: order = o3; count = 3; break;
        case 5: order = o5; count = 5; break;
        case 6: order = o6; count = 6; break;
        case 7: order = o7; count = 7; break;
        case 8: order = o8; count = 8; break;
        default: break;
        }
        m_hasOrder = false;
        if (!order || count > 8)
            return;
        for (int i = 0; i < count; ++i)
            m_order[i] = order[i];
        m_hasOrder = true;
    }

    static bool splitXiphHeaders(const QByteArray &cp, QVector<QByteArray> *headers)
    {
        if (cp.size() < 3)
            return false;
        int pos = 0;
        int count = quint8(cp.at(pos++)) + 1;
        if (count <= 0 || count > 16)
            return false;
        QVector<int> sizes;
        for (int i = 0; i < count - 1; ++i) {
            int size = 0;
            while (pos < cp.size()) {
                int b = quint8(cp.at(pos++));
                size += b;
                if (b != 255)
                    break;
            }
            sizes.append(size);
        }
        for (int i = 0; i < sizes.size(); ++i) {
            if (sizes[i] < 0 || pos + sizes[i] > cp.size())
                return false;
            headers->append(cp.mid(pos, sizes[i]));
            pos += sizes[i];
        }
        if (pos < cp.size())
            headers->append(cp.mid(pos));
        return !headers->isEmpty();
    }

    SharedLib m_lib;
    vorbis_info m_info {};
    vorbis_comment m_comment {};
    vorbis_dsp_state m_dsp {};
    vorbis_block m_block {};
    bool m_initedInfo = false;
    bool m_initedComment = false;
    bool m_initedDsp = false;
    void (*m_infoInit)(vorbis_info *) = nullptr;
    void (*m_infoClear)(vorbis_info *) = nullptr;
    void (*m_commentInit)(vorbis_comment *) = nullptr;
    void (*m_commentClear)(vorbis_comment *) = nullptr;
    int (*m_headerin)(vorbis_info *, vorbis_comment *, ogg_packet *) = nullptr;
    int (*m_synthesisInit)(vorbis_dsp_state *, vorbis_info *) = nullptr;
    int (*m_synthesisBlockin)(vorbis_dsp_state *, vorbis_block *) = nullptr;
    int (*m_synthesis)(vorbis_block *, ogg_packet *) = nullptr;
    int (*m_pcmout)(vorbis_dsp_state *, float ***) = nullptr;
    int (*m_read)(vorbis_dsp_state *, int) = nullptr;
    int (*m_blockInit)(vorbis_dsp_state *, vorbis_block *) = nullptr;
    int (*m_blockClear)(vorbis_block *) = nullptr;
    void (*m_dspClear)(vorbis_dsp_state *) = nullptr;
    int m_rate = 0;
    int m_channels = 0;
    int m_order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    bool m_hasOrder = false;
};

// ---------------------------------------------------------------- FLAC

class FlacDecoderImpl : public AudioDecoder
{
public:
    struct FlacCtx {
        QByteArray data;
        size_t pos = 0;
        QByteArray out;
        int rate = 0;
        int channels = 0;
        int bits = 16;
    };

    ~FlacDecoderImpl() = default;

    bool open(const AudioInfo &info, QString *error) override
    {
        m_info = info;
        m_rate = info.sampleRate;
        m_channels = info.channels;
        m_bits = info.bitsPerSample > 0 ? info.bitsPerSample : 16;
        QByteArray extra = info.extradata;
        if (extra.startsWith("fLaC") && extra.size() >= 42)
            extra = extra.mid(8, 34);
        if (extra.size() >= 34)
            m_streamInfo = extra.left(34);
        if (!m_lib.open({QStringLiteral("libFLAC.so.8"), QStringLiteral("libFLAC.so.12"),
                         QStringLiteral("libFLAC.so.10"), QStringLiteral("libFLAC.so")})) {
            if (error)
                *error = QStringLiteral("libFLAC.so not found");
            return false;
        }
        m_new = m_lib.sym<FLAC__StreamDecoder *(*)()>("FLAC__stream_decoder_new");
        m_delete = m_lib.sym<void (*)(FLAC__StreamDecoder *)>("FLAC__stream_decoder_delete");
        m_initStream = m_lib.sym<FLAC__StreamDecoderInitStatus (*)(
                FLAC__StreamDecoder *,
                FLAC__StreamDecoderReadCallback,
                FLAC__StreamDecoderSeekCallback,
                FLAC__StreamDecoderTellCallback,
                FLAC__StreamDecoderLengthCallback,
                FLAC__StreamDecoderEofCallback,
                FLAC__StreamDecoderWriteCallback,
                FLAC__StreamDecoderMetadataCallback,
                FLAC__StreamDecoderErrorCallback,
                void *)>("FLAC__stream_decoder_init_stream");
        m_processSingle = m_lib.sym<FLAC__bool (*)(FLAC__StreamDecoder *)>(
                "FLAC__stream_decoder_process_single");
        m_finish = m_lib.sym<FLAC__bool (*)(FLAC__StreamDecoder *)>(
                "FLAC__stream_decoder_finish");
        if (!m_new || !m_delete || !m_initStream || !m_processSingle) {
            if (error)
                *error = QStringLiteral("libFLAC symbols missing");
            return false;
        }
        if (m_streamInfo.size() < 34) {
            if (error)
                *error = QStringLiteral("FLAC stream has no STREAMINFO");
            return false;
        }
        return true;
    }

    bool decode(const QByteArray &packet, QByteArray &pcm, int *rate, int *channels) override
    {
        *rate = m_rate;
        *channels = m_channels;
        if (packet.isEmpty() || m_streamInfo.size() < 34)
            return true;

        FlacCtx ctx;
        ctx.data.append("fLaC", 4);
        const char header[4] = {char(0x80), char(0x00), char(0x00), char(0x22)};
        ctx.data.append(header, 4);
        ctx.data.append(m_streamInfo);
        ctx.data.append(packet);
        ctx.bits = m_bits;

        FLAC__StreamDecoder *dec = m_new();
        if (!dec)
            return false;
        FLAC__StreamDecoderInitStatus st = m_initStream(
                dec, readCb, seekCb, tellCb, lengthCb, eofCb, writeCb, nullptr, errorCb, &ctx);
        if (st != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            m_delete(dec);
            return false;
        }
        // libFLAC reads ahead, so pos reaching the end of the buffer does not
        // mean all frames were processed: keep going until the decoder
        // reports end of stream (process_single returning false).
        for (int i = 0; i < 1024; ++i) {
            if (!m_processSingle(dec))
                break;
        }
        if (m_finish)
            m_finish(dec);
        m_delete(dec);
        if (!ctx.out.isEmpty()) {
            appendFloat(pcm, reinterpret_cast<const float *>(ctx.out.constData()),
                        ctx.out.size() / int(sizeof(float)));
            if (ctx.rate > 0)
                m_rate = ctx.rate;
            if (ctx.channels > 0)
                m_channels = ctx.channels;
        }
        *rate = m_rate;
        *channels = m_channels;
        return true;
    }

    int sampleRate() const override { return m_rate; }
    int channels() const override { return m_channels; }

private:
    static FLAC__StreamDecoderReadStatus readCb(const FLAC__StreamDecoder *, FLAC__byte buffer[],
                                                size_t *bytes, void *client)
    {
        FlacCtx *ctx = static_cast<FlacCtx *>(client);
        if (*bytes == 0)
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        size_t remaining = ctx->data.size() - ctx->pos;
        if (remaining == 0) {
            *bytes = 0;
            return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
        }
        size_t n = qMin(*bytes, remaining);
        std::memcpy(buffer, ctx->data.constData() + ctx->pos, n);
        ctx->pos += n;
        *bytes = n;
        return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
    }
    static FLAC__StreamDecoderSeekStatus seekCb(const FLAC__StreamDecoder *,
                                                FLAC__uint64 offset, void *client)
    {
        FlacCtx *ctx = static_cast<FlacCtx *>(client);
        if (offset > FLAC__uint64(ctx->data.size()))
            return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        ctx->pos = size_t(offset);
        return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
    }
    static FLAC__StreamDecoderTellStatus tellCb(const FLAC__StreamDecoder *,
                                                FLAC__uint64 *offset, void *client)
    {
        FlacCtx *ctx = static_cast<FlacCtx *>(client);
        *offset = FLAC__uint64(ctx->pos);
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }
    static FLAC__StreamDecoderLengthStatus lengthCb(const FLAC__StreamDecoder *,
                                                    FLAC__uint64 *length, void *client)
    {
        FlacCtx *ctx = static_cast<FlacCtx *>(client);
        *length = FLAC__uint64(ctx->data.size());
        return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
    }
    static FLAC__bool eofCb(const FLAC__StreamDecoder *, void *client)
    {
        FlacCtx *ctx = static_cast<FlacCtx *>(client);
        return ctx->pos >= size_t(ctx->data.size());
    }
    static FLAC__StreamDecoderWriteStatus writeCb(const FLAC__StreamDecoder *,
                                                  const FLAC__Frame *frame,
                                                  const FLAC__int32 *const buffer[],
                                                  void *client)
    {
        FlacCtx *ctx = static_cast<FlacCtx *>(client);
        if (!frame || frame->header.channels <= 0)
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        const int ch = int(frame->header.channels);
        const int n = int(frame->header.blocksize);
        int bits = int(frame->header.bits_per_sample);
        if (bits <= 0)
            bits = ctx->bits;
        if (bits <= 0)
            bits = 16;
        const float scale = 1.0f / float(1 << (bits - 1));
        const int oldSize = ctx->out.size();
        ctx->out.resize(oldSize + n * ch * int(sizeof(float)));
        float *dst = reinterpret_cast<float *>(ctx->out.data() + oldSize);
        for (int i = 0; i < n; ++i)
            for (int c = 0; c < ch; ++c)
                dst[i * ch + c] = float(buffer[c][i]) * scale;
        if (frame->header.sample_rate > 0)
            ctx->rate = int(frame->header.sample_rate);
        ctx->channels = ch;
        ctx->bits = bits;
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }
    static void errorCb(const FLAC__StreamDecoder *, FLAC__StreamDecoderErrorStatus,
                        void *)
    {
    }

    SharedLib m_lib;
    FLAC__StreamDecoder *(*m_new)() = nullptr;
    void (*m_delete)(FLAC__StreamDecoder *) = nullptr;
    FLAC__StreamDecoderInitStatus (*m_initStream)(
            FLAC__StreamDecoder *, FLAC__StreamDecoderReadCallback,
            FLAC__StreamDecoderSeekCallback, FLAC__StreamDecoderTellCallback,
            FLAC__StreamDecoderLengthCallback, FLAC__StreamDecoderEofCallback,
            FLAC__StreamDecoderWriteCallback, FLAC__StreamDecoderMetadataCallback,
            FLAC__StreamDecoderErrorCallback, void *) = nullptr;
    FLAC__bool (*m_processSingle)(FLAC__StreamDecoder *) = nullptr;
    FLAC__bool (*m_finish)(FLAC__StreamDecoder *) = nullptr;
    AudioInfo m_info;
    QByteArray m_streamInfo;
    int m_rate = 0;
    int m_channels = 0;
    int m_bits = 16;
};

} // namespace

AudioDecoder *AudioDecoder::create(Codec codec)
{
    switch (codec) {
    case Codec::AAC:
        return new AacDecoder();
    case Codec::MP3:
    case Codec::MP2:
        return new Mpg123Decoder();
    case Codec::OPUS:
        return new OpusDecoderImpl();
    case Codec::AC3:
        return new Ac3Decoder();
    case Codec::DTS:
        return new DtsDecoderImpl();
    case Codec::VORBIS:
        return new VorbisDecoderImpl();
    case Codec::FLAC:
        return new FlacDecoderImpl();
    case Codec::PCM_S16LE:
    case Codec::PCM_S16BE:
    case Codec::PCM_U16LE:
    case Codec::PCM_U16BE:
    case Codec::PCM_S8:
    case Codec::PCM_U8:
    case Codec::PCM_ALAW:
    case Codec::PCM_MULAW:
    case Codec::PCM_S24LE:
    case Codec::PCM_S24BE:
    case Codec::PCM_S32LE:
    case Codec::PCM_S32BE:
    case Codec::PCM_F32LE:
    case Codec::PCM_F32BE:
        return new PcmDecoder();
    default:
        return nullptr;
    }
}

bool AudioDecoder::isSupported(Codec codec)
{
    switch (codec) {
    case Codec::AAC:
    case Codec::MP3:
    case Codec::MP2:
    case Codec::OPUS:
    case Codec::AC3:
    case Codec::DTS:
    case Codec::VORBIS:
    case Codec::FLAC:
        return true;
    default:
        return isPcmCodec(codec);
    }
}

} // namespace media
} // namespace dmr
