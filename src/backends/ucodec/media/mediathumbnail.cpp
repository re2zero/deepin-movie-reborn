// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "mediathumbnail.h"

#include "mediasource.h"
#include "videoframe.h"

#include <QDebug>
#include <QFileInfo>
#include <cstring>
#include <memory>
#include <utility>

namespace dmr {
namespace media {

namespace {

struct CollectState {
    VideoFrame frame;
    VideoFrame last;
    qint64 targetUs = 0;
    ColorSpace color = ColorSpace::BT709;
    bool fullRange = false;
    bool reached = false;
};

void onFrame(const ucodec_frame *frame, void *user)
{
    CollectState *state = static_cast<CollectState *>(user);
    if (!state || !frame || state->reached)
        return;
    VideoFrame decoded = videoFrameFromUcodec(frame, state->color, state->fullRange);
    if (!decoded.isValid())
        return;
    if (!state->last.isValid())
        state->last = decoded;
    if (decoded.pts >= state->targetUs) {
        state->frame = decoded;
        state->reached = true;
    } else {
        state->last = decoded;
    }
}

} // namespace

struct Thumbnailer::Impl {
    explicit Impl(QString file) : path(std::move(file)) {}

    bool open()
    {
        if (m_opened)
            return m_source && m_videoStream >= 0;
        m_opened = true;
        if (!QFileInfo::exists(path))
            return false;
        QString error;
        m_source.reset(createMediaSource(path, &error));
        if (!m_source)
            return false;
        for (const StreamInfo &stream : m_source->streams()) {
            if (stream.type == StreamInfo::Video && isVideoCodec(stream.video.codec)) {
                m_videoStream = stream.index;
                m_info = stream;
                break;
            }
        }
        if (m_videoStream < 0)
            return false;
        m_source->selectStreams(m_videoStream, -1, -1);
        return true;
    }

    QImage decode(qint64 positionUs, const QSize &targetSize)
    {
        if (!open())
            return QImage();
        if (positionUs > 0 && !m_source->seek(positionUs))
            return QImage();

        ucodec_dec_config config;
        memset(&config, 0, sizeof(config));
        config.codec = codecName(m_info.video.codec);
        config.prefer_hw = 0;
        config.allow_sw_fallback = 1;
        config.max_consecutive_errors = 16;
        config.output = UCODEC_OUTPUT_RAM;

        ucodec_decoder *decoder = nullptr;
        if (ucodec_decoder_create(&config, &decoder) != UCODEC_OK || !decoder)
            return QImage();

        CollectState state;
        state.targetUs = positionUs;
        state.color = m_info.video.color;
        state.fullRange = m_info.video.fullRange;
        ucodec_decoder_set_ram_cb(decoder, &onFrame, &state);

        int packets = 0;
        Packet packet;
        while (!state.reached && packets < 1200 && m_source->readPacket(packet)) {
            if (packet.stream != m_videoStream || packet.data.isEmpty())
                continue;
            ++packets;
            if (ucodec_decoder_decode(decoder,
                                      reinterpret_cast<const uint8_t *>(packet.data.constData()),
                                      packet.data.size(), packet.pts) != UCODEC_OK) {
                continue;
            }
        }
        if (!state.reached)
            ucodec_decoder_flush(decoder);
        ucodec_decoder_destroy(decoder);

        const VideoFrame &result = state.reached ? state.frame : state.last;
        if (!result.isValid())
            return QImage();

        const int rotation = ((m_info.video.rotation % 360) + 360) % 360;
        QImage image = videoFrameToImage(result, rotation);
        if (image.isNull() || !targetSize.isValid())
            return image;
        return image.scaled(targetSize, Qt::KeepAspectRatioByExpanding,
                            Qt::SmoothTransformation);
    }

    QString path;
    std::unique_ptr<MediaSource> m_source;
    StreamInfo m_info;
    int m_videoStream = -1;
    bool m_opened = false;
};

Thumbnailer::Thumbnailer(const QString &path)
    : m_impl(new Impl(path))
{
}

Thumbnailer::~Thumbnailer() = default;

bool Thumbnailer::isValid() const
{
    return const_cast<Impl *>(m_impl.get())->open();
}

QImage Thumbnailer::frameAt(qint64 positionUs, const QSize &targetSize)
{
    return m_impl->decode(qMax<qint64>(0, positionUs), targetSize);
}

QImage generateThumbnail(const QString &path, qint64 positionUs, const QSize &targetSize)
{
    Thumbnailer thumbnailer(path);
    return thumbnailer.frameAt(positionUs, targetSize);
}

} // namespace media
} // namespace dmr
