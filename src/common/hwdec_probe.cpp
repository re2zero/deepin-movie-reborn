// Copyright (C) 2020 ~ 2021, Deepin Technology Co., Ltd. <support@deepin.org>
// SPDX-FileCopyrightText: 2022 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "hwdec_probe.h"
#include "ddlog.h"

#include "media/mediasource.h"

#include <cstring>
#include <memory>

extern "C" {
#include <ucodec/ucodec.h>
}

namespace dmr {

HwdecProbe HwdecProbe::m_ffmpegProbe;

HwdecProbe::HwdecProbe()
{
}

HwdecProbe& HwdecProbe::get()
{
    return m_ffmpegProbe;
}

bool HwdecProbe::isFileCanHwdec(const QUrl& url, QList<QString>& hwList)
{
    hwList.clear();
    if (!url.isLocalFile())
        return false;

    ucodec_probe_result probe;
    if (ucodec_probe(&probe) != UCODEC_OK)
        return false;
    if (!probe.has_vaapi && !probe.has_nvdec)
        return false;

    QString error;
    std::unique_ptr<media::MediaSource> source(
            media::createMediaSource(url.toLocalFile(), &error));
    if (!source)
        return false;

    for (const media::StreamInfo &stream : source->streams()) {
        if (stream.type != media::StreamInfo::Video)
            continue;
        if (media::isVideoCodec(stream.video.codec)) {
            /* ucodec 0.2.0+ reports capabilities as a per-codec matrix
             * instead of the retired has_vaapi_<codec>_dec fields. */
            const ucodec_codec_caps *caps = nullptr;
            const char *name = media::codecName(stream.video.codec);
            for (int i = 0; i < probe.n_codec_caps; ++i) {
                if (std::strcmp(probe.codec_caps[i].codec, name) == 0) {
                    caps = &probe.codec_caps[i];
                    break;
                }
            }
            if (probe.has_vaapi && caps && caps->vaapi_dec)
                hwList.append(QStringLiteral("vaapi"));
            if (probe.has_nvdec && caps && caps->nvdec)
                hwList.append(QStringLiteral("nvdec"));
        }
        break;
    }

    return !hwList.isEmpty();
}

}
