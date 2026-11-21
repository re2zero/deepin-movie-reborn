// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_MEDIA_SUBTITLE_H
#define DMR_MEDIA_SUBTITLE_H

#include <QByteArray>
#include <QString>
#include <QVector>

namespace dmr {
namespace media {

struct SubtitleStyleRun {
    int start = 0;      // character offset in SubtitleCue::text
    int length = 0;
    bool bold = false;
    bool italic = false;
    bool hasColor = false;
    quint32 color = 0;  // 0xRRGGBB
    int fontSize = 0;   // ASS script pixels; 0 = cue/global default
    QString fontFamily;
    double borderWidth = -1.0; // script pixels; <0 = layout default
    double shadowX = -1.0;     // script pixels; <0 = layout default
    double shadowY = -1.0;
    int alpha = 255;           // painter alpha (255 = opaque)
    bool hasOutlineColor = false;
    quint32 outlineColor = 0;  // 0xRRGGBB
    int outlineAlpha = 220;    // painter alpha
    bool hasShadowColor = false;
    quint32 shadowColor = 0;   // 0xRRGGBB
    int shadowAlpha = 160;     // painter alpha
    double scaleX = 100.0;     // ASS \fscx, percent
    double scaleY = 100.0;     // ASS \fscy, percent
    double rotation = 0.0;     // ASS \frz, degrees clockwise
    double spacing = 0.0;      // ASS \fsp, script pixels

    bool operator==(const SubtitleStyleRun &other) const
    {
        return start == other.start && length == other.length &&
               bold == other.bold && italic == other.italic &&
               hasColor == other.hasColor && color == other.color &&
               fontSize == other.fontSize && fontFamily == other.fontFamily &&
               borderWidth == other.borderWidth && shadowX == other.shadowX &&
               shadowY == other.shadowY && alpha == other.alpha &&
               hasOutlineColor == other.hasOutlineColor &&
               outlineColor == other.outlineColor &&
               outlineAlpha == other.outlineAlpha &&
               hasShadowColor == other.hasShadowColor &&
               shadowColor == other.shadowColor &&
               shadowAlpha == other.shadowAlpha &&
               scaleX == other.scaleX && scaleY == other.scaleY &&
               rotation == other.rotation && spacing == other.spacing;
    }
};

// ASS \fad / \fade. ASS alpha is inverted (0 = opaque, 255 = transparent);
// opacityAt() converts it to a painter opacity.
struct SubtitleFade {
    int inMs = 0;
    int outMs = 0;
    bool custom = false; // \fade(a1,a2,a3,t1,t2,t3,t4)
    int a1 = 0;
    int a2 = 0;
    int a3 = 0;
    int t1 = 0;
    int t2 = 0;
    int t3 = 0;
    int t4 = 0;

    bool operator==(const SubtitleFade &other) const
    {
        return inMs == other.inMs && outMs == other.outMs &&
               custom == other.custom && a1 == other.a1 && a2 == other.a2 &&
               a3 == other.a3 && t1 == other.t1 && t2 == other.t2 &&
               t3 == other.t3 && t4 == other.t4;
    }
};

// ASS \move(x1,y1,x2,y2[,t1,t2]); times are relative to the cue start.
// endMs == 0 means the move spans the whole cue.
struct SubtitleMove {
    bool enabled = false;
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    int startMs = 0;
    int endMs = 0;

    bool operator==(const SubtitleMove &other) const
    {
        return enabled == other.enabled && x1 == other.x1 && y1 == other.y1 &&
               x2 == other.x2 && y2 == other.y2 && startMs == other.startMs &&
               endMs == other.endMs;
    }
};

// ASS \clip / \iclip in script pixels. Rectangular clips use x1..y2; vector
// clips keep the drawing commands in path (pathScale is the optional \pN
// multiplier from \clip(scale,...)).
struct SubtitleClip {
    bool enabled = false;
    bool inverse = false;
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    QString path;
    int pathScale = 1;

    bool operator==(const SubtitleClip &other) const
    {
        return enabled == other.enabled && inverse == other.inverse &&
               x1 == other.x1 && y1 == other.y1 && x2 == other.x2 &&
               y2 == other.y2 && path == other.path &&
               pathScale == other.pathScale;
    }
};

// ASS karaoke syllable (\k, \kf, \ko). start/length are character offsets in
// SubtitleCue::text; startMs/durationMs are relative to the cue start.
struct SubtitleKaraoke {
    int start = 0;
    int length = 0;
    int startMs = 0;
    int durationMs = 0;
    bool fill = false;    // \kf: progressive fill
    bool outline = false; // \ko: outline highlight (rendered as a step)

    bool operator==(const SubtitleKaraoke &other) const
    {
        return start == other.start && length == other.length &&
               startMs == other.startMs && durationMs == other.durationMs &&
               fill == other.fill && outline == other.outline;
    }
};

// Layout information carried by ASS cues. Sizes and coordinates are in script
// pixels (PlayResX/PlayResY) and get scaled to the render canvas.
struct SubtitleLayout {
    int playResX = 0;
    int playResY = 0;
    int marginL = 0;
    int marginR = 0;
    int marginV = 0;
    int fontSize = 0;
    QString fontFamily;
    double borderWidth = -1.0; // script pixels; <0 = renderer default
    double shadowX = -1.0;
    double shadowY = -1.0;
    int alpha = 255;           // painter alpha (255 = opaque)
    int borderStyle = 1;       // ASS BorderStyle: 1 = outline, 3 = opaque box
    bool hasBackColor = false;
    quint32 backColor = 0;     // 0xRRGGBB, opaque box fill
    int backAlpha = 128;       // painter alpha
    bool hasPosition = false;
    double posX = 0.0;
    double posY = 0.0;
    SubtitleClip clip;
    SubtitleMove move;
    SubtitleFade fade;
    int opacity = 255; // 0..255, filled in for the current playback position
    qint64 elapsedMs = 0; // ms since cue start, filled in by layoutAt()

    bool operator==(const SubtitleLayout &other) const
    {
        return playResX == other.playResX && playResY == other.playResY &&
               marginL == other.marginL && marginR == other.marginR &&
               marginV == other.marginV && fontSize == other.fontSize &&
               fontFamily == other.fontFamily &&
               borderWidth == other.borderWidth && shadowX == other.shadowX &&
               shadowY == other.shadowY && alpha == other.alpha &&
               borderStyle == other.borderStyle &&
               hasBackColor == other.hasBackColor &&
               backColor == other.backColor && backAlpha == other.backAlpha &&
               hasPosition == other.hasPosition && posX == other.posX &&
               posY == other.posY && clip == other.clip && move == other.move &&
               fade == other.fade && opacity == other.opacity &&
               elapsedMs == other.elapsedMs;
    }
};

// ASS vector drawing (\pN). Commands are kept verbatim in script coordinates
// and scaled by the renderer; scale is the \pN multiplier (normally 1).
struct SubtitleDrawing {
    QString commands;
    int scale = 1;
    bool hasColor = false;
    quint32 color = 0; // 0xRRGGBB
    int alpha = 255;   // painter alpha (255 = opaque)

    bool isEmpty() const { return commands.trimmed().isEmpty(); }

    bool operator==(const SubtitleDrawing &other) const
    {
        return commands == other.commands && scale == other.scale &&
               hasColor == other.hasColor && color == other.color &&
               alpha == other.alpha;
    }
};

// ASS \t(start,end,tags) animation. Times are relative to the cue start;
// endMs < 0 means the end of the cue. The transition applies to text starting
// at character offset start. Only the properties present in the tag block are
// animated.
struct SubtitleTransition {
    int start = 0;
    int startMs = 0;
    int endMs = -1;
    bool hasAlpha = false;
    int alpha = 255;
    bool hasColor = false;
    quint32 color = 0;
    bool hasOutlineColor = false;
    quint32 outlineColor = 0;
    bool hasShadowColor = false;
    quint32 shadowColor = 0;
    bool hasFontSize = false;
    int fontSize = 0;
    bool hasScaleX = false;
    double scaleX = 100.0;
    bool hasScaleY = false;
    double scaleY = 100.0;
    bool hasRotation = false;
    double rotation = 0.0;

    bool isEmpty() const
    {
        return !hasAlpha && !hasColor && !hasOutlineColor && !hasShadowColor &&
               !hasFontSize && !hasScaleX && !hasScaleY && !hasRotation;
    }

    bool operator==(const SubtitleTransition &other) const
    {
        return start == other.start && startMs == other.startMs &&
               endMs == other.endMs && hasAlpha == other.hasAlpha &&
               alpha == other.alpha && hasColor == other.hasColor &&
               color == other.color &&
               hasOutlineColor == other.hasOutlineColor &&
               outlineColor == other.outlineColor &&
               hasShadowColor == other.hasShadowColor &&
               shadowColor == other.shadowColor &&
               hasFontSize == other.hasFontSize &&
               fontSize == other.fontSize &&
               hasScaleX == other.hasScaleX && scaleX == other.scaleX &&
               hasScaleY == other.hasScaleY && scaleY == other.scaleY &&
               hasRotation == other.hasRotation && rotation == other.rotation;
    }
};

struct SubtitleCue {
    qint64 startUs = 0;
    qint64 endUs = 0;
    int layer = 0;     // ASS layer; higher values draw on top
    QString text;
    int alignment = 2; // ASS numpad alignment (2 = bottom center)
    SubtitleLayout layout;
    QVector<SubtitleStyleRun> runs;
    QVector<SubtitleKaraoke> karaoke;
    QVector<SubtitleTransition> transitions;
    bool hasSecondaryColor = false;
    quint32 secondaryColor = 0; // 0xRRGGBB
    SubtitleDrawing drawing;

    // Painter opacity (0..255) at an absolute playback position.
    int opacityAt(qint64 positionUs) const;
    // Layout with fade opacity and \move position applied for that position.
    SubtitleLayout layoutAt(qint64 positionUs) const;

    bool operator==(const SubtitleCue &other) const
    {
        return startUs == other.startUs && endUs == other.endUs &&
               layer == other.layer && text == other.text &&
               alignment == other.alignment && layout == other.layout &&
               runs == other.runs && karaoke == other.karaoke &&
               transitions == other.transitions &&
               hasSecondaryColor == other.hasSecondaryColor &&
               secondaryColor == other.secondaryColor &&
               drawing == other.drawing;
    }
};

class SubtitleParser
{
public:
    static bool loadFile(const QString &path, QVector<SubtitleCue> *cues,
                         QString *format = nullptr,
                         const QString &codepage = QStringLiteral("auto"));
    static bool parseSrt(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseAss(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseWebVtt(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseMicroDvd(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseSami(const QString &text, QVector<SubtitleCue> *cues);
    static bool parseSubViewer(const QString &text, QVector<SubtitleCue> *cues);

    // Embedded Matroska/MP4 text packet (S_TEXT/UTF8, S_TEXT/ASS, tx3g).
    // assHeader is the Matroska CodecPrivate block for ASS/SSA tracks.
    static SubtitleCue makePacketCue(const QByteArray &payload, const QString &format,
                                     qint64 ptsUs, qint64 durationUs,
                                     const QString &codepage = QStringLiteral("auto"),
                                     const QByteArray &assHeader = QByteArray());

    static QString decodeBytes(const QByteArray &raw, const QString &codepage = QStringLiteral("auto"));
    static void sortCues(QVector<SubtitleCue> *cues);
    // All cues active at positionUs, ordered by layer. cues must be sorted by
    // start time (sortCues does that).
    static QVector<SubtitleCue> activeCues(const QVector<SubtitleCue> &cues,
                                           qint64 positionUs);
};

} // namespace media
} // namespace dmr

#endif // DMR_MEDIA_SUBTITLE_H
