// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_H26X_H
#define DMR_MEDIA_H26X_H

#include "bytes.h"
#include "mediatypes.h"

#include <QByteArray>

namespace dmr {
namespace media {

struct H26xParamSets {
    QByteArray annexB;     // VPS/SPS/PPS as Annex-B, ready to prepend
    int width = 0;
    int height = 0;
    double fps = 0.0;
    ColorSpace color = ColorSpace::BT709;
    bool fullRange = false;
    bool hasColorInfo = false;
};

inline int h264NalType(const QByteArray &nal)
{
    return nal.isEmpty() ? -1 : (static_cast<quint8>(nal.at(0)) & 0x1f);
}

inline int hevcNalType(const QByteArray &nal)
{
    return nal.size() < 2 ? -1 : ((static_cast<quint8>(nal.at(0)) >> 1) & 0x3f);
}

inline void appendAnnexBNal(QByteArray &out, const QByteArray &nal)
{
    if (nal.isEmpty())
        return;
    out.append("\x00\x00\x00\x01", 4);
    out.append(nal);
}

// H.264 SPS (without the NAL header). Only the fields needed for display
// geometry and colour are parsed; unknown profiles fall back to defaults.
inline bool parseH264Sps(const QByteArray &sps, H26xParamSets *ps)
{
    if (!ps || sps.size() < 4)
        return false;
    QByteArray nal = sps;
    if (h264NalType(nal) != 7) {
        // Accept raw SPS payload as well.
        if (sps.size() > 1 && static_cast<quint8>(sps.at(1)) == 7)
            nal = sps.mid(1);
        else
            nal = QByteArray("\x07", 1) + sps;
    }
    QByteArray rbsp = rbspFromNal(nal.mid(1));
    BitReader br(rbsp);

    int profile = static_cast<int>(br.u(8));
    br.u(8); // constraint flags
    br.u(8); // level
    br.ue(); // sps id

    int chromaFormat = 1;
    bool separateColourPlane = false;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        chromaFormat = static_cast<int>(br.ue());
        if (chromaFormat == 3)
            separateColourPlane = br.u1();
        br.ue(); // bit_depth_luma_minus8
        br.ue(); // bit_depth_chroma_minus8
        br.u1(); // qpprime_y_zero_transform_bypass
        if (br.u1()) { // seq_scaling_matrix_present
            int count = (chromaFormat != 3) ? 8 : 12;
            for (int i = 0; i < count && br.ok(); ++i) {
                if (!br.u1())
                    continue;
                int size = (i < 6) ? 16 : 64;
                int lastScale = 8, nextScale = 8;
                for (int j = 0; j < size; ++j) {
                    if (nextScale != 0) {
                        int delta = br.se();
                        nextScale = (lastScale + delta + 256) % 256;
                    }
                    lastScale = (nextScale == 0) ? lastScale : nextScale;
                }
            }
        }
    }
    br.ue(); // log2_max_frame_num_minus4
    int pocType = static_cast<int>(br.ue());
    if (pocType == 0) {
        br.ue(); // log2_max_pic_order_cnt_lsb_minus4
    } else if (pocType == 1) {
        br.u1();
        br.se();
        br.se();
        int n = static_cast<int>(br.ue());
        for (int i = 0; i < n; ++i)
            br.se();
    }
    br.ue(); // max_num_ref_frames
    br.u1(); // gaps_in_frame_num_allowed
    int widthMbs = static_cast<int>(br.ue()) + 1;
    int heightMapUnits = static_cast<int>(br.ue()) + 1;
    bool frameMbsOnly = br.u1();
    if (!frameMbsOnly)
        br.u1(); // mb_adaptive_frame_field
    br.u1(); // direct_8x8_inference

    int cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
    if (br.u1()) {
        cropLeft = static_cast<int>(br.ue());
        cropRight = static_cast<int>(br.ue());
        cropTop = static_cast<int>(br.ue());
        cropBottom = static_cast<int>(br.ue());
    }

    int subWidthC = (chromaFormat == 3) ? 1 : 2;
    int subHeightC = (chromaFormat == 1) ? 2 : 1;
    if (separateColourPlane)
        subWidthC = subHeightC = 1;

    int w = widthMbs * 16 - (cropLeft + cropRight) * subWidthC;
    int h = (2 - (frameMbsOnly ? 1 : 0)) * heightMapUnits * 16 -
            (cropTop + cropBottom) * subHeightC * (2 - (frameMbsOnly ? 1 : 0));
    if (w > 0 && h > 0) {
        ps->width = w;
        ps->height = h;
    }

    if (br.u1()) { // vui_parameters_present
        if (br.u1()) { // aspect_ratio_info_present
            int idc = static_cast<int>(br.u(8));
            if (idc == 255) {
                br.u(16);
                br.u(16);
            }
        }
        if (br.u1()) // overscan_info_present
            br.u1();
        if (br.u1()) { // video_signal_type_present
            br.u(3); // video_format
            ps->fullRange = br.u1();
            if (br.u1()) { // colour_description_present
                int primaries = static_cast<int>(br.u(8));
                br.u(8); // transfer
                int matrix = static_cast<int>(br.u(8));
                if (matrix == 1 || primaries == 1)
                    ps->color = ColorSpace::BT709;
                else if (matrix == 9 || matrix == 10 || primaries == 9)
                    ps->color = ColorSpace::BT2020;
                else
                    ps->color = ColorSpace::BT601;
                ps->hasColorInfo = true;
            }
        }
        if (br.u1()) { // chroma_loc_info_present
            br.ue();
            br.ue();
        }
        if (br.u1()) { // timing_info_present
            quint32 numUnits = br.u(32);
            quint32 timeScale = br.u(32);
            br.u1(); // fixed_frame_rate
            if (numUnits > 0)
                ps->fps = double(timeScale) / (2.0 * double(numUnits));
        }
    }
    return ps->width > 0 && ps->height > 0;
}

// HEVC SPS. Parsing stops after the conformance window (enough for display
// geometry); colour info is derived from resolution by the caller.
inline bool parseHevcSps(const QByteArray &sps, H26xParamSets *ps)
{
    if (!ps || sps.size() < 5)
        return false;
    QByteArray nal = sps;
    if (hevcNalType(nal) != 33)
        nal = QByteArray("\x42\x01", 2) + sps;

    QByteArray rbsp = rbspFromNal(nal.mid(2));
    BitReader br(rbsp);

    br.u(4); // sps_video_parameter_set_id
    int maxSubLayers = static_cast<int>(br.u(3));
    br.u(1); // temporal_id_nesting

    // profile_tier_level(1, maxSubLayers)
    br.u(2); // profile_space
    br.u(1); // tier
    br.u(5); // profile_idc
    br.u(32); // compatibility flags
    br.u(1);
    br.u(1);
    br.u(1);
    br.u(1);
    br.u(43); // reserved
    br.u(8); // level_idc
    bool subProfile[8] = {false}, subLevel[8] = {false};
    for (int i = 0; i < maxSubLayers; ++i) {
        subProfile[i] = br.u1();
        subLevel[i] = br.u1();
    }
    if (maxSubLayers > 0) {
        for (int i = maxSubLayers; i < 8; ++i)
            br.u(2);
    }
    for (int i = 0; i < maxSubLayers; ++i) {
        if (subProfile[i]) {
            br.u(2);
            br.u(1);
            br.u(5);
            br.u(32);
            br.u(1);
            br.u(1);
            br.u(1);
            br.u(1);
            br.u(44);
        }
        if (subLevel[i])
            br.u(8);
    }

    br.ue(); // sps_seq_parameter_set_id
    int chromaFormat = static_cast<int>(br.ue());
    if (chromaFormat == 3)
        br.u1(); // separate_colour_plane_flag
    int width = static_cast<int>(br.ue());
    int height = static_cast<int>(br.ue());
    int left = 0, right = 0, top = 0, bottom = 0;
    if (br.u1()) {
        left = static_cast<int>(br.ue());
        right = static_cast<int>(br.ue());
        top = static_cast<int>(br.ue());
        bottom = static_cast<int>(br.ue());
    }
    int subWidthC = (chromaFormat == 1 || chromaFormat == 2) ? 2 : 1;
    int subHeightC = (chromaFormat == 1) ? 2 : 1;
    int w = width - (left + right) * subWidthC;
    int h = height - (top + bottom) * subHeightC;
    if (w > 0 && h > 0) {
        ps->width = w;
        ps->height = h;
    }
    return ps->width > 0 && ps->height > 0;
}

inline void parseAvcC(const QByteArray &data, H26xParamSets *ps)
{
    if (!ps || data.size() < 7)
        return;
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    int pos = 5;
    int numSps = p[pos++] & 0x1f;
    QByteArray firstSps;
    for (int i = 0; i < numSps && pos + 2 <= data.size(); ++i) {
        int len = (int(p[pos]) << 8) | p[pos + 1];
        pos += 2;
        if (len <= 0 || pos + len > data.size())
            break;
        QByteArray sps(reinterpret_cast<const char *>(p + pos), len);
        pos += len;
        appendAnnexBNal(ps->annexB, sps);
        if (i == 0)
            firstSps = sps;
    }
    if (pos < data.size()) {
        int numPps = p[pos++];
        for (int i = 0; i < numPps && pos + 2 <= data.size(); ++i) {
            int len = (int(p[pos]) << 8) | p[pos + 1];
            pos += 2;
            if (len <= 0 || pos + len > data.size())
                break;
            appendAnnexBNal(ps->annexB, QByteArray(reinterpret_cast<const char *>(p + pos), len));
            pos += len;
        }
    }
    if (!firstSps.isEmpty())
        parseH264Sps(firstSps, ps);
}

inline int avcCNalLengthSize(const QByteArray &data)
{
    if (data.size() < 5)
        return 4;
    return (static_cast<quint8>(data.at(4)) & 0x03) + 1;
}

inline void parseHvcC(const QByteArray &data, H26xParamSets *ps)
{
    if (!ps || data.size() < 23)
        return;
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    int pos = 22;
    int numArrays = p[pos++];
    QByteArray firstSps;
    for (int a = 0; a < numArrays && pos + 3 <= data.size(); ++a) {
        int nalType = p[pos] & 0x3f;
        pos += 1; // completeness + reserved + nal_unit_type
        int numNalus = (int(p[pos]) << 8) | p[pos + 1];
        pos += 2;
        for (int i = 0; i < numNalus && pos + 2 <= data.size(); ++i) {
            int len = (int(p[pos]) << 8) | p[pos + 1];
            pos += 2;
            if (len <= 0 || pos + len > data.size())
                break;
            QByteArray nal(reinterpret_cast<const char *>(p + pos), len);
            pos += len;
            if (nalType == 32 || nalType == 33 || nalType == 34)
                appendAnnexBNal(ps->annexB, nal);
            if (nalType == 33 && firstSps.isEmpty())
                firstSps = nal;
        }
    }
    if (!firstSps.isEmpty())
        parseHevcSps(firstSps, ps);
}

inline int hvcCNalLengthSize(const QByteArray &data)
{
    if (data.size() < 22)
        return 4;
    return (static_cast<quint8>(data.at(21)) & 0x03) + 1;
}

// Converts one length-prefixed AVC/HEVC sample to Annex-B. Parameter sets
// are prepended for keyframes (and when forceParams is set).
inline QByteArray lengthPrefixedToAnnexB(const QByteArray &in, int lengthSize,
                                         const QByteArray &params, bool prependParams)
{
    QByteArray out;
    if (in.isEmpty())
        return out;
    out.reserve(in.size() + params.size() + 16);
    if (prependParams && !params.isEmpty())
        out.append(params);
    if (lengthSize < 1 || lengthSize > 4) {
        out.append(in);
        return out;
    }
    const uchar *p = reinterpret_cast<const uchar *>(in.constData());
    int pos = 0;
    while (pos + lengthSize <= in.size()) {
        quint32 len = 0;
        for (int i = 0; i < lengthSize; ++i)
            len = (len << 8) | p[pos + i];
        pos += lengthSize;
        if (len == 0 || len > quint32(in.size() - pos))
            break;
        out.append("\x00\x00\x00\x01", 4);
        out.append(reinterpret_cast<const char *>(p + pos), int(len));
        pos += int(len);
    }
    return out;
}

// Splits an Annex-B buffer into NAL units (without start codes).
inline QList<QByteArray> splitAnnexB(const QByteArray &data)
{
    QList<QByteArray> nals;
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    int size = data.size();
    int i = 0;
    int start = -1;
    while (i + 2 < size) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            if (start >= 0)
                nals.append(QByteArray(reinterpret_cast<const char *>(p + start), i - start));
            i += 3;
            start = i;
        } else {
            ++i;
        }
    }
    if (start >= 0 && start < size)
        nals.append(QByteArray(reinterpret_cast<const char *>(p + start), size - start));
    return nals;
}

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_H26X_H
