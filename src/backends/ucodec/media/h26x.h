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
    int sarNum = 0;
    int sarDen = 0;
};

inline int h26xDisplayWidth(int codedWidth, const H26xParamSets &ps)
{
    if (codedWidth <= 0 || ps.sarNum <= 0 || ps.sarDen <= 0 ||
        ps.sarNum == ps.sarDen)
        return codedWidth;
    const qint64 scaled = (qint64(codedWidth) * ps.sarNum + ps.sarDen / 2) / ps.sarDen;
    return scaled > 0 ? int(scaled) : codedWidth;
}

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
            static const int sarTable[17][2] = {
                {0, 0}, {1, 1}, {12, 11}, {10, 11}, {16, 11}, {40, 33},
                {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                {64, 33}, {160, 99}, {4, 3}, {3, 2}, {2, 1},
            };
            const int idc = static_cast<int>(br.u(8));
            if (idc > 0 && idc < 17) {
                ps->sarNum = sarTable[idc][0];
                ps->sarDen = sarTable[idc][1];
            } else if (idc == 255) {
                ps->sarNum = static_cast<int>(br.u(16));
                ps->sarDen = static_cast<int>(br.u(16));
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

// HEVC scaling_list_data().
inline void skipHevcScalingListData(BitReader &br)
{
    for (int sizeId = 0; sizeId < 4 && br.ok(); ++sizeId) {
        const int step = (sizeId == 3) ? 3 : 1;
        for (int matrixId = 0; matrixId < 6 && br.ok(); matrixId += step) {
            if (!br.u1()) {
                br.ue(); // scaling_list_pred_matrix_id_delta
            } else {
                const int coefNum = qMin(64, 1 << (4 + (sizeId << 1)));
                if (sizeId > 1)
                    br.se(); // scaling_list_dc_coef_minus8
                for (int i = 0; i < coefNum && br.ok(); ++i)
                    br.se();
            }
        }
    }
}

// HEVC st_ref_pic_set(). Predicted sets reference the previous set inside an
// SPS, so numDeltaPocs keeps its size. The values are not otherwise needed.
inline void skipHevcStRefPicSet(BitReader &br, int index, int *numDeltaPocs, int count)
{
    bool interPrediction = false;
    if (index != 0)
        interPrediction = br.u1();
    if (interPrediction) {
        br.u1(); // delta_rps_sign
        br.ue(); // abs_delta_rps_minus1
        const int refIndex = index - 1;
        const int refCount =
                (refIndex >= 0 && refIndex < count) ? numDeltaPocs[refIndex] : 0;
        int deltaPocs = 0;
        for (int j = 0; j <= refCount && br.ok(); ++j) {
            const bool used = br.u1();
            bool useDelta = true;
            if (!used)
                useDelta = br.u1(); // use_delta_flag
            if (used || useDelta)
                ++deltaPocs;
        }
        if (index >= 0 && index < count)
            numDeltaPocs[index] = deltaPocs;
    } else {
        const quint32 negative = br.ue();
        const quint32 positive = br.ue();
        if (negative > 64 || positive > 64)
            return;
        for (quint32 i = 0; i < negative && br.ok(); ++i) {
            br.ue(); // delta_poc_s0_minus1
            br.u1(); // used_by_curr_pic_s0_flag
        }
        for (quint32 i = 0; i < positive && br.ok(); ++i) {
            br.ue(); // delta_poc_s1_minus1
            br.u1(); // used_by_curr_pic_s1_flag
        }
        if (index >= 0 && index < count)
            numDeltaPocs[index] = int(negative + positive);
    }
}

// HEVC SPS. Parses display geometry plus the VUI colour/timing fields so raw
// HEVC streams can report a real frame rate.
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
    br.skipBits(43); // reserved
    br.skipBits(1);  // general_inbld_flag / reserved_zero_bit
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
            br.skipBits(44);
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

    br.ue(); // bit_depth_luma_minus8
    br.ue(); // bit_depth_chroma_minus8
    const int log2MaxPocLsb = static_cast<int>(br.ue()) + 4;
    const bool subLayerOrderingInfo = br.u1();
    for (int i = (subLayerOrderingInfo ? 0 : maxSubLayers);
         i <= maxSubLayers && br.ok(); ++i) {
        br.ue(); // sps_max_dec_pic_buffering_minus1
        br.ue(); // sps_max_num_reorder_pics
        br.ue(); // sps_max_latency_increase_plus1
    }
    br.ue(); // log2_min_luma_coding_block_size_minus3
    br.ue(); // log2_diff_max_min_luma_coding_block_size
    br.ue(); // log2_min_luma_transform_block_size_minus2
    br.ue(); // log2_diff_max_min_luma_transform_block_size
    br.ue(); // max_transform_hierarchy_depth_inter
    br.ue(); // max_transform_hierarchy_depth_intra
    if (br.u1() && br.u1()) // scaling_list_enabled_flag, sps_scaling_list_data_present_flag
        skipHevcScalingListData(br);
    br.u1(); // amp_enabled_flag
    br.u1(); // sample_adaptive_offset_enabled_flag
    if (br.u1()) { // pcm_enabled_flag
        br.u(4); // pcm_sample_bit_depth_luma_minus1
        br.u(4); // pcm_sample_bit_depth_chroma_minus1
        br.ue(); // log2_min_pcm_luma_coding_block_size_minus3
        br.ue(); // log2_diff_max_min_pcm_luma_coding_block_size
        br.u1(); // pcm_loop_filter_disabled_flag
    }
    const quint32 numStRps = br.ue();
    if (numStRps > 64)
        return ps->width > 0 && ps->height > 0;
    int numDeltaPocs[64] = {0};
    for (quint32 i = 0; i < numStRps && br.ok(); ++i)
        skipHevcStRefPicSet(br, int(i), numDeltaPocs, 64);
    if (br.u1()) { // long_term_ref_pics_present_flag
        const quint32 numLongTerm = br.ue();
        if (numLongTerm > 32)
            return ps->width > 0 && ps->height > 0;
        for (quint32 i = 0; i < numLongTerm && br.ok(); ++i) {
            br.u(log2MaxPocLsb); // lt_ref_pic_poc_lsb_sps
            br.u1();             // used_by_curr_pic_lt_sps_flag
        }
    }
    br.u1(); // sps_temporal_mvp_enabled_flag
    br.u1(); // strong_intra_smoothing_enabled_flag
    const bool vuiPresent = br.u1();
    if (!vuiPresent || !br.ok())
        return ps->width > 0 && ps->height > 0;

    // VUI parameters up to the timing info. Anything after it is irrelevant.
    if (br.u1()) { // aspect_ratio_info_present_flag
        const int idc = static_cast<int>(br.u(8));
        if (idc == 255) {
            br.u(16); // sar_width
            br.u(16); // sar_height
        }
    }
    if (br.u1()) // overscan_info_present_flag
        br.u1();
    if (br.u1()) { // video_signal_type_present_flag
        br.u(3); // video_format
        ps->fullRange = br.u1();
        if (br.u1()) { // colour_description_present_flag
            const int primaries = static_cast<int>(br.u(8));
            br.u(8); // transfer_characteristics
            const int matrix = static_cast<int>(br.u(8));
            if (matrix == 1 || primaries == 1)
                ps->color = ColorSpace::BT709;
            else if (matrix == 9 || matrix == 10 || primaries == 9)
                ps->color = ColorSpace::BT2020;
            else
                ps->color = ColorSpace::BT601;
            ps->hasColorInfo = true;
        }
    }
    if (br.u1()) { // chroma_loc_info_present_flag
        br.ue(); // chroma_sample_loc_type_top_field
        br.ue(); // chroma_sample_loc_type_bottom_field
    }
    br.u1(); // neutral_chroma_indication_flag
    br.u1(); // field_seq_flag
    br.u1(); // frame_field_info_present_flag
    if (br.u1()) { // default_display_window_flag
        br.ue(); // def_disp_win_left_offset
        br.ue(); // def_disp_win_right_offset
        br.ue(); // def_disp_win_top_offset
        br.ue(); // def_disp_win_bottom_offset
    }
    if (br.u1()) { // vui_timing_info_present_flag
        const quint32 numUnits = br.u(32);
        const quint32 timeScale = br.u(32);
        if (br.ok() && numUnits > 0 && timeScale > 0) {
            const double fps = double(timeScale) / double(numUnits);
            if (fps > 1.0 && fps < 300.0)
                ps->fps = fps;
        }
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
