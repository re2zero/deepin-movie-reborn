// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "subtitle.h"

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStringDecoder>
#include <QStringConverter>
#include <algorithm>

namespace dmr {
namespace media {

namespace {

qint64 parseSrtTime(const QString &s)
{
    // hh:mm:ss,mmm
    const QStringList parts = s.trimmed().split(QRegularExpression(QStringLiteral("[:,\\.]")));
    if (parts.size() < 4)
        return 0;
    const qint64 h = parts[0].toLongLong();
    const qint64 m = parts[1].toLongLong();
    const qint64 sec = parts[2].toLongLong();
    const qint64 ms = parts[3].left(3).toLongLong();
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
    const qint64 cs = parts.size() > 3 ? parts[3].left(2).toLongLong() : 0;
    return ((h * 60 + m) * 60 + sec) * 1000000 + cs * 10000;
}

QString stripAssTags(const QString &text, int *alignment)
{
    QString result;
    int i = 0;
    while (i < text.size()) {
        if (text.at(i) == QLatin1Char('{')) {
            const int end = text.indexOf(QLatin1Char('}'), i);
            if (end < 0)
                break;
            const QString tag = text.mid(i + 1, end - i - 1);
            const int an = tag.indexOf(QLatin1String("\\an"));
            if (an >= 0 && an + 3 < tag.size()) {
                bool ok = false;
                const int v = tag.mid(an + 3, 1).toInt(&ok);
                if (ok && v >= 1 && v <= 9 && alignment)
                    *alignment = v;
            }
            i = end + 1;
            continue;
        }
        if (text.at(i) == QLatin1Char('\\') && i + 1 < text.size()) {
            const QChar n = text.at(i + 1);
            if (n == QLatin1Char('N') || n == QLatin1Char('n')) {
                result.append(QLatin1Char('\n'));
                i += 2;
                continue;
            }
        }
        result.append(text.at(i));
        ++i;
    }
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
        QStringDecoder decoder(encoding.toUtf8().constData());
        QString text = decoder.decode(raw);
        if (!decoder.hasError())
            return text;
    }

    QStringDecoder utf8(QStringLiteral("UTF-8").toUtf8().constData());
    QString text = utf8.decode(raw);
    if (!utf8.hasError())
        return text;

    QStringDecoder gb(QStringLiteral("GB18030").toUtf8().constData());
    text = gb.decode(raw);
    if (!gb.hasError())
        return text;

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
        cue.text = stripHtmlTags(textLines.join(QLatin1Char('\n')));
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
        cue.text = stripAssTags(fields[textIdx], &cue.alignment);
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
        cue.text = stripAssTags(text, &cue.alignment);
    } else {
        text.replace(QLatin1String("\\N"), QLatin1String("\n"));
        text.replace(QLatin1String("\\n"), QLatin1String("\n"));
        cue.text = stripHtmlTags(text);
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
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray raw = file.readAll();
    file.close();
    const QString text = decodeBytes(raw, codepage);
    const QString suffix = QFileInfo(path).suffix().toLower();
    bool ok = false;
    if (suffix == QLatin1String("ass") || suffix == QLatin1String("ssa"))
        ok = parseAss(text, cues);
    else
        ok = parseSrt(text, cues);
    if (!ok && suffix != QLatin1String("ass") && suffix != QLatin1String("ssa"))
        ok = parseAss(text, cues);
    if (format)
        *format = (suffix == QLatin1String("ass") || suffix == QLatin1String("ssa"))
                ? QStringLiteral("ass") : QStringLiteral("srt");
    return ok;
}

} // namespace media
} // namespace dmr
