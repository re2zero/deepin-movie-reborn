// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "subtitle.h"

#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QtGlobal>
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QStringDecoder>
#include <QStringConverter>
#else
#include <QTextCodec>
#endif
#include <algorithm>

namespace dmr {
namespace media {

namespace {

qint64 parseSrtTime(const QString &s)
{
    // [hh:]mm:ss,mmm
    const QStringList parts = s.trimmed().split(QRegularExpression(QStringLiteral("[:,\\.]")));
    if (parts.size() < 3)
        return 0;
    const bool hasHours = parts.size() >= 4;
    const qint64 h = hasHours ? parts[0].toLongLong() : 0;
    const qint64 m = parts[hasHours ? 1 : 0].toLongLong();
    const qint64 sec = parts[hasHours ? 2 : 1].toLongLong();
    QString frac = parts[hasHours ? 3 : 2];
    if (frac.size() > 3)
        frac = frac.left(3);
    qint64 ms = frac.toLongLong();
    for (int n = frac.size(); n < 3; ++n)
        ms *= 10;
    return ((h * 60 + m) * 60 + sec) * 1000000 + ms * 1000;
}

qint64 parseAssTime(const QString &s)
{
    // h:mm:ss.cc
    const QStringList parts = s.trimmed().split(QRegularExpression(QStringLiteral("[:,\\.]")));
    if (parts.size() < 3)
        return 0;
    const qint64 h = parts[0].toLongLong();
    const qint64 m = parts[1].toLongLong();
    const qint64 sec = parts[2].toLongLong();
    QString frac = parts.size() > 3 ? parts[3] : QString();
    if (frac.size() > 2)
        frac = frac.left(2);
    qint64 cs = frac.isEmpty() ? 0 : frac.toLongLong();
    for (int n = frac.size(); n < 2; ++n)
        cs *= 10;
    return ((h * 60 + m) * 60 + sec) * 1000000 + cs * 10000;
}

inline bool isHexDigit(QChar c)
{
    const ushort u = c.unicode();
    return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F');
}

struct AssStyleInfo {
    bool bold = false;
    bool italic = false;
    bool hasColor = false;
    quint32 color = 0;
    bool hasSecondaryColor = false;
    quint32 secondaryColor = 0;
    int fontSize = 0;
    QString fontFamily;
    double borderWidth = -1.0;
    double shadowX = 0.0;
    double shadowY = 0.0;
    int alpha = 255;
    bool hasOutlineColor = false;
    quint32 outlineColor = 0;
    int outlineAlpha = 220;
    bool hasShadowColor = false;
    quint32 shadowColor = 0;
    int shadowAlpha = 160;
    int borderStyle = 1;
    bool hasBackColor = false;
    quint32 backColor = 0;
    int backAlpha = 128;
    double scaleX = 100.0;
    double scaleY = 100.0;
    double rotation = 0.0;
    double spacing = 0.0;
    int alignment = 2;
    int marginL = 0;
    int marginR = 0;
    int marginV = 0;
};

bool parseAssColor(const QString &value, quint32 *rgb, int *alpha = nullptr)
{
    if (!rgb)
        return false;
    QString v = value.trimmed();
    v.remove(QLatin1Char('&'));
    v.remove(QLatin1Char(' '));
    if (v.isEmpty())
        return false;
    bool ok = false;
    uint color = 0;
    if (v.startsWith(QLatin1String("H"), Qt::CaseInsensitive)) {
        color = v.mid(1).toUInt(&ok, 16);
    } else if (v.startsWith(QLatin1String("0x"), Qt::CaseInsensitive)) {
        color = v.mid(2).toUInt(&ok, 16);
    } else {
        color = v.toUInt(&ok, 10);
        if (!ok)
            color = v.toUInt(&ok, 16);
    }
    if (!ok)
        return false;
    // ASS colours are &HAABBGGRR; keep RGB and convert the inverted alpha.
    *rgb = ((color & 0xFFu) << 16) | (color & 0xFF00u) | ((color >> 16) & 0xFFu);
    if (alpha)
        *alpha = 255 - int((color >> 24) & 0xFFu);
    return true;
}

bool parseAssNumber(const QString &text, int pos, double *value)
{
    if (!value || pos < 0 || pos >= text.size())
        return false;
    int end = pos;
    if (text.at(end) == QLatin1Char('+') || text.at(end) == QLatin1Char('-'))
        ++end;
    bool digits = false;
    while (end < text.size() && text.at(end).isDigit()) {
        digits = true;
        ++end;
    }
    if (end < text.size() && text.at(end) == QLatin1Char('.')) {
        ++end;
        while (end < text.size() && text.at(end).isDigit()) {
            digits = true;
            ++end;
        }
    }
    if (!digits)
        return false;
    bool ok = false;
    *value = text.mid(pos, end - pos).toDouble(&ok);
    return ok;
}

// Parses the tag list inside an ASS \t(...) block. Only the properties this
// renderer can animate are read; everything else is ignored.
void parseTransitionTags(const QString &tags, SubtitleTransition *transition)
{
    if (!tags.contains(QLatin1Char('\\')) || !transition)
        return;
    const QString lower = tags.toLower();

    auto alphaValue = [&](const QLatin1String &name, int *out) -> bool {
        const int pos = lower.indexOf(name);
        if (pos < 0)
            return false;
        int q = pos + name.size();
        if (q < tags.size() && tags.at(q) == QLatin1Char('&'))
            ++q;
        if (q >= tags.size() || (tags.at(q) != QLatin1Char('H') &&
                                 tags.at(q) != QLatin1Char('h')))
            return false;
        ++q;
        QString hex;
        while (q < tags.size() && isHexDigit(tags.at(q)) && hex.size() < 2) {
            hex.append(tags.at(q));
            ++q;
        }
        if (hex.isEmpty())
            return false;
        bool ok = false;
        const int value = hex.toInt(&ok, 16);
        if (!ok)
            return false;
        *out = 255 - qBound(0, value, 255);
        return true;
    };

    auto colorValue = [&](const QLatin1String &name, bool *hasColor,
                          quint32 *color) {
        const int pos = lower.indexOf(name);
        if (pos < 0)
            return;
        int q = pos + name.size();
        if (q < tags.size() && tags.at(q) == QLatin1Char('&'))
            ++q;
        if (q >= tags.size() || (tags.at(q) != QLatin1Char('H') &&
                                 tags.at(q) != QLatin1Char('h')))
            return;
        const int end = tags.indexOf(QLatin1Char('\\'), q);
        const QString value = tags.mid(
                pos + name.size(),
                (end < 0 ? tags.size() : end) - (pos + name.size()));
        quint32 parsed = 0;
        if (parseAssColor(value, &parsed)) {
            *hasColor = true;
            *color = parsed;
        }
    };

    auto numberValue = [&](const QLatin1String &name, double *out) -> bool {
        int pos = lower.lastIndexOf(name);
        while (pos >= 0) {
            double value = 0.0;
            if (parseAssNumber(tags, pos + name.size(), &value)) {
                *out = value;
                return true;
            }
            if (pos == 0)
                break;
            pos = lower.lastIndexOf(name, pos - 1);
        }
        return false;
    };

    int alpha = 0;
    if (alphaValue(QLatin1String("\\alpha"), &alpha) ||
        alphaValue(QLatin1String("\\1a"), &alpha)) {
        transition->hasAlpha = true;
        transition->alpha = alpha;
    }
    colorValue(QLatin1String("\\1c"), &transition->hasColor,
               &transition->color);
    if (!transition->hasColor)
        colorValue(QLatin1String("\\c"), &transition->hasColor,
                   &transition->color);
    colorValue(QLatin1String("\\3c"), &transition->hasOutlineColor,
               &transition->outlineColor);
    colorValue(QLatin1String("\\4c"), &transition->hasShadowColor,
               &transition->shadowColor);

    double value = 0.0;
    if (numberValue(QLatin1String("\\fscx"), &value)) {
        transition->hasScaleX = true;
        transition->scaleX = qBound(-1000.0, value, 1000.0);
    }
    if (numberValue(QLatin1String("\\fscy"), &value)) {
        transition->hasScaleY = true;
        transition->scaleY = qBound(-1000.0, value, 1000.0);
    }
    if (numberValue(QLatin1String("\\frz"), &value) ||
        numberValue(QLatin1String("\\fr"), &value)) {
        transition->hasRotation = true;
        transition->rotation = qBound(-3600.0, value, 3600.0);
    }
    if (numberValue(QLatin1String("\\fs"), &value)) {
        transition->hasFontSize = true;
        transition->fontSize = qBound(0, qRound(value), 1000);
    }
}

QString stripAssTags(const QString &text, int *alignment,
                     QVector<SubtitleStyleRun> *runs = nullptr,
                     const AssStyleInfo *baseStyle = nullptr,
                     SubtitleLayout *layout = nullptr,
                     SubtitleDrawing *drawing = nullptr,
                     QVector<SubtitleKaraoke> *karaoke = nullptr,
                     QVector<SubtitleTransition> *transitions = nullptr)
{
    AssStyleInfo style;
    if (baseStyle)
        style = *baseStyle;

    int activeKaraoke = -1;
    int karaokeTimeMs = 0;

    auto sameStyle = [](const SubtitleStyleRun &run, const AssStyleInfo &s) {
        return run.bold == s.bold && run.italic == s.italic &&
               run.hasColor == s.hasColor &&
               (!s.hasColor || run.color == s.color) &&
               run.fontSize == s.fontSize && run.fontFamily == s.fontFamily &&
               run.borderWidth == s.borderWidth && run.shadowX == s.shadowX &&
               run.shadowY == s.shadowY && run.alpha == s.alpha &&
               run.hasOutlineColor == s.hasOutlineColor &&
               (!s.hasOutlineColor || (run.outlineColor == s.outlineColor &&
                                       run.outlineAlpha == s.outlineAlpha)) &&
               run.hasShadowColor == s.hasShadowColor &&
               (!s.hasShadowColor || (run.shadowColor == s.shadowColor &&
                                      run.shadowAlpha == s.shadowAlpha)) &&
               run.scaleX == s.scaleX && run.scaleY == s.scaleY &&
               run.rotation == s.rotation && run.spacing == s.spacing;
    };

    QString result;
    int i = 0;
    int drawingMode = 0;

    auto appendText = [&](QChar c) {
        if (runs) {
            if (runs->isEmpty() || !sameStyle(runs->last(), style) ||
                runs->last().start + runs->last().length != result.size()) {
                SubtitleStyleRun run;
                run.start = result.size();
                run.bold = style.bold;
                run.italic = style.italic;
                run.hasColor = style.hasColor;
                run.color = style.color;
                run.fontSize = style.fontSize;
                run.fontFamily = style.fontFamily;
                run.borderWidth = style.borderWidth;
                run.shadowX = style.shadowX;
                run.shadowY = style.shadowY;
                run.alpha = style.alpha;
                run.hasOutlineColor = style.hasOutlineColor;
                run.outlineColor = style.outlineColor;
                run.outlineAlpha = style.outlineAlpha;
                run.hasShadowColor = style.hasShadowColor;
                run.shadowColor = style.shadowColor;
                run.shadowAlpha = style.shadowAlpha;
                run.scaleX = style.scaleX;
                run.scaleY = style.scaleY;
                run.rotation = style.rotation;
                run.spacing = style.spacing;
                runs->append(run);
            }
            runs->last().length = result.size() + 1 - runs->last().start;
        }
        if (karaoke && activeKaraoke >= 0 && activeKaraoke < karaoke->size())
            (*karaoke)[activeKaraoke].length++;
        result.append(c);
    };

    while (i < text.size()) {
        if (text.at(i) == QLatin1Char('{')) {
            const int end = text.indexOf(QLatin1Char('}'), i);
            if (end < 0) {
                // Not a real override block; keep the remaining text as-is.
                for (; i < text.size(); ++i)
                    appendText(text.at(i));
                break;
            }
            const QString tag = text.mid(i + 1, end - i - 1);
            const QString lowerTag = tag.toLower();
            // Tags inside \t(...) are animations, not static overrides. Mask
            // them for the remaining parsing and keep the original strings
            // for the animation parser below.
            QString staticTag = tag;
            QString staticLowerTag = lowerTag;
            auto matchingParen = [](const QString &value, int open) {
                int depth = 0;
                for (int m = open; m < value.size(); ++m) {
                    if (value.at(m) == QLatin1Char('('))
                        ++depth;
                    else if (value.at(m) == QLatin1Char(')') && --depth == 0)
                        return m;
                }
                return -1;
            };
            {
                int scan = 0;
                while ((scan = staticLowerTag.indexOf(QLatin1String("\\t("),
                                                      scan)) >= 0) {
                    const int open = staticTag.indexOf(QLatin1Char('('), scan);
                    const int close = open >= 0
                            ? matchingParen(staticTag, open) : -1;
                    if (open < 0 || close < 0)
                        break;
                    for (int m = open + 1; m < close; ++m) {
                        staticTag[m] = QLatin1Char(' ');
                        staticLowerTag[m] = QLatin1Char(' ');
                    }
                    scan = close + 1;
                }
            }
            if (transitions) {
                int tAt = lowerTag.indexOf(QLatin1String("\\t("));
                while (tAt >= 0) {
                    const int open = tag.indexOf(QLatin1Char('('), tAt);
                    const int close = open >= 0 ? matchingParen(tag, open) : -1;
                    if (open < 0 || close < 0)
                        break;
                    const QString inner = tag.mid(open + 1, close - open - 1);
                    const int firstTag = inner.indexOf(QLatin1Char('\\'));
                    SubtitleTransition transition;
                    transition.start = result.size();
                    if (firstTag > 0) {
                        const QStringList times =
                                inner.left(firstTag).split(QLatin1Char(','));
                        bool okStart = false;
                        bool okEnd = false;
                        if (!times.isEmpty()) {
                            transition.startMs = qMax(
                                    0, times.at(0).trimmed().toInt(&okStart));
                        }
                        if (!okStart)
                            transition.startMs = 0;
                        if (times.size() >= 2) {
                            const int endMs =
                                    times.at(1).trimmed().toInt(&okEnd);
                            if (okEnd)
                                transition.endMs = qMax(transition.startMs, endMs);
                        }
                    }
                    parseTransitionTags(
                            firstTag >= 0 ? inner.mid(firstTag) : QString(),
                            &transition);
                    if (!transition.isEmpty())
                        transitions->append(transition);
                    tAt = lowerTag.indexOf(QLatin1String("\\t("), tAt + 2);
                }
            }
            const int an = staticLowerTag.indexOf(QLatin1String("\\an"));
            if (an >= 0 && an + 3 < staticTag.size()) {
                bool ok = false;
                const int v = staticTag.mid(an + 3, 1).toInt(&ok);
                if (ok && v >= 1 && v <= 9 && alignment)
                    *alignment = v;
            } else {
                // Legacy \aN alignment (SSA), mapped to numpad values.
                static const int legacy[12] = {0, 1, 2, 3, 0, 5, 6, 7, 0, 9, 10, 11};
                const int a = staticLowerTag.indexOf(QLatin1String("\\a"));
                if (a >= 0 && a + 2 < staticTag.size() && staticTag.at(a + 2).isDigit()) {
                    const int v = staticTag.mid(a + 2, 1).toInt();
                    if (v > 0 && v < 12 && legacy[v] > 0 && alignment)
                        *alignment = legacy[v];
                }
            }

            // Inline styles. \b/\i accept a numeric weight; \r resets to the
            // style defaults.
            auto parseToggle = [&](const QLatin1String &name, bool *flag) {
                int pos = staticTag.indexOf(name);
                while (pos >= 0) {
                    const int valuePos = pos + name.size();
                    if (valuePos < staticTag.size() && staticTag.at(valuePos).isDigit()) {
                        int value = 0;
                        int q = valuePos;
                        while (q < staticTag.size() && staticTag.at(q).isDigit()) {
                            value = value * 10 + staticTag.at(q).digitValue();
                            ++q;
                        }
                        *flag = value != 0;
                    }
                    pos = staticTag.indexOf(name, pos + name.size());
                }
            };
            parseToggle(QLatin1String("\\b"), &style.bold);
            parseToggle(QLatin1String("\\i"), &style.italic);

            if (staticTag.contains(QLatin1String("\\r"))) {
                style = baseStyle ? *baseStyle : AssStyleInfo();
            }

            auto parseColorInto = [&](const QLatin1String &name, bool *hasColor,
                                      quint32 *color) -> bool {
                const int pos = staticTag.indexOf(name);
                if (pos < 0)
                    return false;
                int q = pos + name.size();
                if (q < staticTag.size() && staticTag.at(q) == QLatin1Char('&'))
                    ++q;
                if (q >= staticTag.size() || (staticTag.at(q) != QLatin1Char('H') &&
                                        staticTag.at(q) != QLatin1Char('h')))
                    return false; // e.g. \clip, not a colour
                ++q;
                QString hex;
                while (q < staticTag.size() && isHexDigit(staticTag.at(q))) {
                    hex.append(staticTag.at(q));
                    ++q;
                }
                if (hex.size() < 6)
                    return false;
                // ASS stores &HAABBGGRR; keep the RGB part.
                const QString rgb = hex.right(6);
                const uint b = rgb.mid(0, 2).toUInt(nullptr, 16);
                const uint g = rgb.mid(2, 2).toUInt(nullptr, 16);
                const uint r = rgb.mid(4, 2).toUInt(nullptr, 16);
                *color = (r << 16) | (g << 8) | b;
                *hasColor = true;
                return true;
            };
            if (!parseColorInto(QLatin1String("\\1c"), &style.hasColor,
                                &style.color)) {
                parseColorInto(QLatin1String("\\c"), &style.hasColor,
                               &style.color);
            }
            parseColorInto(QLatin1String("\\3c"), &style.hasOutlineColor,
                           &style.outlineColor);
            parseColorInto(QLatin1String("\\4c"), &style.hasShadowColor,
                           &style.shadowColor);

            // Karaoke: \k switches the syllable colour when it starts, \kf
            // fills it progressively and \ko highlights its outline. Duration
            // is in centiseconds and accumulates across the line.
            if (karaoke) {
                int kpos = staticLowerTag.indexOf(QLatin1String("\\k"));
                while (kpos >= 0) {
                    int q = kpos + 2;
                    SubtitleKaraoke syllable;
                    syllable.start = result.size();
                    syllable.startMs = karaokeTimeMs;
                    if (q < staticTag.size() && (staticTag.at(q) == QLatin1Char('f') ||
                                           staticTag.at(q) == QLatin1Char('F'))) {
                        syllable.fill = true;
                        ++q;
                    } else if (q < staticTag.size() && (staticTag.at(q) == QLatin1Char('o') ||
                                                  staticTag.at(q) == QLatin1Char('O'))) {
                        syllable.outline = true;
                        ++q;
                    }
                    int centiseconds = 0;
                    int digits = 0;
                    while (q < staticTag.size() && staticTag.at(q).isDigit()) {
                        centiseconds = centiseconds * 10 + staticTag.at(q).digitValue();
                        ++q;
                        ++digits;
                    }
                    if (digits > 0) {
                        syllable.durationMs = centiseconds * 10;
                        karaoke->append(syllable);
                        karaokeTimeMs += syllable.durationMs;
                        activeKaraoke = karaoke->size() - 1;
                    }
                    kpos = staticLowerTag.indexOf(QLatin1String("\\k"), kpos + 2);
                }
            }

            // \fsN changes the font size in script pixels; \fs+N and \fs-N
            // are relative to the current style size.
            int fs = staticLowerTag.indexOf(QLatin1String("\\fs"));
            while (fs >= 0) {
                int q = fs + 3;
                bool relative = false;
                int sign = 1;
                if (q < staticTag.size() && (staticTag.at(q) == QLatin1Char('+') ||
                                       staticTag.at(q) == QLatin1Char('-'))) {
                    relative = true;
                    if (staticTag.at(q) == QLatin1Char('-'))
                        sign = -1;
                    ++q;
                }
                int value = 0;
                int digits = 0;
                while (q < staticTag.size() && staticTag.at(q).isDigit()) {
                    value = value * 10 + staticTag.at(q).digitValue();
                    ++q;
                    ++digits;
                }
                if (digits > 0) {
                    style.fontSize = relative ? qMax(0, style.fontSize + sign * value)
                                              : value;
                }
                fs = staticLowerTag.indexOf(QLatin1String("\\fs"), fs + 3);
            }

            // \fscx/\fscy scale glyphs, \frz rotates around the anchor and
            // \fsp adds letter spacing. \fr is accepted as a \frz alias;
            // \frx/\fry are 3D rotations and are ignored.
            auto parseTransform = [&](const QLatin1String &name, double *value,
                                      double minimum, double maximum) -> bool {
                const int at = staticLowerTag.lastIndexOf(name);
                if (at < 0)
                    return false;
                double parsed = 0.0;
                if (!parseAssNumber(staticTag, at + name.size(), &parsed))
                    return false;
                *value = qBound(minimum, parsed, maximum);
                return true;
            };
            parseTransform(QLatin1String("\\fscx"), &style.scaleX, -1000.0, 1000.0);
            parseTransform(QLatin1String("\\fscy"), &style.scaleY, -1000.0, 1000.0);
            parseTransform(QLatin1String("\\fsp"), &style.spacing, -1000.0, 1000.0);
            if (!parseTransform(QLatin1String("\\frz"), &style.rotation,
                                -3600.0, 3600.0)) {
                parseTransform(QLatin1String("\\fr"), &style.rotation,
                               -3600.0, 3600.0);
            }

            // \fnName switches the font family; an empty \fn restores the
            // base style font.
            const int fnAt = staticLowerTag.lastIndexOf(QLatin1String("\\fn"));
            if (fnAt >= 0) {
                const int next = staticTag.indexOf(QLatin1Char('\\'), fnAt + 3);
                style.fontFamily = staticTag.mid(fnAt + 3, next < 0 ? staticTag.size() - fnAt - 3
                                                             : next - fnAt - 3)
                                           .trimmed();
                if (style.fontFamily.isEmpty() && baseStyle)
                    style.fontFamily = baseStyle->fontFamily;
            }

            // \bordN, \shadN, \xshadN and \yshadN use script pixels.
            const int bordAt = staticLowerTag.lastIndexOf(QLatin1String("\\bord"));
            if (bordAt >= 0) {
                double width = 0.0;
                if (parseAssNumber(staticTag, bordAt + 5, &width))
                    style.borderWidth = qMax(0.0, width);
            }
            const int xshadAt = staticLowerTag.lastIndexOf(QLatin1String("\\xshad"));
            if (xshadAt >= 0) {
                double value = 0.0;
                if (parseAssNumber(staticTag, xshadAt + 6, &value))
                    style.shadowX = qMax(0.0, value);
            }
            const int yshadAt = staticLowerTag.lastIndexOf(QLatin1String("\\yshad"));
            if (yshadAt >= 0) {
                double value = 0.0;
                if (parseAssNumber(staticTag, yshadAt + 6, &value))
                    style.shadowY = qMax(0.0, value);
            }
            const int shadAt = staticLowerTag.lastIndexOf(QLatin1String("\\shad"));
            if (shadAt >= 0) {
                double value = 0.0;
                if (parseAssNumber(staticTag, shadAt + 5, &value))
                    style.shadowX = style.shadowY = qMax(0.0, value);
            }

            // \alpha and \1a/\3a/\4a use ASS alpha (0 = opaque, 255 =
            // transparent) and map to painter alpha for text, outline and
            // shadow respectively.
            auto parseAlphaInto = [&](const QLatin1String &name,
                                      int *target) -> bool {
                const int pos = staticLowerTag.lastIndexOf(name);
                if (pos < 0)
                    return false;
                int q = pos + name.size();
                if (q < staticTag.size() && staticTag.at(q) == QLatin1Char('&'))
                    ++q;
                if (q >= staticTag.size() || (staticTag.at(q) != QLatin1Char('H') &&
                                        staticTag.at(q) != QLatin1Char('h')))
                    return false;
                ++q;
                QString hex;
                while (q < staticTag.size() && isHexDigit(staticTag.at(q)) && hex.size() < 2) {
                    hex.append(staticTag.at(q));
                    ++q;
                }
                if (hex.isEmpty())
                    return false;
                bool ok = false;
                const int alpha = hex.toInt(&ok, 16);
                if (!ok)
                    return false;
                *target = 255 - qBound(0, alpha, 255);
                return true;
            };
            if (!parseAlphaInto(QLatin1String("\\alpha"), &style.alpha))
                parseAlphaInto(QLatin1String("\\1a"), &style.alpha);
            parseAlphaInto(QLatin1String("\\3a"), &style.outlineAlpha);
            parseAlphaInto(QLatin1String("\\4a"), &style.shadowAlpha);

            // \pos(x,y) anchors the text at absolute script coordinates.
            const int posAt = staticLowerTag.indexOf(QLatin1String("\\pos("));
            if (posAt >= 0 && layout) {
                const int open = staticTag.indexOf(QLatin1Char('('), posAt);
                const int close = staticTag.indexOf(QLatin1Char(')'), open + 1);
                if (open > posAt && close > open) {
                    const QStringList xy =
                            staticTag.mid(open + 1, close - open - 1).split(QLatin1Char(','));
                    if (xy.size() >= 2) {
                        bool okX = false, okY = false;
                        const double x = xy.at(0).trimmed().toDouble(&okX);
                        const double y = xy.at(1).trimmed().toDouble(&okY);
                        if (okX && okY) {
                            layout->hasPosition = true;
                            layout->posX = x;
                            layout->posY = y;
                        }
                    }
                }
            }

            // \clip(...) and \iclip(...): either a rectangle
            // (x1,y1,x2,y2) or a vector path, optionally with a scale as the
            // first argument.
            if (layout) {
                int clipAt = staticLowerTag.indexOf(QLatin1String("\\iclip("));
                const bool inverse = clipAt >= 0;
                if (!inverse)
                    clipAt = staticLowerTag.indexOf(QLatin1String("\\clip("));
                if (clipAt >= 0) {
                    const int open = staticTag.indexOf(QLatin1Char('('), clipAt);
                    const int close = staticTag.indexOf(QLatin1Char(')'), open + 1);
                    if (open > clipAt && close > open) {
                        const QStringList args =
                                staticTag.mid(open + 1, close - open - 1)
                                        .split(QLatin1Char(','));
                        bool rectangle = (args.size() == 4);
                        double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
                        if (rectangle) {
                            bool okX1 = false, okY1 = false;
                            bool okX2 = false, okY2 = false;
                            x1 = args.at(0).trimmed().toDouble(&okX1);
                            y1 = args.at(1).trimmed().toDouble(&okY1);
                            x2 = args.at(2).trimmed().toDouble(&okX2);
                            y2 = args.at(3).trimmed().toDouble(&okY2);
                            rectangle = okX1 && okY1 && okX2 && okY2;
                        }
                        SubtitleClip clip;
                        if (rectangle) {
                            clip.enabled = true;
                            clip.inverse = inverse;
                            clip.x1 = qMin(x1, x2);
                            clip.y1 = qMin(y1, y2);
                            clip.x2 = qMax(x1, x2);
                            clip.y2 = qMax(y1, y2);
                        } else {
                            int pathArg = 0;
                            if (args.size() >= 2) {
                                bool ok = false;
                                const int scale = args.at(0).trimmed().toInt(&ok);
                                if (ok && scale > 0) {
                                    clip.pathScale = qBound(1, scale, 100);
                                    pathArg = 1;
                                }
                            }
                            clip.path = args.mid(pathArg).join(QLatin1Char(',')).trimmed();
                            clip.enabled = !clip.path.isEmpty();
                            clip.inverse = inverse;
                        }
                        if (clip.enabled)
                            layout->clip = clip;
                    }
                }
            }

            // \move(x1,y1,x2,y2[,t1,t2]) animates the anchor point. Without
            // times the movement spans the whole cue.
            if (layout) {
                const int moveAt = staticLowerTag.indexOf(QLatin1String("\\move("));
                if (moveAt >= 0) {
                    const int open = staticTag.indexOf(QLatin1Char('('), moveAt);
                    const int close = staticTag.indexOf(QLatin1Char(')'), open + 1);
                    if (open > moveAt && close > open) {
                        const QStringList args =
                                staticTag.mid(open + 1, close - open - 1)
                                        .split(QLatin1Char(','));
                        if (args.size() >= 4) {
                            bool okX1 = false, okY1 = false;
                            bool okX2 = false, okY2 = false;
                            const double x1 = args.at(0).trimmed().toDouble(&okX1);
                            const double y1 = args.at(1).trimmed().toDouble(&okY1);
                            const double x2 = args.at(2).trimmed().toDouble(&okX2);
                            const double y2 = args.at(3).trimmed().toDouble(&okY2);
                            if (okX1 && okY1 && okX2 && okY2) {
                                SubtitleMove move;
                                move.enabled = true;
                                move.x1 = x1;
                                move.y1 = y1;
                                move.x2 = x2;
                                move.y2 = y2;
                                if (args.size() >= 6) {
                                    bool okT1 = false, okT2 = false;
                                    const int t1 = args.at(4).trimmed().toInt(&okT1);
                                    const int t2 = args.at(5).trimmed().toInt(&okT2);
                                    if (okT1 && okT2) {
                                        move.startMs = qMax(0, t1);
                                        move.endMs = qMax(move.startMs, t2);
                                    }
                                }
                                layout->move = move;
                            }
                        }
                    }
                }
            }

            // \fad(in,out) and \fade(a1,a2,a3,t1,t2,t3,t4); times are in
            // milliseconds relative to the cue start.
            if (layout) {
                int fadeAt = staticLowerTag.indexOf(QLatin1String("\\fade("));
                bool customFade = true;
                if (fadeAt < 0) {
                    fadeAt = staticLowerTag.indexOf(QLatin1String("\\fad("));
                    customFade = false;
                }
                if (fadeAt >= 0) {
                    const int open = staticTag.indexOf(QLatin1Char('('), fadeAt);
                    const int close = staticTag.indexOf(QLatin1Char(')'), open + 1);
                    if (open >= 0 && close > open) {
                        const QStringList args = staticTag.mid(open + 1, close - open - 1)
                                                         .split(QLatin1Char(','));
                        QVector<int> values;
                        bool valid = true;
                        for (const QString &arg : args) {
                            bool ok = false;
                            const int value = arg.trimmed().toInt(&ok);
                            if (!ok) {
                                valid = false;
                                break;
                            }
                            values.append(value);
                        }
                        if (valid) {
                            SubtitleFade fade;
                            if (customFade && values.size() >= 7) {
                                fade.custom = true;
                                fade.a1 = qBound(0, values[0], 255);
                                fade.a2 = qBound(0, values[1], 255);
                                fade.a3 = qBound(0, values[2], 255);
                                fade.t1 = qMax(0, values[3]);
                                fade.t2 = qMax(fade.t1, values[4]);
                                fade.t3 = qMax(fade.t2, values[5]);
                                fade.t4 = qMax(fade.t3, values[6]);
                                layout->fade = fade;
                            } else if (!customFade && values.size() >= 2) {
                                fade.inMs = qMax(0, values[0]);
                                fade.outMs = qMax(0, values[1]);
                                layout->fade = fade;
                            }
                        }
                    }
                }
            }

            // \pN switches vector drawing mode. The following lines are
            // drawing commands ("m 0 0 l ..."), not subtitle text; skip them
            // until \p0.
            int p = 0;
            while ((p = staticTag.indexOf(QLatin1String("\\p"), p)) >= 0) {
                const int valuePos = p + 2;
                if (valuePos < staticTag.size() && staticTag.at(valuePos).isDigit()) {
                    int value = 0;
                    int q = valuePos;
                    while (q < staticTag.size() && staticTag.at(q).isDigit()) {
                        value = value * 10 + staticTag.at(q).digitValue();
                        ++q;
                    }
                    drawingMode = value;
                    if (drawing && value > 0) {
                        if (!drawing->commands.isEmpty())
                            drawing->commands.append(QLatin1Char(' '));
                        drawing->scale = value;
                        drawing->hasColor = style.hasColor;
                        drawing->color = style.color;
                        drawing->alpha = style.alpha;
                    }
                }
                p += 2;
            }
            i = end + 1;
            continue;
        }
        if (drawingMode > 0) {
            if (drawing)
                drawing->commands.append(text.at(i));
            ++i;
            continue;
        }
        if (text.at(i) == QLatin1Char('\\') && i + 1 < text.size()) {
            const QChar n = text.at(i + 1);
            if (n == QLatin1Char('N') || n == QLatin1Char('n')) {
                appendText(QLatin1Char('\n'));
                i += 2;
                continue;
            }
            if (n == QLatin1Char('h') || n == QLatin1Char('H')) {
                appendText(QLatin1Char(' '));
                i += 2;
                continue;
            }
        }
        appendText(text.at(i));
        ++i;
    }
    if (runs && result.isEmpty())
        runs->clear();
    return result;
}

QString stripHtmlTags(const QString &text)
{
    QString out;
    bool inTag = false;
    for (QChar c : text) {
        if (c == QLatin1Char('<'))
            inTag = true;
        else if (c == QLatin1Char('>'))
            inTag = false;
        else if (!inTag)
            out.append(c);
    }
    return out;
}

QString decodeEntities(QString text)
{
    text.replace(QLatin1String("&nbsp;"), QStringLiteral(" "));
    text.replace(QLatin1String("&lt;"), QStringLiteral("<"));
    text.replace(QLatin1String("&gt;"), QStringLiteral(">"));
    text.replace(QLatin1String("&quot;"), QStringLiteral("\""));
    text.replace(QLatin1String("&apos;"), QStringLiteral("'"));
    text.replace(QLatin1String("&mdash;"), QStringLiteral("\xE2\x80\x94"));
    text.replace(QLatin1String("&ndash;"), QStringLiteral("\xE2\x80\x93"));
    text.replace(QLatin1String("&hellip;"), QStringLiteral("\xE2\x80\xA6"));
    text.replace(QLatin1String("&ldquo;"), QStringLiteral("\xE2\x80\x9C"));
    text.replace(QLatin1String("&rdquo;"), QStringLiteral("\xE2\x80\x9D"));
    text.replace(QLatin1String("&lsquo;"), QStringLiteral("\xE2\x80\x98"));
    text.replace(QLatin1String("&rsquo;"), QStringLiteral("\xE2\x80\x99"));

    static const QRegularExpression numeric(
            QStringLiteral("&#(x?)([0-9A-Fa-f]+);"),
            QRegularExpression::CaseInsensitiveOption);
    QString out;
    int last = 0;
    auto it = numeric.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        out.append(text.mid(last, match.capturedStart() - last));
        bool ok = false;
        const char32_t code = char32_t(match.captured(2).toUInt(
                &ok, match.captured(1).isEmpty() ? 10 : 16));
        if (ok && code > 0 && code <= 0x10FFFF && (code < 0xD800 || code > 0xDFFF))
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            out.append(QString::fromUcs4(&code, 1));
#else
            out.append(QString::fromUcs4(reinterpret_cast<const uint *>(&code), 1));
#endif
        else
            out.append(match.captured(0));
        last = match.capturedEnd();
    }
    out.append(text.mid(last));
    // Decode &amp; last so "&amp;lt;" does not become "<".
    out.replace(QLatin1String("&amp;"), QStringLiteral("&"));
    return out;
}

QString normalizeText(QString text, int *alignment = nullptr)
{
    static const QRegularExpression br(QStringLiteral("<\\s*br\\s*/?\\s*>"),
                                       QRegularExpression::CaseInsensitiveOption);
    text.replace(br, QStringLiteral("\n"));
    text = stripAssTags(text, alignment);
    text = stripHtmlTags(text);
    return decodeEntities(text);
}

struct AssContext {
    SubtitleLayout document;
    QMap<QString, AssStyleInfo> styles;
};

QStringList assSplitFields(const QString &body, int count)
{
    QStringList fields;
    fields.reserve(count + 1);
    int pos = 0;
    for (int i = 0; i < count; ++i) {
        const int comma = body.indexOf(QLatin1Char(','), pos);
        if (comma < 0)
            break;
        fields.append(body.mid(pos, comma - pos));
        pos = comma + 1;
    }
    fields.append(body.mid(pos));
    return fields;
}

QMap<QString, int> assFormatFields(const QString &line)
{
    QMap<QString, int> fields;
    const int colon = line.indexOf(QLatin1Char(':'));
    if (colon < 0)
        return fields;
    const QStringList names = line.mid(colon + 1).split(QLatin1Char(','));
    for (int i = 0; i < names.size(); ++i) {
        const QString name = names.at(i).trimmed().toLower();
        if (!name.isEmpty())
            fields.insert(name, i);
    }
    return fields;
}

AssStyleInfo assStyleForName(const AssContext &ctx, const QString &name)
{
    auto it = ctx.styles.constFind(name);
    if (it != ctx.styles.constEnd())
        return it.value();
    if (!name.isEmpty()) {
        for (auto i = ctx.styles.constBegin(); i != ctx.styles.constEnd(); ++i) {
            if (i.key().compare(name, Qt::CaseInsensitive) == 0)
                return i.value();
        }
    }
    return AssStyleInfo();
}

void parseAssHeader(const QString &text, AssContext *ctx)
{
    if (!ctx)
        return;
    enum Section { None, ScriptInfo, Styles };
    Section section = None;
    QMap<QString, int> styleFormat;
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));

    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.startsWith(QLatin1Char('['))) {
            const QString lower = line.toLower();
            section = lower == QLatin1String("[script info]")
                    ? ScriptInfo
                    : lower.contains(QLatin1String("styles")) ? Styles : None;
            continue;
        }
        if (section == ScriptInfo) {
            const int colon = line.indexOf(QLatin1Char(':'));
            if (colon <= 0)
                continue;
            const QString key = line.left(colon).trimmed().toLower();
            const QString value = line.mid(colon + 1).trimmed();
            if (key == QLatin1String("playresx"))
                ctx->document.playResX = qMax(0, value.toInt());
            else if (key == QLatin1String("playresy"))
                ctx->document.playResY = qMax(0, value.toInt());
        } else if (section == Styles) {
            if (line.startsWith(QLatin1String("Format:"), Qt::CaseInsensitive)) {
                styleFormat = assFormatFields(line);
            } else if (line.startsWith(QLatin1String("Style:"), Qt::CaseInsensitive) &&
                       !styleFormat.isEmpty()) {
                const QStringList fields =
                        assSplitFields(line.mid(6), styleFormat.size() - 1);
                auto value = [&](const char *name) -> QString {
                    const int index = styleFormat.value(QString::fromLatin1(name), -1);
                    return index >= 0 && index < fields.size()
                            ? fields.at(index).trimmed() : QString();
                };
                AssStyleInfo style;
                style.fontSize = qBound(0, value("fontsize").toInt(), 1000);
                style.fontFamily = value("fontname");
                style.bold = value("bold").toInt() != 0;
                style.italic = value("italic").toInt() != 0;
                double number = 0.0;
                if (parseAssNumber(value("outline"), 0, &number))
                    style.borderWidth = qMax(0.0, number);
                if (parseAssNumber(value("shadow"), 0, &number)) {
                    style.shadowX = qMax(0.0, number);
                    style.shadowY = style.shadowX;
                }
                if (parseAssNumber(value("scalex"), 0, &number))
                    style.scaleX = qBound(-1000.0, number, 1000.0);
                if (parseAssNumber(value("scaley"), 0, &number))
                    style.scaleY = qBound(-1000.0, number, 1000.0);
                if (parseAssNumber(value("spacing"), 0, &number))
                    style.spacing = qBound(-1000.0, number, 1000.0);
                if (parseAssNumber(value("angle"), 0, &number))
                    style.rotation = qBound(-3600.0, number, 3600.0);
                quint32 rgb = 0;
                if (parseAssColor(value("primarycolour"), &rgb)) {
                    style.hasColor = true;
                    style.color = rgb;
                }
                if (parseAssColor(value("secondarycolour"), &rgb)) {
                    style.hasSecondaryColor = true;
                    style.secondaryColor = rgb;
                }
                if (parseAssColor(value("outlinecolour"), &rgb, &style.outlineAlpha)) {
                    style.hasOutlineColor = true;
                    style.outlineColor = rgb;
                }
                if (parseAssColor(value("backcolour"), &rgb, &style.shadowAlpha)) {
                    style.hasShadowColor = true;
                    style.shadowColor = rgb;
                    style.hasBackColor = true;
                    style.backColor = rgb;
                    style.backAlpha = style.shadowAlpha;
                }
                const int borderStyle = value("borderstyle").toInt();
                if (borderStyle == 1 || borderStyle == 3)
                    style.borderStyle = borderStyle;
                const int alignment = value("alignment").toInt();
                if (alignment >= 1 && alignment <= 9)
                    style.alignment = alignment;
                style.marginL = qMax(0, value("marginl").toInt());
                style.marginR = qMax(0, value("marginr").toInt());
                style.marginV = qMax(0, value("marginv").toInt());
                const QString name = value("name");
                if (!name.isEmpty())
                    ctx->styles.insert(name, style);
            }
        }
    }
    // ASS defaults to a 384x288 script canvas when PlayRes is absent.
    if (ctx->document.playResX <= 0 || ctx->document.playResY <= 0) {
        ctx->document.playResX = 384;
        ctx->document.playResY = 288;
    }
}

struct AssDialogueFormat {
    int start = -1;
    int end = -1;
    int layer = -1;
    int text = -1;
    int style = -1;
    int marginL = -1;
    int marginR = -1;
    int marginV = -1;
};

AssDialogueFormat assDialogueFormat(const QString &line)
{
    AssDialogueFormat fmt;
    const QMap<QString, int> fields = assFormatFields(line);
    fmt.start = fields.value(QStringLiteral("start"), -1);
    fmt.end = fields.value(QStringLiteral("end"), -1);
    fmt.layer = fields.value(QStringLiteral("layer"), -1);
    fmt.text = fields.value(QStringLiteral("text"), -1);
    fmt.style = fields.value(QStringLiteral("style"), -1);
    fmt.marginL = fields.value(QStringLiteral("marginl"), -1);
    fmt.marginR = fields.value(QStringLiteral("marginr"), -1);
    fmt.marginV = fields.value(QStringLiteral("marginv"), -1);
    return fmt;
}

// \t without an explicit end runs until the cue ends.
void resolveTransitionEnds(SubtitleCue *cue)
{
    if (!cue || cue->transitions.isEmpty())
        return;
    const int durationMs = int(qMax<qint64>(0, cue->endUs - cue->startUs) / 1000);
    for (SubtitleTransition &transition : cue->transitions) {
        if (transition.endMs < 0)
            transition.endMs = durationMs;
    }
}

bool parseAssDialogueLine(const QString &body, const AssDialogueFormat &fmt,
                          const AssContext &ctx, SubtitleCue *cue)
{
    if (!cue || fmt.text < 0)
        return false;
    const QStringList fields = assSplitFields(body, fmt.text);
    if (fields.size() <= fmt.text)
        return false;
    if (fmt.start >= 0 && fmt.end >= 0) {
        if (fmt.start >= fields.size() || fmt.end >= fields.size())
            return false;
        cue->startUs = parseAssTime(fields.at(fmt.start));
        cue->endUs = parseAssTime(fields.at(fmt.end));
    }
    if (fmt.layer >= 0 && fmt.layer < fields.size()) {
        bool ok = false;
        const int layer = fields.at(fmt.layer).trimmed().toInt(&ok);
        if (ok)
            cue->layer = layer;
    }

    AssStyleInfo style;
    if (fmt.style >= 0 && fmt.style < fields.size())
        style = assStyleForName(ctx, fields.at(fmt.style).trimmed());

    cue->alignment = style.alignment;
    cue->layout = ctx.document;
    cue->layout.fontSize = style.fontSize;
    cue->layout.fontFamily = style.fontFamily;
    cue->layout.borderWidth = style.borderWidth;
    cue->layout.shadowX = style.shadowX;
    cue->layout.shadowY = style.shadowY;
    cue->layout.alpha = style.alpha;
    auto margin = [&](int index, int fallback) {
        if (index < 0 || index >= fields.size())
            return fallback;
        bool ok = false;
        const int value = fields.at(index).trimmed().toInt(&ok);
        return ok && value > 0 ? value : fallback;
    };
    cue->layout.marginL = margin(fmt.marginL, style.marginL);
    cue->layout.marginR = margin(fmt.marginR, style.marginR);
    cue->layout.marginV = margin(fmt.marginV, style.marginV);
    cue->layout.borderStyle = style.borderStyle;
    cue->layout.hasBackColor = style.hasBackColor;
    cue->layout.backColor = style.backColor;
    cue->layout.backAlpha = style.backAlpha;
    cue->hasSecondaryColor = style.hasSecondaryColor;
    cue->secondaryColor = style.secondaryColor;

    cue->text = stripAssTags(decodeEntities(fields.at(fmt.text)), &cue->alignment,
                             &cue->runs, &style, &cue->layout, &cue->drawing,
                             &cue->karaoke, &cue->transitions);
    cue->drawing.commands = cue->drawing.commands.trimmed();
    resolveTransitionEnds(cue);
    return true;
}

} // namespace

QString SubtitleParser::decodeBytes(const QByteArray &raw, const QString &codepage)
{
    if (raw.isEmpty())
        return QString();

    QString encoding;
    if (codepage.compare(QLatin1String("auto"), Qt::CaseInsensitive) != 0 &&
        !codepage.isEmpty())
        encoding = codepage;
    else if (raw.startsWith("\xef\xbb\xbf"))
        encoding = QStringLiteral("UTF-8");
    else if (raw.startsWith("\xff\xfe"))
        encoding = QStringLiteral("UTF-16LE");
    else if (raw.startsWith("\xfe\xff"))
        encoding = QStringLiteral("UTF-16BE");

    if (!encoding.isEmpty()) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        QStringDecoder decoder(encoding.toUtf8().constData());
        QString text = decoder.decode(raw);
        if (!decoder.hasError())
            return text;
#else
        QTextCodec *codec = QTextCodec::codecForName(encoding.toUtf8());
        if (codec) {
            QTextCodec::ConverterState state;
            QString text = codec->toUnicode(raw.constData(), raw.size(), &state);
            if (state.invalidChars == 0)
                return text;
        }
#endif
    }

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QStringDecoder utf8(QStringLiteral("UTF-8").toUtf8().constData());
    QString text = utf8.decode(raw);
    if (!utf8.hasError())
        return text;

    QStringDecoder gb(QStringLiteral("GB18030").toUtf8().constData());
    text = gb.decode(raw);
    if (!gb.hasError())
        return text;
#else
    QTextCodec *utf8 = QTextCodec::codecForName("UTF-8");
    if (utf8) {
        QTextCodec::ConverterState state;
        QString text = utf8->toUnicode(raw.constData(), raw.size(), &state);
        if (state.invalidChars == 0)
            return text;
    }

    QTextCodec *gb = QTextCodec::codecForName("GB18030");
    if (gb) {
        QTextCodec::ConverterState state;
        QString text = gb->toUnicode(raw.constData(), raw.size(), &state);
        if (state.invalidChars == 0)
            return text;
    }
#endif

    return QString::fromLocal8Bit(raw);
}

bool SubtitleParser::parseSrt(const QString &text, QVector<SubtitleCue> *cues)
{
    if (!cues)
        return false;
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    int i = 0;
    bool found = false;
    while (i < lines.size()) {
        const QString line = lines[i].trimmed();
        if (line.isEmpty()) {
            ++i;
            continue;
        }
        if (!line.contains(QLatin1String("-->"))) {
            ++i;
            continue;
        }
        const QStringList times = line.split(QLatin1String("-->"));
        if (times.size() < 2) {
            ++i;
            continue;
        }
        SubtitleCue cue;
        cue.startUs = parseSrtTime(times[0]);
        QString endPart = times[1].trimmed();
        const int space = endPart.indexOf(QLatin1Char(' '));
        if (space > 0)
            endPart = endPart.left(space);
        cue.endUs = parseSrtTime(endPart);
        ++i;
        QStringList textLines;
        while (i < lines.size() && !lines[i].trimmed().isEmpty()) {
            textLines.append(lines[i]);
            ++i;
        }
        cue.text = normalizeText(textLines.join(QLatin1Char('\n')));
        if (!cue.text.trimmed().isEmpty()) {
            cues->append(cue);
            found = true;
        }
    }
    sortCues(cues);
    return found;
}

bool SubtitleParser::parseAss(const QString &text, QVector<SubtitleCue> *cues)
{
    if (!cues)
        return false;
    AssContext ctx;
    parseAssHeader(text, &ctx);

    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    AssDialogueFormat fmt;
    bool inEvents = false;
    bool found = false;

    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (line.startsWith(QLatin1Char('['))) {
            inEvents = line.compare(QLatin1String("[Events]"), Qt::CaseInsensitive) == 0;
            continue;
        }
        if (!inEvents)
            continue;
        if (line.startsWith(QLatin1String("Format:"), Qt::CaseInsensitive) &&
            fmt.text < 0) {
            fmt = assDialogueFormat(line);
            continue;
        }
        if (!line.startsWith(QLatin1String("Dialogue:"), Qt::CaseInsensitive))
            continue;

        SubtitleCue cue;
        if (!parseAssDialogueLine(line.mid(9), fmt, ctx, &cue))
            continue;
        if (!cue.text.trimmed().isEmpty() || !cue.drawing.isEmpty()) {
            cues->append(cue);
            found = true;
        }
    }
    sortCues(cues);
    return found;
}

bool SubtitleParser::parseWebVtt(const QString &text, QVector<SubtitleCue> *cues)
{
    if (!cues)
        return false;
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    int i = 0;
    bool found = false;
    while (i < lines.size()) {
        const QString line = lines[i].trimmed();
        if (line.isEmpty()) {
            ++i;
            continue;
        }
        const QString upper = line.toUpper();
        if (upper.startsWith(QLatin1String("WEBVTT")) ||
            upper.startsWith(QLatin1String("NOTE")) ||
            upper.startsWith(QLatin1String("STYLE")) ||
            upper.startsWith(QLatin1String("REGION"))) {
            // Header/comment/style blocks run until the next blank line.
            while (i < lines.size() && !lines[i].trimmed().isEmpty())
                ++i;
            continue;
        }
        if (!line.contains(QLatin1String("-->"))) {
            ++i; // cue identifier
            continue;
        }
        const QStringList times = line.split(QLatin1String("-->"));
        if (times.size() < 2) {
            ++i;
            continue;
        }
        SubtitleCue cue;
        cue.startUs = parseSrtTime(times[0]);
        QString endPart = times[1].trimmed();
        const int space = endPart.indexOf(QLatin1Char(' '));
        if (space > 0)
            endPart = endPart.left(space);
        cue.endUs = parseSrtTime(endPart);
        ++i;
        QStringList textLines;
        while (i < lines.size() && !lines[i].trimmed().isEmpty()) {
            textLines.append(lines[i]);
            ++i;
        }
        cue.text = normalizeText(textLines.join(QLatin1Char('\n')));
        if (!cue.text.trimmed().isEmpty()) {
            cues->append(cue);
            found = true;
        }
    }
    sortCues(cues);
    return found;
}

bool SubtitleParser::parseMicroDvd(const QString &text, QVector<SubtitleCue> *cues)
{
    if (!cues)
        return false;
    static const QRegularExpression lineRe(
            QStringLiteral("^\\{\\s*(\\d+)\\s*\\}\\{\\s*(\\d+)\\s*\\}(.*)$"));
    static const QRegularExpression tagRe(QStringLiteral("\\{[^}]*\\}"));
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    double fps = 25.0;
    bool found = false;
    for (const QString &rawLine : lines) {
        const QRegularExpressionMatch match = lineRe.match(rawLine.trimmed());
        if (!match.hasMatch())
            continue;
        const qint64 startFrame = match.captured(1).toLongLong();
        const qint64 endFrame = match.captured(2).toLongLong();
        QString body = match.captured(3);
        if (startFrame == endFrame) {
            bool ok = false;
            const double value = body.trimmed().toDouble(&ok);
            if (ok && value >= 15.0 && value <= 60.0) {
                fps = value; // {1}{1}23.976 declares the frame rate
                continue;
            }
        }
        body.replace(QLatin1Char('|'), QLatin1Char('\n'));
        body.remove(tagRe);
        body = normalizeText(body);
        SubtitleCue cue;
        cue.startUs = qRound64(double(startFrame) * 1000000.0 / fps);
        cue.endUs = qRound64(double(endFrame) * 1000000.0 / fps);
        if (!body.trimmed().isEmpty()) {
            cue.text = body;
            cues->append(cue);
            found = true;
        }
    }
    sortCues(cues);
    return found;
}

bool SubtitleParser::parseSami(const QString &text, QVector<SubtitleCue> *cues)
{
    if (!cues)
        return false;
    static const QRegularExpression syncRe(
            QStringLiteral("<\\s*sync\\b[^>]*\\bstart\\s*=\\s*[\"']?(\\d+)"),
            QRegularExpression::CaseInsensitiveOption);
    QVector<QRegularExpressionMatch> matches;
    auto it = syncRe.globalMatch(text);
    while (it.hasNext())
        matches.append(it.next());
    if (matches.isEmpty())
        return false;

    struct SyncItem {
        qint64 startUs = 0;
        QString text;
    };
    QVector<SyncItem> items;
    items.reserve(matches.size());
    for (int i = 0; i < matches.size(); ++i) {
        const int bodyBegin = matches[i].capturedEnd(0);
        const int bodyEnd = i + 1 < matches.size()
                ? matches[i + 1].capturedStart(0) : text.size();
        SyncItem item;
        item.startUs = matches[i].captured(1).toLongLong() * 1000;
        item.text = normalizeText(text.mid(bodyBegin, bodyEnd - bodyBegin));
        items.append(item);
    }

    bool found = false;
    for (int i = 0; i < items.size(); ++i) {
        if (items[i].text.trimmed().isEmpty())
            continue;
        SubtitleCue cue;
        cue.startUs = items[i].startUs;
        if (i + 1 < items.size() && items[i + 1].startUs > items[i].startUs)
            cue.endUs = items[i + 1].startUs;
        else
            cue.endUs = cue.startUs + 3000000;
        cue.text = items[i].text.trimmed();
        cues->append(cue);
        found = true;
    }
    sortCues(cues);
    return found;
}

bool SubtitleParser::parseSubViewer(const QString &text, QVector<SubtitleCue> *cues)
{
    if (!cues)
        return false;
    static const QRegularExpression timeRe(
            QStringLiteral("^\\s*(\\d{1,3}:\\d{2}:\\d{2}[.,]\\d{1,3})\\s*,"
                           "\\s*(\\d{1,3}:\\d{2}:\\d{2}[.,]\\d{1,3})\\s*$"));
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    int i = 0;
    bool found = false;
    while (i < lines.size()) {
        const QRegularExpressionMatch match = timeRe.match(lines[i]);
        if (!match.hasMatch()) {
            ++i;
            continue;
        }
        SubtitleCue cue;
        cue.startUs = parseSrtTime(match.captured(1));
        cue.endUs = parseSrtTime(match.captured(2));
        ++i;
        QStringList textLines;
        while (i < lines.size() && !timeRe.match(lines[i]).hasMatch()) {
            if (lines[i].trimmed().isEmpty()) {
                ++i;
                break;
            }
            textLines.append(lines[i]);
            ++i;
        }
        QString body = textLines.join(QLatin1Char('\n'));
        body.replace(QLatin1String("[br]"), QStringLiteral("\n"),
                     Qt::CaseInsensitive);
        cue.text = normalizeText(body);
        if (!cue.text.trimmed().isEmpty()) {
            cues->append(cue);
            found = true;
        }
    }
    sortCues(cues);
    return found;
}

SubtitleCue SubtitleParser::makePacketCue(const QByteArray &payload, const QString &format,
                                          qint64 ptsUs, qint64 durationUs,
                                          const QString &codepage,
                                          const QByteArray &assHeader)
{
    SubtitleCue cue;
    cue.startUs = ptsUs;
    cue.endUs = ptsUs + (durationUs > 0 ? durationUs : 3000000);
    const QString fmt = format.toLower();

    if (fmt == QLatin1String("tx3g")) {
        // 2-byte text length followed by UTF-8 or UTF-16 (with BOM).
        if (payload.size() >= 2) {
            int len = (quint8(payload.at(0)) << 8) | quint8(payload.at(1));
            len = qMin(len, payload.size() - 2);
            QByteArray text = payload.mid(2, len);
            if (text.startsWith("\xfe\xff") || text.startsWith("\xff\xfe"))
                cue.text = decodeBytes(text);
            else
                cue.text = QString::fromUtf8(text);
        }
        return cue;
    }

    QString text = decodeBytes(payload, codepage);
    if (fmt == QLatin1String("ass") || fmt == QLatin1String("ssa")) {
        // Matroska ASS packets carry the Dialogue fields without the
        // "Dialogue:" prefix: ReadOrder, Layer, Style, Name, MarginL,
        // MarginR, MarginV, Effect, Text. The style table and PlayRes come
        // from CodecPrivate.
        AssContext ctx;
        parseAssHeader(assHeader.isEmpty() ? QString() : decodeBytes(assHeader), &ctx);
        AssDialogueFormat fields;
        fields.layer = 1;
        fields.style = 2;
        fields.marginL = 4;
        fields.marginR = 5;
        fields.marginV = 6;
        fields.text = 8;
        if (!parseAssDialogueLine(text, fields, ctx, &cue))
            cue.text = stripAssTags(decodeEntities(text), &cue.alignment, &cue.runs,
                                    nullptr, nullptr, nullptr, &cue.karaoke,
                                    &cue.transitions);
        resolveTransitionEnds(&cue);
    } else {
        cue.text = normalizeText(text);
    }
    return cue;
}

int SubtitleCue::opacityAt(qint64 positionUs) const
{
    const qint64 elapsedUs = qMax<qint64>(0, positionUs - startUs);
    const qint64 remainingUs = qMax<qint64>(0, endUs - positionUs);
    const int elapsedMs = int(qMin<qint64>(elapsedUs / 1000, 1000000000));

    if (layout.fade.custom) {
        const SubtitleFade &f = layout.fade;
        int alpha = f.a3;
        if (elapsedMs <= f.t1) {
            alpha = f.a1;
        } else if (elapsedMs <= f.t2) {
            alpha = f.t2 > f.t1
                    ? f.a1 + (f.a2 - f.a1) * (elapsedMs - f.t1) / (f.t2 - f.t1)
                    : f.a2;
        } else if (elapsedMs <= f.t3) {
            alpha = f.a2;
        } else if (elapsedMs <= f.t4) {
            alpha = f.t4 > f.t3
                    ? f.a2 + (f.a3 - f.a2) * (elapsedMs - f.t3) / (f.t4 - f.t3)
                    : f.a3;
        }
        // ASS alpha: 0 is opaque, 255 is transparent.
        return qBound(0, 255 - qBound(0, alpha, 255), 255);
    }

    int opacity = 255;
    if (layout.fade.inMs > 0 && elapsedUs < qint64(layout.fade.inMs) * 1000)
        opacity = int(elapsedUs * 255 / (qint64(layout.fade.inMs) * 1000));
    if (layout.fade.outMs > 0 &&
        remainingUs < qint64(layout.fade.outMs) * 1000) {
        const int out = int(remainingUs * 255 / (qint64(layout.fade.outMs) * 1000));
        opacity = qMin(opacity, out);
    }
    return qBound(0, opacity, 255);
}

SubtitleLayout SubtitleCue::layoutAt(qint64 positionUs) const
{
    SubtitleLayout result = layout;
    result.opacity = opacityAt(positionUs);
    result.elapsedMs = qMax<qint64>(0, positionUs - startUs) / 1000;
    if (!result.move.enabled)
        return result;

    const qint64 elapsedUs = qMax<qint64>(0, positionUs - startUs);
    const int elapsedMs = int(qMin<qint64>(elapsedUs / 1000, 1000000000));
    const int cueMs = int(qMin<qint64>(
            qMax<qint64>(0, endUs - startUs) / 1000, 1000000000));
    const SubtitleMove &move = result.move;
    const int endMs = move.endMs > 0 ? move.endMs : cueMs;

    double x = move.x2;
    double y = move.y2;
    if (elapsedMs <= move.startMs) {
        x = move.x1;
        y = move.y1;
    } else if (elapsedMs < endMs) {
        const double progress =
                double(elapsedMs - move.startMs) / double(endMs - move.startMs);
        x = move.x1 + (move.x2 - move.x1) * progress;
        y = move.y1 + (move.y2 - move.y1) * progress;
    }
    result.hasPosition = true;
    result.posX = x;
    result.posY = y;
    return result;
}

void SubtitleParser::sortCues(QVector<SubtitleCue> *cues)
{
    if (!cues)
        return;
    std::stable_sort(cues->begin(), cues->end(),
                     [](const SubtitleCue &a, const SubtitleCue &b) {
                         return a.startUs < b.startUs;
                     });
}

QVector<SubtitleCue> SubtitleParser::activeCues(const QVector<SubtitleCue> &cues,
                                                qint64 positionUs)
{
    QVector<SubtitleCue> active;
    for (const SubtitleCue &cue : cues) {
        if (cue.startUs > positionUs)
            break;
        if (cue.endUs > positionUs &&
            (!cue.text.isEmpty() || !cue.drawing.isEmpty()))
            active.append(cue);
    }
    std::stable_sort(active.begin(), active.end(),
                     [](const SubtitleCue &a, const SubtitleCue &b) {
                         return a.layer < b.layer;
                     });
    return active;
}

bool SubtitleParser::loadFile(const QString &path, QVector<SubtitleCue> *cues,
                              QString *format, const QString &codepage)
{
    if (!cues)
        return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray raw = file.readAll();
    file.close();
    const QString text = decodeBytes(raw, codepage);
    const QString suffix = QFileInfo(path).suffix().toLower();
    const QString trimmed = text.trimmed();

    static const QRegularExpression microDvdRe(
            QStringLiteral("^\\{\\s*\\d+\\s*\\}\\{\\s*\\d+\\s*\\}"));
    const bool isMicroDvd = microDvdRe.match(trimmed).hasMatch();
    const bool isVtt = trimmed.startsWith(QLatin1String("WEBVTT"),
                                          Qt::CaseInsensitive);
    const bool isSami = text.contains(QLatin1String("<SYNC"), Qt::CaseInsensitive) ||
            text.contains(QLatin1String("<SAMI"), Qt::CaseInsensitive);
    const bool isAss = text.contains(QLatin1String("[Events]"), Qt::CaseInsensitive) ||
            text.contains(QLatin1String("[Script Info]"), Qt::CaseInsensitive);

    QString detected;
    auto attempt = [&](bool (*parser)(const QString &, QVector<SubtitleCue> *),
                       const char *name) {
        QVector<SubtitleCue> parsed;
        if (!parser(text, &parsed) || parsed.isEmpty())
            return false;
        cues->append(parsed);
        detected = QString::fromLatin1(name);
        return true;
    };

    bool ok = false;
    if (suffix == QLatin1String("ass") || suffix == QLatin1String("ssa")) {
        ok = attempt(&SubtitleParser::parseAss, "ass") ||
             attempt(&SubtitleParser::parseSrt, "srt");
    } else if (suffix == QLatin1String("vtt") || suffix == QLatin1String("webvtt")) {
        ok = attempt(&SubtitleParser::parseWebVtt, "vtt") ||
             attempt(&SubtitleParser::parseSrt, "srt");
    } else if (suffix == QLatin1String("smi") || suffix == QLatin1String("sami")) {
        ok = attempt(&SubtitleParser::parseSami, "sami") ||
             attempt(&SubtitleParser::parseSrt, "srt");
    } else if (suffix == QLatin1String("sub")) {
        if (isMicroDvd)
            ok = attempt(&SubtitleParser::parseMicroDvd, "microdvd");
        else if (isSami)
            ok = attempt(&SubtitleParser::parseSami, "sami");
        else if (isVtt)
            ok = attempt(&SubtitleParser::parseWebVtt, "vtt");
        else if (isAss)
            ok = attempt(&SubtitleParser::parseAss, "ass");
        else
            ok = attempt(&SubtitleParser::parseSubViewer, "subviewer");
        if (!ok)
            ok = attempt(&SubtitleParser::parseSrt, "srt");
    } else {
        if (isVtt)
            ok = attempt(&SubtitleParser::parseWebVtt, "vtt");
        else if (isSami)
            ok = attempt(&SubtitleParser::parseSami, "sami");
        else if (isMicroDvd)
            ok = attempt(&SubtitleParser::parseMicroDvd, "microdvd");
        else if (isAss)
            ok = attempt(&SubtitleParser::parseAss, "ass");
        else
            ok = attempt(&SubtitleParser::parseSrt, "srt");
        if (!ok && !isVtt)
            ok = attempt(&SubtitleParser::parseSubViewer, "subviewer");
        if (!ok && !isAss)
            ok = attempt(&SubtitleParser::parseAss, "ass");
    }
    if (format)
        *format = detected;
    return ok;
}

} // namespace media
} // namespace dmr
