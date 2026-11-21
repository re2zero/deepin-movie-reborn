// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "subtitle.h"

#include <QFile>
#include <QFileInfo>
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

QString stripAssTags(const QString &text, int *alignment,
                     QVector<SubtitleStyleRun> *runs = nullptr)
{
    struct AssStyle {
        bool bold = false;
        bool italic = false;
        bool hasColor = false;
        quint32 color = 0;
    } style;

    auto sameStyle = [](const SubtitleStyleRun &run, const AssStyle &s) {
        return run.bold == s.bold && run.italic == s.italic &&
               run.hasColor == s.hasColor &&
               (!s.hasColor || run.color == s.color);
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
                runs->append(run);
            }
            runs->last().length = result.size() + 1 - runs->last().start;
        }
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
            const int an = tag.indexOf(QLatin1String("\\an"));
            if (an >= 0 && an + 3 < tag.size()) {
                bool ok = false;
                const int v = tag.mid(an + 3, 1).toInt(&ok);
                if (ok && v >= 1 && v <= 9 && alignment)
                    *alignment = v;
            } else {
                // Legacy \aN alignment (SSA), mapped to numpad values.
                static const int legacy[12] = {0, 1, 2, 3, 0, 5, 6, 7, 0, 9, 10, 11};
                const int a = tag.indexOf(QLatin1String("\\a"));
                if (a >= 0 && a + 2 < tag.size() && tag.at(a + 2).isDigit()) {
                    const int v = tag.mid(a + 2, 1).toInt();
                    if (v > 0 && v < 12 && legacy[v] > 0 && alignment)
                        *alignment = legacy[v];
                }
            }

            // Inline styles. \b/\i accept a numeric weight; \r resets to the
            // style defaults.
            auto parseToggle = [&](const QLatin1String &name, bool *flag) {
                int pos = tag.indexOf(name);
                while (pos >= 0) {
                    const int valuePos = pos + name.size();
                    if (valuePos < tag.size() && tag.at(valuePos).isDigit()) {
                        int value = 0;
                        int q = valuePos;
                        while (q < tag.size() && tag.at(q).isDigit()) {
                            value = value * 10 + tag.at(q).digitValue();
                            ++q;
                        }
                        *flag = value != 0;
                    }
                    pos = tag.indexOf(name, pos + name.size());
                }
            };
            parseToggle(QLatin1String("\\b"), &style.bold);
            parseToggle(QLatin1String("\\i"), &style.italic);

            if (tag.contains(QLatin1String("\\r"))) {
                style.bold = false;
                style.italic = false;
                style.hasColor = false;
                style.color = 0;
            }

            auto parseColor = [&](const QLatin1String &name) -> bool {
                const int pos = tag.indexOf(name);
                if (pos < 0)
                    return false;
                int q = pos + name.size();
                if (q < tag.size() && tag.at(q) == QLatin1Char('&'))
                    ++q;
                if (q >= tag.size() || (tag.at(q) != QLatin1Char('H') &&
                                        tag.at(q) != QLatin1Char('h')))
                    return false; // e.g. \clip, not a colour
                ++q;
                QString hex;
                while (q < tag.size() && isHexDigit(tag.at(q))) {
                    hex.append(tag.at(q));
                    ++q;
                }
                if (hex.size() < 6)
                    return false;
                // ASS stores &HAABBGGRR; keep the RGB part.
                const QString rgb = hex.right(6);
                const uint b = rgb.mid(0, 2).toUInt(nullptr, 16);
                const uint g = rgb.mid(2, 2).toUInt(nullptr, 16);
                const uint r = rgb.mid(4, 2).toUInt(nullptr, 16);
                style.color = (r << 16) | (g << 8) | b;
                style.hasColor = true;
                return true;
            };
            if (!parseColor(QLatin1String("\\1c")))
                parseColor(QLatin1String("\\c"));

            // \pN switches vector drawing mode. The following lines are
            // drawing commands ("m 0 0 l ..."), not subtitle text; skip them
            // until \p0.
            int p = 0;
            while ((p = tag.indexOf(QLatin1String("\\p"), p)) >= 0) {
                const int valuePos = p + 2;
                if (valuePos < tag.size() && tag.at(valuePos).isDigit()) {
                    int value = 0;
                    int q = valuePos;
                    while (q < tag.size() && tag.at(q).isDigit()) {
                        value = value * 10 + tag.at(q).digitValue();
                        ++q;
                    }
                    drawingMode = value;
                }
                p += 2;
            }
            i = end + 1;
            continue;
        }
        if (drawingMode > 0) {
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
    const QStringList lines = text.split(QRegularExpression(QStringLiteral("\\r?\\n")));
    int startIdx = -1, endIdx = -1, textIdx = -1;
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
        if (line.startsWith(QLatin1String("Format:"), Qt::CaseInsensitive) && startIdx < 0) {
            const QStringList fields = line.mid(7).split(QLatin1Char(','));
            for (int i = 0; i < fields.size(); ++i) {
                const QString f = fields[i].trimmed().toLower();
                if (f == QLatin1String("start"))
                    startIdx = i;
                else if (f == QLatin1String("end"))
                    endIdx = i;
                else if (f == QLatin1String("text"))
                    textIdx = i;
            }
            continue;
        }
        if (!line.startsWith(QLatin1String("Dialogue:"), Qt::CaseInsensitive))
            continue;
        if (startIdx < 0 || endIdx < 0 || textIdx < 0)
            continue;
        const QString body = line.mid(9);
        // Split into at most textIdx+1 fields so commas in the text survive.
        QStringList fields;
        int pos = 0;
        for (int i = 0; i < textIdx; ++i) {
            const int comma = body.indexOf(QLatin1Char(','), pos);
            if (comma < 0)
                break;
            fields.append(body.mid(pos, comma - pos));
            pos = comma + 1;
        }
        fields.append(body.mid(pos));
        if (fields.size() <= textIdx || fields.size() <= qMax(startIdx, endIdx))
            continue;
        SubtitleCue cue;
        cue.startUs = parseAssTime(fields[startIdx]);
        cue.endUs = parseAssTime(fields[endIdx]);
        cue.text = stripAssTags(decodeEntities(fields[textIdx]), &cue.alignment,
                                &cue.runs);
        if (!cue.text.trimmed().isEmpty()) {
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
                                          const QString &codepage)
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
        // MarginR, MarginV, Effect, Text.
        int commas = 0;
        int pos = 0;
        for (; pos < text.size() && commas < 8; ++pos) {
            if (text.at(pos) == QLatin1Char(','))
                ++commas;
        }
        if (commas >= 8)
            text = text.mid(pos);
        cue.text = stripAssTags(decodeEntities(text), &cue.alignment, &cue.runs);
    } else {
        cue.text = normalizeText(text);
    }
    return cue;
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
