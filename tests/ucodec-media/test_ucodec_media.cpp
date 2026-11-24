// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audiodecoder.h"
#include "audiomixer.h"
#include "audiodemuxer.h"
#include "dvbsubdecoder.h"
#include "mediasource.h"
#include "pgsdecoder.h"
#include "rawvideodemuxer.h"
#include "subtitle.h"
#include "suptrack.h"
#include "tsdemuxer.h"
#include "videoframe.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <cmath>
#include <cstring>
#include <memory>

using namespace dmr::media;

namespace {

void appendLe16(QByteArray &out, quint16 v)
{
    out.append(char(v & 0xff));
    out.append(char((v >> 8) & 0xff));
}

void appendLe32(QByteArray &out, quint32 v)
{
    out.append(char(v & 0xff));
    out.append(char((v >> 8) & 0xff));
    out.append(char((v >> 16) & 0xff));
    out.append(char((v >> 24) & 0xff));
}

void appendBe16(QByteArray &out, int v)
{
    out.append(char((v >> 8) & 0xff));
    out.append(char(v & 0xff));
}

QByteArray pgsSegment(int type, const QByteArray &payload)
{
    QByteArray out;
    out.append(char(type));
    appendBe16(out, payload.size());
    out.append(payload);
    return out;
}

QByteArray pgsSupSegment(int type, const QByteArray &payload, quint32 pts90k = 0)
{
    QByteArray out("PG", 2);
    out.append(char((pts90k >> 24) & 0xff));
    out.append(char((pts90k >> 16) & 0xff));
    out.append(char((pts90k >> 8) & 0xff));
    out.append(char(pts90k & 0xff));
    out.append(4, '\0'); // DTS
    out.append(pgsSegment(type, payload));
    return out;
}

QByteArray pgsSupFromSegment(const QByteArray &segment, quint32 pts90k)
{
    if (segment.size() < 3)
        return QByteArray();
    const int length = (quint8(segment.at(1)) << 8) | quint8(segment.at(2));
    return pgsSupSegment(quint8(segment.at(0)), segment.mid(3, length), pts90k);
}

struct TestPgsObject {
    int id = 1;
    int x = 0;
    int y = 0;
    bool cropped = false;
    int cropX = 0;
    int cropY = 0;
    int cropW = 0;
    int cropH = 0;
    int flags = 0;
};

QByteArray pgsPcs(int width, int height, int paletteId, int state,
                  const QVector<TestPgsObject> &objects)
{
    QByteArray payload;
    appendBe16(payload, width);
    appendBe16(payload, height);
    payload.append(char(0x10)); // frame rate
    appendBe16(payload, 0);     // composition number
    payload.append(char(state));
    payload.append(char(0));    // palette update flag
    payload.append(char(paletteId));
    payload.append(char(objects.size()));
    for (const TestPgsObject &object : objects) {
        appendBe16(payload, object.id);
        payload.append(char(0)); // window id
        payload.append(char(object.flags | (object.cropped ? 0x80 : 0)));
        appendBe16(payload, object.x);
        appendBe16(payload, object.y);
        if (object.cropped) {
            appendBe16(payload, object.cropX);
            appendBe16(payload, object.cropY);
            appendBe16(payload, object.cropW);
            appendBe16(payload, object.cropH);
        }
    }
    return pgsSegment(0x16, payload);
}

QByteArray pgsPalette(int id, const QVector<QVector<int>> &entries)
{
    QByteArray payload;
    payload.append(char(id));
    payload.append(char(0)); // version
    for (const QVector<int> &entry : entries) {
        for (int value : entry)
            payload.append(char(value));
    }
    return pgsSegment(0x14, payload);
}

QByteArray pgsObject(int id, int width, int height, const QByteArray &rle)
{
    QByteArray body;
    appendBe16(body, width);
    appendBe16(body, height);
    body.append(rle);
    QByteArray payload;
    appendBe16(payload, id);
    payload.append(char(0));    // version
    payload.append(char(0xc0)); // first and last fragment
    payload.append(char((body.size() >> 16) & 0xff));
    payload.append(char((body.size() >> 8) & 0xff));
    payload.append(char(body.size() & 0xff));
    payload.append(body);
    return pgsSegment(0x15, payload);
}

QByteArray pgsEnd()
{
    return pgsSegment(0x80, QByteArray());
}

QByteArray dvbSegment(int type, const QByteArray &payload)
{
    QByteArray out;
    out.append(char(0x0f));
    out.append(char(type));
    appendBe16(out, 1); // page id
    appendBe16(out, payload.size());
    out.append(payload);
    return out;
}

struct TestDvbObject {
    int id = 0;
    int type = 0;
    int x = 0;
    int y = 0;
};

QByteArray dvbPage(int timeout, int version, int state,
                   const QVector<QPair<int, QPoint>> &regions)
{
    QByteArray payload;
    payload.append(char(timeout));
    payload.append(char(((version & 0xf) << 4) | ((state & 3) << 2) | 3));
    for (const QPair<int, QPoint> &region : regions) {
        payload.append(char(region.first));
        payload.append(char(0xff)); // reserved
        appendBe16(payload, region.second.x());
        appendBe16(payload, region.second.y());
    }
    return dvbSegment(0x10, payload);
}

QByteArray dvbRegion(int id, int width, int height, int depth, int clutId,
                     bool fill, int background,
                     const QVector<TestDvbObject> &objects)
{
    QByteArray payload;
    payload.append(char(id));
    payload.append(char((fill ? 0x08 : 0) | 0x07)); // version 0
    appendBe16(payload, width);
    appendBe16(payload, height);
    const int depthCode = depth == 2 ? 1 : (depth == 4 ? 2 : 3);
    payload.append(char((depthCode << 5) | (depthCode << 2) | 0x03));
    payload.append(char(clutId));
    payload.append(char(depth == 8 ? background : 0));
    payload.append(char(depth == 4 ? ((background & 0xf) << 4)
                                   : (depth == 2 ? ((background & 3) << 2) : 0x03)));
    for (const TestDvbObject &object : objects) {
        appendBe16(payload, object.id);
        payload.append(char(((object.type & 3) << 6) |
                            ((object.x >> 8) & 0x0f)));
        payload.append(char(object.x & 0xff));
        payload.append(char((object.y >> 8) & 0x0f));
        payload.append(char(object.y & 0xff));
        if (object.type == 1 || object.type == 2) {
            payload.append(char(1)); // foreground pixel code
            payload.append(char(0)); // background pixel code
        }
    }
    return dvbSegment(0x11, payload);
}

QByteArray dvbClut(int id, int depth, const QVector<QVector<int>> &entries)
{
    QByteArray payload;
    payload.append(char(id));
    payload.append(char(0)); // version 0
    const int depthFlag = depth == 2 ? 0x80 : (depth == 4 ? 0x40 : 0x20);
    for (const QVector<int> &entry : entries) {
        payload.append(char(entry.at(0)));
        payload.append(char(depthFlag | 1)); // full range
        payload.append(char(entry.at(1)));
        payload.append(char(entry.at(2)));
        payload.append(char(entry.at(3)));
        payload.append(char(entry.at(4)));
    }
    return dvbSegment(0x12, payload);
}

QByteArray dvbObject(int id, const QByteArray &top,
                     const QByteArray &bottom = QByteArray())
{
    QByteArray payload;
    appendBe16(payload, id);
    payload.append(char(0x01)); // version 0, coding method 0
    appendBe16(payload, top.size());
    appendBe16(payload, bottom.size());
    payload.append(top);
    payload.append(bottom);
    return dvbSegment(0x13, payload);
}

QByteArray dvbDisplayDefinition(int width, int height)
{
    QByteArray payload;
    payload.append(char(0));
    appendBe16(payload, width - 1);
    appendBe16(payload, height - 1);
    return dvbSegment(0x14, payload);
}

QByteArray dvbDisplayWindow(int displayWidth, int displayHeight,
                            int x, int right, int y, int bottom)
{
    QByteArray payload;
    payload.append(char(0x08)); // display window flag
    appendBe16(payload, displayWidth - 1);
    appendBe16(payload, displayHeight - 1);
    appendBe16(payload, x);
    appendBe16(payload, right);
    appendBe16(payload, y);
    appendBe16(payload, bottom);
    return dvbSegment(0x14, payload);
}

QByteArray dvbEnd()
{
    return dvbSegment(0x80, QByteArray());
}

quint32 tsCrc32(const QByteArray &data)
{
    quint32 crc = 0xffffffff;
    for (char ch : data) {
        crc ^= quint32(quint8(ch)) << 24;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 0x80000000) ? ((crc << 1) ^ 0x04c11db7) : (crc << 1);
    }
    return crc;
}

QByteArray psiSection(int tableId, const QByteArray &body)
{
    QByteArray section;
    section.append(char(tableId));
    const int length = body.size() + 4;
    section.append(char(0xb0 | ((length >> 8) & 0x0f)));
    section.append(char(length & 0xff));
    section.append(body);
    const quint32 crc = tsCrc32(section);
    section.append(char((crc >> 24) & 0xff));
    section.append(char((crc >> 16) & 0xff));
    section.append(char((crc >> 8) & 0xff));
    section.append(char(crc & 0xff));
    return section;
}

QByteArray tsPat(int pmtPid)
{
    QByteArray body;
    appendBe16(body, 1);     // transport_stream_id
    body.append(char(0xc1)); // version 0, current
    body.append(char(0));
    body.append(char(0));
    appendBe16(body, 1);     // program number
    body.append(char(0xe0 | ((pmtPid >> 8) & 0x1f)));
    body.append(char(pmtPid & 0xff));
    return psiSection(0x00, body);
}

QByteArray tsPmt(int audioPid, int subtitlePid)
{
    QByteArray body;
    appendBe16(body, 1);     // program number
    body.append(char(0xc1)); // version 0, current
    body.append(char(0));
    body.append(char(0));
    appendBe16(body, 0xe000 | audioPid); // PCR PID
    body.append(char(0xf0));
    body.append(char(0x00));
    body.append(char(0x0f)); // ADTS AAC
    appendBe16(body, audioPid);
    body.append(char(0xf0));
    body.append(char(0x00));
    body.append(char(0x06)); // private data: DVB subtitles
    appendBe16(body, subtitlePid);
    body.append(char(0xf0));
    body.append(char(0x0d));
    body.append(char(0x59));
    body.append(char(0x08));
    body.append("eng", 3);
    body.append(char(0x10));
    appendBe16(body, 1);
    appendBe16(body, 1);
    body.append(char(0x0a));
    body.append(char(0x03));
    body.append("eng", 3);
    return psiSection(0x02, body);
}

QVector<QByteArray> tsPackets(int pid, const QByteArray &payload, int *cc)
{
    QVector<QByteArray> packets;
    int offset = 0;
    bool first = true;
    while (offset < payload.size()) {
        QByteArray packet(188, char(0xff));
        packet[0] = char(0x47);
        packet[1] = char((first ? 0x40 : 0x00) | ((pid >> 8) & 0x1f));
        packet[2] = char(pid & 0xff);
        const int remaining = payload.size() - offset;
        if (remaining >= 184) {
            packet[3] = char(0x10 | (*cc & 0x0f));
            memcpy(packet.data() + 4, payload.constData() + offset, 184);
            offset += 184;
        } else {
            const int adaptationLength = 183 - remaining;
            packet[3] = char(0x30 | (*cc & 0x0f));
            packet[4] = char(adaptationLength);
            if (adaptationLength > 0)
                packet[5] = char(0x00);
            memcpy(packet.data() + 5 + adaptationLength,
                   payload.constData() + offset, remaining);
            offset += remaining;
        }
        *cc = (*cc + 1) & 0x0f;
        first = false;
        packets.append(packet);
    }
    return packets;
}

QByteArray tsPsiPacket(int pid, const QByteArray &section, int *cc)
{
    QByteArray payload;
    payload.append(char(0x00)); // pointer field
    payload.append(section);
    return tsPackets(pid, payload, cc).value(0);
}

QByteArray tsPes(int streamId, quint32 pts90k, const QByteArray &payload)
{
    QByteArray pes("\x00\x00\x01", 3);
    pes.append(char(streamId));
    appendBe16(pes, 8 + payload.size());
    pes.append(char(0x80));
    pes.append(char(0x80)); // PTS only
    pes.append(char(0x05));
    pes.append(char(0x21 | ((pts90k >> 29) & 0x0e)));
    pes.append(char((pts90k >> 22) & 0xff));
    pes.append(char(0x01 | ((pts90k >> 14) & 0xfe)));
    pes.append(char((pts90k >> 7) & 0xff));
    pes.append(char(0x01 | ((pts90k << 1) & 0xfe)));
    pes.append(payload);
    return pes;
}

QString writeWav(const QTemporaryDir &dir, int seconds = 2, int rate = 48000,
                 int channels = 2)
{
    const int frames = seconds * rate;
    const int blockAlign = channels * 2;
    QByteArray samples(frames * blockAlign, '\0');

    QByteArray file;
    file.append("RIFF");
    appendLe32(file, quint32(36 + samples.size()));
    file.append("WAVE");
    file.append("fmt ");
    appendLe32(file, 16);
    appendLe16(file, 1); // PCM
    appendLe16(file, quint16(channels));
    appendLe32(file, quint32(rate));
    appendLe32(file, quint32(rate * blockAlign));
    appendLe16(file, quint16(blockAlign));
    appendLe16(file, 16);
    file.append("data");
    appendLe32(file, quint32(samples.size()));
    file.append(samples);

    const QString path = dir.filePath(QStringLiteral("test.wav"));
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly))
        return QString();
    out.write(file);
    out.close();
    return path;
}

QByteArray makeFloatPcm(int frames, int channels, int channel, float value)
{
    QByteArray pcm(frames * channels * int(sizeof(float)), '\0');
    float *samples = reinterpret_cast<float *>(pcm.data());
    for (int i = 0; i < frames; ++i)
        samples[i * channels + channel] = value;
    return pcm;
}

QByteArray withStartCode(const QByteArray &nal)
{
    static const char startCode[4] = {0, 0, 0, 1};
    QByteArray out(startCode, 4);
    out.append(nal);
    return out;
}

QString writeFile(const QTemporaryDir &dir, const QString &name, const QByteArray &data)
{
    const QString path = dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return QString();
    file.write(data);
    file.close();
    return path;
}

int outputFrames(AudioMixer &mixer, const QByteArray &input, int rate, int channels)
{    QByteArray out;
    if (!mixer.process(input, rate, channels, out))
        return -1;
    return out.size() / (2 * int(sizeof(qint16)));
}

qint16 sampleAt(const QByteArray &out, int frame, int channel)
{
    const char *p = out.constData() + (frame * 2 + channel) * int(sizeof(qint16));
    return qFromLittleEndian<qint16>(reinterpret_cast<const uchar *>(p));
}

} // namespace

class TestUcodecMedia : public QObject
{
    Q_OBJECT

private slots:
    void mixerBypassKeepsFrameCount();
    void mixerSpeedChangesFrameCount();
    void mixerFourChannelDownmix();
    void mixerChannelOrder();
    void wavDemuxerReadsAndSeeks();
    void factoryRecognizesWav();
    void factoryRejectsAdtsAac();
    void factoryDetects204ByteTs();
    void elementaryAudioDemuxers();
    void dtsDemuxer();
    void dtsDecoder();
    void rawVideoDemuxers();
    void subtitleFormats();
    void assLayout();
    void subtitleFades();
    void subtitleMoves();
    void subtitleClips();
    void subtitleOverlaps();
    void subtitleDrawings();
    void subtitleStyles();
    void subtitleKaraoke();
    void subtitleTransitions();
    void pgsDecoder();
    void supTrack();
    void dvbSubDecoder();
    void tsDvbPesCompletes();
    void tenBitFramesDownconvert();
};

void TestUcodecMedia::mixerBypassKeepsFrameCount()
{
    AudioMixer mixer;
    mixer.setSpeed(1.0);
    mixer.setVolume(100);
    const QByteArray input = makeFloatPcm(4800, 2, 0, 0.25f);
    QCOMPARE(outputFrames(mixer, input, 48000, 2), 4800);
}

void TestUcodecMedia::mixerSpeedChangesFrameCount()
{
    AudioMixer mixer;
    const QByteArray input = makeFloatPcm(4800, 2, 0, 0.25f);

    mixer.reset();
    mixer.setSpeed(2.0);
    const int fast = outputFrames(mixer, input, 48000, 2);
    QVERIFY(fast > 2300 && fast < 2500);

    mixer.reset();
    mixer.setSpeed(0.5);
    const int slow = outputFrames(mixer, input, 48000, 2);
    QVERIFY(slow > 9300 && slow < 9800);
}

void TestUcodecMedia::mixerFourChannelDownmix()
{
    AudioMixer mixer;
    mixer.setSpeed(1.0);
    const QByteArray input = makeFloatPcm(1, 4, 2, 1.0f); // back-left only
    QByteArray out;
    QVERIFY(mixer.process(input, 48000, 4, out));
    QCOMPARE(out.size(), 4);
    const int left = sampleAt(out, 0, 0);
    const int right = sampleAt(out, 0, 1);
    QVERIFY(qAbs(left - 23170) < 200);
    QCOMPARE(right, 0);
}

void TestUcodecMedia::mixerChannelOrder()
{
    // Native order is AAC's C,FL,FR,BL,BR,LFE. The order array maps WAV
    // channels to native indices, so native FL (index 1) must become left.
    const int order[6] = {1, 2, 0, 5, 3, 4};
    AudioMixer mixer;
    mixer.setSpeed(1.0);
    QByteArray out;
    QVERIFY(mixer.process(makeFloatPcm(1, 6, 1, 1.0f), 48000, 6, out, order));
    QVERIFY(qAbs(sampleAt(out, 0, 0) - 32767) < 200);
    QVERIFY(qAbs(sampleAt(out, 0, 1)) < 200);

    out.clear();
    QVERIFY(mixer.process(makeFloatPcm(1, 6, 0, 1.0f), 48000, 6, out, order));
    QVERIFY(qAbs(sampleAt(out, 0, 0) - 23170) < 200);
    QVERIFY(qAbs(sampleAt(out, 0, 1) - 23170) < 200);
}

void TestUcodecMedia::wavDemuxerReadsAndSeeks()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeWav(dir);
    QVERIFY(!path.isEmpty());

    WavDemuxer demuxer;
    QString error;
    QVERIFY2(demuxer.open(path, &error), qPrintable(error));
    QCOMPARE(demuxer.formatName(), QStringLiteral("WAV"));
    QCOMPARE(demuxer.durationUs(), qint64(2000000));

    const QList<StreamInfo> streams = demuxer.streams();
    QCOMPARE(streams.size(), 1);
    QCOMPARE(streams.first().type, StreamInfo::Audio);
    QCOMPARE(streams.first().audio.sampleRate, 48000);
    QCOMPARE(streams.first().audio.channels, 2);

    const int index = streams.first().index;
    demuxer.selectStreams(-1, index, -1);
    Packet packet;
    QVERIFY(demuxer.readPacket(packet));
    QCOMPARE(packet.stream, index);
    QCOMPARE(packet.pts, qint64(0));
    QCOMPARE(packet.data.size(), 4800 * 2 * 2); // 100 ms stereo S16
    QVERIFY(packet.key);

    int count = 1;
    while (demuxer.readPacket(packet))
        ++count;
    QCOMPARE(count, 20);

    QVERIFY(demuxer.seek(1500000));
    QVERIFY(demuxer.readPacket(packet));
    QCOMPARE(packet.pts, qint64(1500000));
}

void TestUcodecMedia::factoryRecognizesWav()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeWav(dir, 1);
    QVERIFY(!path.isEmpty());
    QCOMPARE(sniffFormatName(path), QStringLiteral("WAV"));

    QString error;
    std::unique_ptr<MediaSource> source(createMediaSource(path, &error));
    QVERIFY2(source != nullptr, qPrintable(error));
    QCOMPARE(source->formatName(), QStringLiteral("WAV"));
    QCOMPARE(source->durationUs(), qint64(1000000));
}

void TestUcodecMedia::factoryRejectsAdtsAac()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("raw.aac"));
    QByteArray data(512, '\0');
    data[0] = char(0xff);
    data[1] = char(0xf1); // ADTS, MPEG-4, layer 0
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(data);
    file.close();
    QVERIFY(sniffFormatName(path) != QStringLiteral("MPEG audio"));
}

void TestUcodecMedia::factoryDetects204ByteTs()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 204-byte TS variant: 0x47 sync followed by a 188-byte packet plus 16
    // bytes of fill. Embed an Annex-B SPS so the raw video probe would
    // otherwise claim the file.
    QByteArray data(204 * 4, '\0');
    for (int i = 0; i < 4; ++i)
        data[i * 204] = char(0x47);
    const QByteArray sps =
            QByteArray::fromHex("6742c00ada109b0110000003001000000303c0f1226a00");
    const QByteArray payload = withStartCode(sps);
    data.replace(4, payload.size(), payload);

    const QString path = writeFile(dir, QStringLiteral("sample.ts"), data);
    QVERIFY(!path.isEmpty());
    QCOMPARE(sniffFormatName(path), QStringLiteral("MPEG-TS"));
}

void TestUcodecMedia::elementaryAudioDemuxers()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Two stereo 48 kHz AAC-LC ADTS frames (1024 samples each).
    QByteArray adtsFrame(107, '\0');
    adtsFrame[0] = char(0xFF);
    adtsFrame[1] = char(0xF1); // MPEG-4, layer 0, no CRC
    adtsFrame[2] = char(0x4C); // AAC-LC, 48 kHz, channel config high bit
    adtsFrame[3] = char(0x80); // channel config 2 low bits
    adtsFrame[4] = char(0x0D); // frame length 107
    adtsFrame[5] = char(0x60);
    adtsFrame[6] = char(0x00);
    const QString aacPath = dir.filePath(QStringLiteral("raw.aac"));
    QFile aacFile(aacPath);
    QVERIFY(aacFile.open(QIODevice::WriteOnly));
    aacFile.write(adtsFrame);
    aacFile.write(adtsFrame);
    aacFile.close();
    QCOMPARE(sniffFormatName(aacPath), QStringLiteral("AAC (ADTS)"));

    QString error;
    std::unique_ptr<MediaSource> aac(createMediaSource(aacPath, &error));
    QVERIFY2(aac != nullptr, qPrintable(error));
    QCOMPARE(aac->formatName(), QStringLiteral("AAC (ADTS)"));
    QCOMPARE(aac->durationUs(), qint64(42666));
    const QList<StreamInfo> aacStreams = aac->streams();
    QCOMPARE(aacStreams.size(), 1);
    QCOMPARE(aacStreams.first().audio.codec, Codec::AAC);
    QCOMPARE(aacStreams.first().audio.sampleRate, 48000);
    QCOMPARE(aacStreams.first().audio.channels, 2);
    aac->selectStreams(-1, aacStreams.first().index, -1);
    Packet packet;
    QVERIFY(aac->readPacket(packet));
    QCOMPARE(packet.data.size(), 107);
    QCOMPARE(packet.pts, qint64(0));
    QCOMPARE(packet.duration, qint64(21333));
    QVERIFY(aac->readPacket(packet));
    QCOMPARE(packet.pts, qint64(21333));
    QVERIFY(aac->seek(21333));
    QVERIFY(aac->readPacket(packet));
    QCOMPARE(packet.pts, qint64(21333));

    // Two 48 kHz AC-3 syncframes (1536 samples each).
    QByteArray ac3Frame(128, '\0');
    ac3Frame[0] = char(0x0B);
    ac3Frame[1] = char(0x77);
    ac3Frame[4] = char(0x00); // fscod 48 kHz, frmsizecod 0
    ac3Frame[5] = char(0x40); // bsid 8
    ac3Frame[6] = char(0x40); // acmod 2 (stereo), no LFE
    const QString ac3Path = dir.filePath(QStringLiteral("raw.ac3"));
    QFile ac3File(ac3Path);
    QVERIFY(ac3File.open(QIODevice::WriteOnly));
    ac3File.write(ac3Frame);
    ac3File.write(ac3Frame);
    ac3File.close();
    QCOMPARE(sniffFormatName(ac3Path), QStringLiteral("AC-3"));

    std::unique_ptr<MediaSource> ac3(createMediaSource(ac3Path, &error));
    QVERIFY2(ac3 != nullptr, qPrintable(error));
    QCOMPARE(ac3->formatName(), QStringLiteral("AC-3"));
    QCOMPARE(ac3->durationUs(), qint64(64000));
    const QList<StreamInfo> ac3Streams = ac3->streams();
    QCOMPARE(ac3Streams.size(), 1);
    QCOMPARE(ac3Streams.first().audio.codec, Codec::AC3);
    QCOMPARE(ac3Streams.first().audio.sampleRate, 48000);
    QCOMPARE(ac3Streams.first().audio.channels, 2);
    ac3->selectStreams(-1, ac3Streams.first().index, -1);
    QVERIFY(ac3->readPacket(packet));
    QCOMPARE(packet.data.size(), 128);
    QCOMPARE(packet.duration, qint64(32000));
    QVERIFY(ac3->seek(32000));
    QVERIFY(ac3->readPacket(packet));
    QCOMPARE(packet.pts, qint64(32000));
}

void TestUcodecMedia::dtsDemuxer()
{
    const QString path = QFINDTESTDATA("data/dts-core-5.1.dts");
    QVERIFY(!path.isEmpty());
    QCOMPARE(sniffFormatName(path), QStringLiteral("DTS"));

    QString error;
    std::unique_ptr<MediaSource> source(createMediaSource(path, &error));
    QVERIFY2(source != nullptr, qPrintable(error));
    QCOMPARE(source->formatName(), QStringLiteral("DTS"));
    QCOMPARE(source->durationUs(), qint64(53333));

    const QList<StreamInfo> streams = source->streams();
    QCOMPARE(streams.size(), 1);
    QCOMPARE(streams.first().audio.codec, Codec::DTS);
    QCOMPARE(streams.first().audio.sampleRate, 48000);
    QCOMPARE(streams.first().audio.channels, 6);
    QVERIFY(streams.first().audio.bitrate >= 1500000);

    source->selectStreams(-1, streams.first().index, -1);
    Packet packet;
    QVERIFY(source->readPacket(packet));
    QCOMPARE(packet.stream, streams.first().index);
    QCOMPARE(packet.data.size(), 2048);
    QCOMPARE(packet.pts, qint64(0));
    QCOMPARE(packet.duration, qint64(10666));

    QVERIFY(source->seek(21333));
    QVERIFY(source->readPacket(packet));
    QCOMPARE(packet.pts, qint64(21333));
    QCOMPARE(packet.data.size(), 2048);

    int count = 1;
    qint64 lastPts = packet.pts;
    while (source->readPacket(packet)) {
        lastPts = packet.pts;
        ++count;
    }
    QCOMPARE(count, 3); // frames 2, 3 and 4 remain after the seek
    QCOMPARE(lastPts, qint64(42666));
}

void TestUcodecMedia::dtsDecoder()
{
    QVERIFY(AudioDecoder::isSupported(Codec::DTS));

    const QString path = QFINDTESTDATA("data/dts-core-5.1.dts");
    QVERIFY(!path.isEmpty());
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray dts = file.readAll();
    QCOMPARE(dts.size(), 10240); // five 2048-byte core frames

    AudioInfo info;
    info.codec = Codec::DTS;
    info.sampleRate = 48000;
    info.channels = 6;

    std::unique_ptr<AudioDecoder> decoder(AudioDecoder::create(Codec::DTS));
    QVERIFY(decoder);
    QString error;
    if (!decoder->open(info, &error))
        QSKIP(qPrintable(QStringLiteral("libdca unavailable: %1").arg(error)));

    QByteArray pcm;
    int rate = 0;
    int channels = 0;
    QVERIFY(decoder->decode(dts, pcm, &rate, &channels));
    QCOMPARE(rate, 48000);
    QCOMPARE(channels, 2);
    QCOMPARE(pcm.size(), 5 * 512 * 2 * int(sizeof(float)));

    const float *samples = reinterpret_cast<const float *>(pcm.constData());
    const int total = pcm.size() / int(sizeof(float));
    float peak = 0.0f;
    for (int i = 0; i < total; ++i) {
        QVERIFY(std::isfinite(samples[i]));
        peak = qMax(peak, std::fabs(samples[i]));
    }
    QVERIFY(peak > 0.01f);
    QVERIFY(peak <= 1.0001f);

    // The same frames split across packets must decode identically; the
    // decoder keeps the partial frame in its pending buffer.
    std::unique_ptr<AudioDecoder> split(AudioDecoder::create(Codec::DTS));
    QVERIFY(split);
    QVERIFY(split->open(info, &error));
    QByteArray splitPcm;
    for (int offset = 0; offset < dts.size(); offset += 1000) {
        QVERIFY(split->decode(dts.mid(offset, 1000), splitPcm, &rate, &channels));
    }
    QCOMPARE(splitPcm, pcm);

    // Leading garbage (e.g. a PES header remainder after a seek) is skipped.
    std::unique_ptr<AudioDecoder> resync(AudioDecoder::create(Codec::DTS));
    QVERIFY(resync);
    QVERIFY(resync->open(info, &error));
    QByteArray resyncPcm;
    QVERIFY(resync->decode(QByteArray("\x00\x11\x22\x33\x44\x55\x66", 7) + dts,
                           resyncPcm, &rate, &channels));
    QCOMPARE(resyncPcm, pcm);

    // Flushing drops buffered bytes and inter-frame decoder state.
    decoder->flush(pcm, &rate, &channels);
    QCOMPARE(rate, 48000);
    QCOMPARE(channels, 2);
}

void TestUcodecMedia::rawVideoDemuxers()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 64x64 30 fps parameter sets taken from x264/x265 streams, plus fake
    // slices: the demuxer only reads NAL headers, not slice payloads.
    const QByteArray h264Sps =
            QByteArray::fromHex("6742c00ada109b0110000003001000000303c0f1226a00");
    const QByteArray h264Pps = QByteArray::fromHex("68ce0fc8");
    const QByteArray h264Idr = QByteArray::fromHex("658884");
    const QByteArray h264Slice = QByteArray::fromHex("419a20");

    QByteArray h264;
    for (const QByteArray &nal : {h264Sps, h264Pps, h264Idr, h264Slice,
                                  h264Idr, h264Slice})
        h264 += withStartCode(nal);
    const QString h264Path = writeFile(dir, QStringLiteral("clip.264"), h264);
    QVERIFY(!h264Path.isEmpty());

    QCOMPARE(detectRawVideoCodec(h264.left(64)), Codec::H264);
    QCOMPARE(sniffFormatName(h264Path), QStringLiteral("raw H.264"));

    QString error;
    std::unique_ptr<MediaSource> source(createMediaSource(h264Path, &error));
    QVERIFY2(source != nullptr, qPrintable(error));
    QCOMPARE(source->formatName(), QStringLiteral("raw H.264"));
    QVERIFY(source->isRaw());
    QCOMPARE(source->durationUs(), qint64(133333));
    const QList<StreamInfo> streams = source->streams();
    QCOMPARE(streams.size(), 1);
    QCOMPARE(streams.first().type, StreamInfo::Video);
    QCOMPARE(streams.first().video.codec, Codec::H264);
    QCOMPARE(streams.first().video.width, 64);
    QCOMPARE(streams.first().video.height, 64);
    QCOMPARE(streams.first().video.fps, 30.0);

    source->selectStreams(streams.first().index, -1, -1);
    Packet packet;
    QVERIFY(source->readPacket(packet));
    QVERIFY(packet.key);
    QCOMPARE(packet.pts, qint64(0));
    QCOMPARE(packet.duration, qint64(33333));
    QVERIFY(packet.data.contains(h264Sps));
    QVERIFY(packet.data.contains(h264Pps));
    QVERIFY(packet.data.contains(h264Idr));

    QVERIFY(source->readPacket(packet));
    QVERIFY(!packet.key);
    QCOMPARE(packet.pts, qint64(33333));

    // 0.09 s falls between the keyframes at 0.0667 s and 0.1 s.
    QVERIFY(source->seek(90000));
    QVERIFY(source->readPacket(packet));
    QVERIFY(packet.key);
    QCOMPARE(packet.pts, qint64(66667));
    QVERIFY(packet.data.contains(h264Sps));
    QVERIFY(packet.data.contains(h264Pps));

    const QByteArray hevcVps =
            QByteArray::fromHex("40010c01ffff01600000030090000003000003001eba024000");
    const QByteArray hevcSps =
            QByteArray::fromHex("42010101600000030090000003000003001ea020810596e92930bc05"
                                "a020000003002000000303c100");
    const QByteArray hevcPps = QByteArray::fromHex("4401c073c089");
    const QByteArray hevcIdr = QByteArray::fromHex("260180");
    const QByteArray hevcSlice = QByteArray::fromHex("02019a");

    QByteArray hevc;
    for (const QByteArray &nal : {hevcVps, hevcSps, hevcPps, hevcIdr, hevcSlice,
                                  hevcIdr, hevcSlice})
        hevc += withStartCode(nal);
    const QString hevcPath = writeFile(dir, QStringLiteral("clip.265"), hevc);
    QVERIFY(!hevcPath.isEmpty());

    QCOMPARE(detectRawVideoCodec(hevc.left(96)), Codec::HEVC);
    QCOMPARE(sniffFormatName(hevcPath), QStringLiteral("raw HEVC"));

    std::unique_ptr<MediaSource> hevcSource(createMediaSource(hevcPath, &error));
    QVERIFY2(hevcSource != nullptr, qPrintable(error));
    QCOMPARE(hevcSource->formatName(), QStringLiteral("raw HEVC"));
    QCOMPARE(hevcSource->durationUs(), qint64(133333));
    const QList<StreamInfo> hevcStreams = hevcSource->streams();
    QCOMPARE(hevcStreams.first().video.codec, Codec::HEVC);
    QCOMPARE(hevcStreams.first().video.width, 64);
    QCOMPARE(hevcStreams.first().video.height, 64);
    QCOMPARE(hevcStreams.first().video.fps, 30.0);

    hevcSource->selectStreams(hevcStreams.first().index, -1, -1);
    QVERIFY(hevcSource->readPacket(packet));
    QVERIFY(packet.key);
    QCOMPARE(packet.pts, qint64(0));
    QVERIFY(packet.data.contains(hevcVps));
    QVERIFY(packet.data.contains(hevcSps));
    QVERIFY(packet.data.contains(hevcPps));
    QVERIFY(hevcSource->seek(90000));
    QVERIFY(hevcSource->readPacket(packet));
    QVERIFY(packet.key);
    QCOMPARE(packet.pts, qint64(66667));

    // Content signatures must win over a misleading extension.
    const QString mislabeled =
            writeFile(dir, QStringLiteral("actually-hevc.h264"), hevc);
    std::unique_ptr<MediaSource> mislabeledSource(
            createMediaSource(mislabeled, &error));
    QVERIFY2(mislabeledSource != nullptr, qPrintable(error));
    QCOMPARE(mislabeledSource->formatName(), QStringLiteral("raw HEVC"));
}

void TestUcodecMedia::subtitleFormats()
{
    QVector<SubtitleCue> cues;

    QVERIFY(SubtitleParser::parseWebVtt(QStringLiteral(
            "WEBVTT\n\n"
            "NOTE generated\n\n"
            "00:01.000 --> 00:03.000 align:start\n"
            "<v Roger>Hello &amp; welcome<v>\n\n"
            "00:00:04.000 --> 00:00:05.000\n"
            "Second\n"), &cues));
    QCOMPARE(cues.size(), 2);
    QCOMPARE(cues[0].startUs, qint64(1000000));
    QCOMPARE(cues[0].endUs, qint64(3000000));
    QCOMPARE(cues[0].text, QStringLiteral("Hello & welcome"));
    QCOMPARE(cues[1].startUs, qint64(4000000));
    QCOMPARE(cues[1].text, QStringLiteral("Second"));

    cues.clear();
    QVERIFY(SubtitleParser::parseMicroDvd(QStringLiteral(
            "{1}{1}25.000\n"
            "{25}{50}Hello|World\n"), &cues));
    QCOMPARE(cues.size(), 1);
    QCOMPARE(cues[0].startUs, qint64(1000000));
    QCOMPARE(cues[0].endUs, qint64(2000000));
    QCOMPARE(cues[0].text, QStringLiteral("Hello\nWorld"));

    cues.clear();
    QVERIFY(SubtitleParser::parseSami(QStringLiteral(
            "<SAMI><BODY>\n"
            "<SYNC Start=1000><P Class=ENCC>Hello &amp; hi\n"
            "<SYNC Start=3000><P Class=ENCC>&nbsp;\n"
            "<SYNC Start=4000><P Class=ENCC>Bye\n"
            "</BODY></SAMI>\n"), &cues));
    QCOMPARE(cues.size(), 2);
    QCOMPARE(cues[0].startUs, qint64(1000000));
    QCOMPARE(cues[0].endUs, qint64(3000000));
    QCOMPARE(cues[0].text, QStringLiteral("Hello & hi"));
    QCOMPARE(cues[1].startUs, qint64(4000000));
    QCOMPARE(cues[1].endUs, qint64(7000000));
    QCOMPARE(cues[1].text, QStringLiteral("Bye"));

    cues.clear();
    QVERIFY(SubtitleParser::parseSubViewer(QStringLiteral(
            "[INFORMATION]\n"
            "[SUBTITLE]\n"
            "00:00:01.00,00:00:03.50\n"
            "Hello[br]World\n"), &cues));
    QCOMPARE(cues.size(), 1);
    QCOMPARE(cues[0].startUs, qint64(1000000));
    QCOMPARE(cues[0].endUs, qint64(3500000));
    QCOMPARE(cues[0].text, QStringLiteral("Hello\nWorld"));

    cues.clear();
    QVERIFY(SubtitleParser::parseAss(QStringLiteral(
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,{\\an8}Title\n"
            "Dialogue: 0,0:00:04.00,0:00:06.00,Default,,0,0,0,,"
            "{\\p1}m 0 0 l 100 0 100 100 0 100{\\p0}{\\a6}Bottom\n"
            "Dialogue: 0,0:00:07.00,0:00:09.00,Default,,0,0,0,,"
            "{\\i1}Italic{\\i0} {\\b1}Bold{\\b0} {\\c&H0000FF&}Red\n"), &cues));
    QCOMPARE(cues.size(), 3);
    QCOMPARE(cues[0].alignment, 8);
    QCOMPARE(cues[0].text, QStringLiteral("Title"));
    QCOMPARE(cues[1].alignment, 6);
    QCOMPARE(cues[1].text, QStringLiteral("Bottom"));
    QCOMPARE(cues[2].text, QStringLiteral("Italic Bold Red"));
    bool italic = false, bold = false, red = false;
    for (const SubtitleStyleRun &run : cues[2].runs) {
        const QString part = cues[2].text.mid(run.start, run.length);
        if (run.italic && part.contains(QLatin1String("Italic")))
            italic = true;
        if (run.bold && part.contains(QLatin1String("Bold")))
            bold = true;
        if (run.hasColor && run.color == 0xFF0000 &&
            part.contains(QLatin1String("Red")))
            red = true;
    }
    QVERIFY(italic);
    QVERIFY(bold);
    QVERIFY(red);

    QCOMPARE(defaultColorSpace(640, 360), ColorSpace::BT601);
    QCOMPARE(defaultColorSpace(720, 576), ColorSpace::BT601);
    QCOMPARE(defaultColorSpace(1920, 1080), ColorSpace::BT709);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("movie.vtt"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("WEBVTT\n\n00:00:02.000 --> 00:00:04.000\nSubtitle\n");
    file.close();
    cues.clear();
    QString format;
    QVERIFY(SubtitleParser::loadFile(path, &cues, &format));
    QCOMPARE(format, QStringLiteral("vtt"));
    QCOMPARE(cues.size(), 1);
    QCOMPARE(cues.first().startUs, qint64(2000000));
}

void TestUcodecMedia::assLayout()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
            "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
            "Alignment, MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Arial,48,&H000000FF,&H000000FF,&H00000000,"
            "&H00000000,-1,0,0,0,100,100,0,0,1,2,0,8,10,20,30,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,Styled\n"
            "Dialogue: 0,0:00:04.00,0:00:06.00,Default,,100,200,40,,"
            "{\\pos(640,360)\\fs72}Sign\n"
            "Dialogue: 0,0:00:07.00,0:00:09.00,Missing,,0,0,0,,{\\an2}Fallback\n"
            "Dialogue: 0,0:00:10.00,0:00:12.00,Default,,0,0,0,,"
            "{\\b0}plain{\\r}bold\n"
            "Dialogue: 0,0:00:13.00,0:00:15.00,Default,,0,0,0,,"
            "{\\fs+12}Bigger\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 5);

    // Style defaults: alignment, colour, bold, size and margins.
    QCOMPARE(cues[0].text, QStringLiteral("Styled"));
    QCOMPARE(cues[0].alignment, 8);
    QCOMPARE(cues[0].layout.playResX, 1280);
    QCOMPARE(cues[0].layout.playResY, 720);
    QCOMPARE(cues[0].layout.fontSize, 48);
    QCOMPARE(cues[0].layout.fontFamily, QStringLiteral("Arial"));
    QCOMPARE(cues[0].layout.borderWidth, 2.0);
    QCOMPARE(cues[0].layout.shadowX, 0.0);
    QCOMPARE(cues[0].layout.alpha, 255);
    QCOMPARE(cues[0].layout.marginL, 10);
    QCOMPARE(cues[0].layout.marginR, 20);
    QCOMPARE(cues[0].layout.marginV, 30);
    QVERIFY(!cues[0].layout.hasPosition);
    QVERIFY(!cues[0].runs.isEmpty());
    QVERIFY(cues[0].runs.first().bold);
    QVERIFY(cues[0].runs.first().hasColor);
    QCOMPARE(cues[0].runs.first().color, quint32(0xFF0000));
    QCOMPARE(cues[0].runs.first().fontSize, 48);
    QCOMPARE(cues[0].runs.first().fontFamily, QStringLiteral("Arial"));
    QCOMPARE(cues[0].runs.first().borderWidth, 2.0);

    // Dialogue margins override the style; \pos and \fs are per cue/run.
    QCOMPARE(cues[1].text, QStringLiteral("Sign"));
    QVERIFY(cues[1].layout.hasPosition);
    QCOMPARE(cues[1].layout.posX, 640.0);
    QCOMPARE(cues[1].layout.posY, 360.0);
    QCOMPARE(cues[1].layout.marginL, 100);
    QCOMPARE(cues[1].layout.marginR, 200);
    QCOMPARE(cues[1].layout.marginV, 40);
    QCOMPARE(cues[1].runs.first().fontSize, 72);

    // Unknown styles fall back to the neutral defaults.
    QCOMPARE(cues[2].text, QStringLiteral("Fallback"));
    QCOMPARE(cues[2].alignment, 2);
    QCOMPARE(cues[2].layout.fontSize, 0);
    QCOMPARE(cues[2].layout.marginV, 0);
    QVERIFY(!cues[2].runs.first().hasColor);

    // \r restores the style (bold) instead of clearing everything.
    bool plainBold = true, resetBold = false;
    for (const SubtitleStyleRun &run : cues[3].runs) {
        const QString part = cues[3].text.mid(run.start, run.length);
        if (part.contains(QLatin1String("plain")))
            plainBold = run.bold;
        if (part.contains(QLatin1String("bold")))
            resetBold = run.bold;
    }
    QVERIFY(!plainBold);
    QVERIFY(resetBold);

    // Relative \fs is based on the style size.
    QCOMPARE(cues[4].runs.first().fontSize, 60);

    // Embedded ASS packets use CodecPrivate for PlayRes and styles.
    const QByteArray header = ass.toUtf8();
    const SubtitleCue packet = SubtitleParser::makePacketCue(
            QByteArrayLiteral("0,0,Default,,0,0,0,,{\\pos(960,540)}Packet"),
            QStringLiteral("ass"), 1000000, 2000000, QStringLiteral("auto"),
            header);
    QCOMPARE(packet.startUs, qint64(1000000));
    QCOMPARE(packet.endUs, qint64(3000000));
    QCOMPARE(packet.text, QStringLiteral("Packet"));
    QVERIFY(packet.layout.hasPosition);
    QCOMPARE(packet.layout.posX, 960.0);
    QCOMPARE(packet.layout.posY, 540.0);
    QCOMPARE(packet.layout.playResX, 1280);
    QCOMPARE(packet.layout.fontSize, 48);
}

void TestUcodecMedia::subtitleFades()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,"
            "{\\fad(1000,500)}Fade\n"
            "Dialogue: 0,0:00:10.00,0:00:20.00,Default,,0,0,0,,"
            "{\\fade(255,0,255,0,500,2000,2500)}Custom\n"
            "Dialogue: 0,0:00:20.00,0:00:30.00,Default,,0,0,0,,"
            "{\\FAD(100,100)}Upper\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 3);

    // \fad: fade in over the first second, out over the last 500 ms.
    QCOMPARE(cues[0].layout.fade.inMs, 1000);
    QCOMPARE(cues[0].layout.fade.outMs, 500);
    QVERIFY(!cues[0].layout.fade.custom);
    QCOMPARE(cues[0].opacityAt(0), 0);
    QCOMPARE(cues[0].opacityAt(500000), 127);
    QCOMPARE(cues[0].opacityAt(3000000), 255);
    QCOMPARE(cues[0].opacityAt(9750000), 127);
    QCOMPARE(cues[0].opacityAt(10000000), 0);

    // \fade: ASS alpha ramps are inverted to painter opacity.
    QVERIFY(cues[1].layout.fade.custom);
    QCOMPARE(cues[1].layout.fade.t4, 2500);
    QCOMPARE(cues[1].opacityAt(10000000), 0);
    QCOMPARE(cues[1].opacityAt(10250000), 127);
    QCOMPARE(cues[1].opacityAt(11000000), 255);
    QCOMPARE(cues[1].opacityAt(12250000), 128);
    QCOMPARE(cues[1].opacityAt(12600000), 0);

    // Tags are case insensitive.
    QCOMPARE(cues[2].layout.fade.inMs, 100);
    QCOMPARE(cues[2].layout.fade.outMs, 100);
}

void TestUcodecMedia::subtitleMoves()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:02.00,0:00:08.00,Default,,0,0,0,,"
            "{\\move(100,200,900,600)}Move\n"
            "Dialogue: 0,0:00:10.00,0:00:20.00,Default,,0,0,0,,"
            "{\\MOVE(0,0,1000,500,1000,3000)}Timed\n"
            "Dialogue: 0,0:00:20.00,0:00:30.00,Default,,0,0,0,,"
            "{\\move(0,0,100,100,0,10000)\\fad(2000,0)}Combo\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 3);

    // Without explicit times the movement spans the whole cue.
    QVERIFY(cues[0].layout.move.enabled);
    QCOMPARE(cues[0].layout.move.endMs, 0);
    SubtitleLayout layout = cues[0].layoutAt(2000000);
    QVERIFY(layout.hasPosition);
    QCOMPARE(layout.posX, 100.0);
    QCOMPARE(layout.posY, 200.0);
    layout = cues[0].layoutAt(5000000);
    QCOMPARE(layout.posX, 500.0);
    QCOMPARE(layout.posY, 400.0);
    layout = cues[0].layoutAt(8000000);
    QCOMPARE(layout.posX, 900.0);
    QCOMPARE(layout.posY, 600.0);

    // Explicit times hold at both ends and interpolate in between.
    layout = cues[1].layoutAt(10000000);
    QCOMPARE(layout.posX, 0.0);
    QCOMPARE(layout.posY, 0.0);
    layout = cues[1].layoutAt(12000000);
    QCOMPARE(layout.posX, 500.0);
    QCOMPARE(layout.posY, 250.0);
    layout = cues[1].layoutAt(14000000);
    QCOMPARE(layout.posX, 1000.0);
    QCOMPARE(layout.posY, 500.0);

    // layoutAt combines movement with fade opacity.
    layout = cues[2].layoutAt(21000000);
    QCOMPARE(layout.posX, 10.0);
    QCOMPARE(layout.posY, 10.0);
    QCOMPARE(layout.opacity, 127);
    layout = cues[2].layoutAt(25000000);
    QCOMPARE(layout.posX, 50.0);
    QCOMPARE(layout.posY, 50.0);
    QCOMPARE(layout.opacity, 255);

    // The cue's own layout is not modified by evaluation.
    QVERIFY(!cues[0].layout.hasPosition);
}

void TestUcodecMedia::subtitleClips()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,"
            "{\\clip(100,200,300,400)}Rect\n"
            "Dialogue: 0,0:00:10.00,0:00:20.00,Default,,0,0,0,,"
            "{\\iCLIP(300,400,100,200)}Inverse\n"
            "Dialogue: 0,0:00:20.00,0:00:30.00,Default,,0,0,0,,"
            "{\\clip(m 0 0 l 100 0 100 100)}Vector\n"
            "Dialogue: 0,0:00:30.00,0:00:40.00,Default,,0,0,0,,"
            "{\\iclip(2,m 0 0 l 50 0 50 50 0 50)}VectorInverse\n"
            "Dialogue: 0,0:00:40.00,0:00:50.00,Default,,0,0,0,,"
            "{\\clip(0,0,640,360)\\move(0,0,100,100,0,1000)}Combo\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 5);

    QVERIFY(cues[0].layout.clip.enabled);
    QVERIFY(!cues[0].layout.clip.inverse);
    QCOMPARE(cues[0].layout.clip.x1, 100.0);
    QCOMPARE(cues[0].layout.clip.y1, 200.0);
    QCOMPARE(cues[0].layout.clip.x2, 300.0);
    QCOMPARE(cues[0].layout.clip.y2, 400.0);

    // \iclip is case insensitive and coordinates are normalized.
    QVERIFY(cues[1].layout.clip.enabled);
    QVERIFY(cues[1].layout.clip.inverse);
    QCOMPARE(cues[1].layout.clip.x1, 100.0);
    QCOMPARE(cues[1].layout.clip.y1, 200.0);
    QCOMPARE(cues[1].layout.clip.x2, 300.0);
    QCOMPARE(cues[1].layout.clip.y2, 400.0);

    // Vector clip paths keep their drawing commands; the optional leading
    // scale is stored separately.
    QVERIFY(cues[2].layout.clip.enabled);
    QVERIFY(!cues[2].layout.clip.inverse);
    QCOMPARE(cues[2].layout.clip.path,
             QStringLiteral("m 0 0 l 100 0 100 100"));
    QCOMPARE(cues[2].layout.clip.pathScale, 1);

    QVERIFY(cues[3].layout.clip.enabled);
    QVERIFY(cues[3].layout.clip.inverse);
    QCOMPARE(cues[3].layout.clip.path,
             QStringLiteral("m 0 0 l 50 0 50 50 0 50"));
    QCOMPARE(cues[3].layout.clip.pathScale, 2);

    // Clipping survives layout evaluation together with movement.
    const SubtitleLayout layout = cues[4].layoutAt(40500000);
    QVERIFY(layout.clip.enabled);
    QCOMPARE(layout.clip.x2, 640.0);
    QCOMPARE(layout.posX, 50.0);
    QCOMPARE(layout.posY, 50.0);
}

void TestUcodecMedia::subtitleOverlaps()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,Base\n"
            "Dialogue: 2,0:00:02.00,0:00:08.00,Default,,0,0,0,,Sign\n"
            "Dialogue: 0,0:00:05.00,0:00:15.00,Default,,0,0,0,,Second\n"
            "Dialogue: 1,0:00:20.00,0:00:25.00,Default,,0,0,0,,Future\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 4);
    QCOMPARE(cues[0].layer, 0);
    QCOMPARE(cues[1].layer, 2);
    QCOMPARE(cues[2].layer, 0);
    QCOMPARE(cues[3].layer, 1);

    // All overlapping cues are returned; higher layers come last.
    QVector<SubtitleCue> active = SubtitleParser::activeCues(cues, 6000000);
    QCOMPARE(active.size(), 3);
    QCOMPARE(active[0].text, QStringLiteral("Base"));
    QCOMPARE(active[1].text, QStringLiteral("Second"));
    QCOMPARE(active[2].text, QStringLiteral("Sign"));

    // Cues are active on [start, end), and long overlaps are not dropped.
    active = SubtitleParser::activeCues(cues, 0);
    QCOMPARE(active.size(), 1);
    QCOMPARE(active[0].text, QStringLiteral("Base"));
    active = SubtitleParser::activeCues(cues, 10000000);
    QCOMPARE(active.size(), 1);
    QCOMPARE(active[0].text, QStringLiteral("Second"));
    active = SubtitleParser::activeCues(cues, 15000000);
    QVERIFY(active.isEmpty());
    active = SubtitleParser::activeCues(cues, 24000000);
    QCOMPARE(active.size(), 1);
    QCOMPARE(active[0].layer, 1);

    // Matroska ASS packets carry the layer in field 1.
    SubtitleCue packet = SubtitleParser::makePacketCue(
            QByteArrayLiteral("0,3,Default,,0,0,0,,{\\pos(640,360)}Packet"),
            QStringLiteral("ass"), 0, 1000000);
    QCOMPARE(packet.layer, 3);
    QCOMPARE(packet.text, QStringLiteral("Packet"));
}

void TestUcodecMedia::subtitleDrawings()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
            "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
            "Alignment, MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Arial,48,&H000000FF,&H000000FF,&H00000000,"
            "&H00000000,0,0,0,0,100,100,0,0,1,2,0,7,10,20,30,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,"
            "{\\p1\\pos(640,360)}m 0 0 l 200 0 l 100 150\n"
            "Dialogue: 0,0:00:10.00,0:00:20.00,Default,,0,0,0,,"
            "{\\p2\\c&HFF0000&}m 0,0 b 50,0 100,50 100,100\n"
            "Dialogue: 0,0:00:20.00,0:00:30.00,Default,,0,0,0,,"
            "{\\p1}draw{\\p0}Text\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 3);

    // Drawing-only events keep their commands instead of becoming empty.
    QVERIFY(cues[0].text.isEmpty());
    QVERIFY(!cues[0].drawing.isEmpty());
    QCOMPARE(cues[0].drawing.commands,
             QStringLiteral("m 0 0 l 200 0 l 100 150"));
    QCOMPARE(cues[0].drawing.scale, 1);
    QVERIFY(cues[0].layout.hasPosition);
    QCOMPARE(cues[0].layout.posX, 640.0);

    // \pN scales drawing coordinates; \c sets the fill colour.
    QCOMPARE(cues[1].drawing.scale, 2);
    QVERIFY(cues[1].drawing.hasColor);
    QCOMPARE(cues[1].drawing.color, quint32(0x0000FF));
    QVERIFY(cues[1].drawing.commands.contains(
            QLatin1String("b 50,0 100,50 100,100")));

    // Mixed text/drawing events keep both parts.
    QCOMPARE(cues[2].text, QStringLiteral("Text"));
    QVERIFY(!cues[2].drawing.isEmpty());

    // Drawing-only cues are returned as active.
    const QVector<SubtitleCue> active = SubtitleParser::activeCues(cues, 5000000);
    QCOMPARE(active.size(), 1);
    QVERIFY(active.first().text.isEmpty());
    QVERIFY(!active.first().drawing.isEmpty());
}

void TestUcodecMedia::subtitleStyles()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
            "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
            "Alignment, MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H8000FF00,"
            "&H400000FF,0,0,0,0,120,90,2,15,1,5,3,2,10,20,30,1\n"
            "Style: Box,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,"
            "&H80000000,0,0,0,0,100,100,0,0,3,5,3,2,10,20,30,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,Base\n"
            "Dialogue: 0,0:00:10.00,0:00:20.00,Default,,0,0,0,,"
            "{\\bord8\\shad4\\fnDejaVu Serif\\1a&H80&\\fs60}Styled\n"
            "Dialogue: 0,0:00:20.00,0:00:30.00,Default,,0,0,0,,"
            "{\\bord0\\shad0}Plain\n"
            "Dialogue: 0,0:00:30.00,0:00:40.00,Default,,0,0,0,,"
            "{\\alpha&HFF&\\fn}Reset\n"
            "Dialogue: 0,0:00:40.00,0:00:50.00,Default,,0,0,0,,"
            "{\\xshad5\\yshad2}Offsets\n"
            "Dialogue: 0,0:00:50.00,0:01:00.00,Default,,0,0,0,,"
            "a{\\bord9}b\n"
            "Dialogue: 0,0:01:00.00,0:01:10.00,Default,,0,0,0,,"
            "{\\fscx150\\fscy80\\frz-45\\fsp6}Transformed\n"
            "Dialogue: 0,0:01:10.00,0:01:20.00,Default,,0,0,0,,"
            "{\\3c&H0000FF&\\4c&HFF0000&\\3a&H20&\\4a&H10&}Colors\n"
            "Dialogue: 0,0:01:20.00,0:01:30.00,Box,,0,0,0,,Boxed\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 9);

    // Style fields become cue defaults and base runs.
    QCOMPARE(cues[0].layout.fontFamily, QStringLiteral("Arial"));
    QCOMPARE(cues[0].layout.borderWidth, 5.0);
    QCOMPARE(cues[0].layout.shadowX, 3.0);
    QCOMPARE(cues[0].layout.shadowY, 3.0);
    QCOMPARE(cues[0].layout.alpha, 255);
    QCOMPARE(cues[0].runs.first().fontFamily, QStringLiteral("Arial"));

    // Inline \fn, \bord, \shad and \1a override the style for the run.
    QCOMPARE(cues[1].runs.first().fontFamily, QStringLiteral("DejaVu Serif"));
    QCOMPARE(cues[1].runs.first().borderWidth, 8.0);
    QCOMPARE(cues[1].runs.first().shadowX, 4.0);
    QCOMPARE(cues[1].runs.first().shadowY, 4.0);
    QCOMPARE(cues[1].runs.first().alpha, 127);
    QCOMPARE(cues[1].runs.first().fontSize, 60);

    // Zero disables outline/shadow; \fn without a name resets the family.
    QCOMPARE(cues[2].runs.first().borderWidth, 0.0);
    QCOMPARE(cues[2].runs.first().shadowX, 0.0);
    QCOMPARE(cues[2].runs.first().shadowY, 0.0);
    QCOMPARE(cues[3].runs.first().fontFamily, QStringLiteral("Arial"));
    QCOMPARE(cues[3].runs.first().alpha, 0);

    // Independent shadow offsets.
    QCOMPARE(cues[4].runs.first().shadowX, 5.0);
    QCOMPARE(cues[4].runs.first().shadowY, 2.0);

    // Style changes split runs and affect only the following text.
    QCOMPARE(cues[5].runs.size(), 2);
    QCOMPARE(cues[5].runs.at(0).borderWidth, 5.0);
    QCOMPARE(cues[5].runs.at(1).borderWidth, 9.0);

    // Scale, spacing and angle come from the style and inline overrides.
    QCOMPARE(cues[0].runs.first().scaleX, 120.0);
    QCOMPARE(cues[0].runs.first().scaleY, 90.0);
    QCOMPARE(cues[0].runs.first().spacing, 2.0);
    QCOMPARE(cues[0].runs.first().rotation, 15.0);
    QCOMPARE(cues[6].runs.first().scaleX, 150.0);
    QCOMPARE(cues[6].runs.first().scaleY, 80.0);
    QCOMPARE(cues[6].runs.first().rotation, -45.0);
    QCOMPARE(cues[6].runs.first().spacing, 6.0);

    // Outline and shadow colours come from the style, including their ASS
    // alpha, and inline \3c/\4c/\3a/\4a override them.
    QVERIFY(cues[0].runs.first().hasOutlineColor);
    QCOMPARE(cues[0].runs.first().outlineColor, quint32(0x00FF00));
    QCOMPARE(cues[0].runs.first().outlineAlpha, 127);
    QVERIFY(cues[0].runs.first().hasShadowColor);
    QCOMPARE(cues[0].runs.first().shadowColor, quint32(0xFF0000));
    QCOMPARE(cues[0].runs.first().shadowAlpha, 191);
    QCOMPARE(cues[7].runs.first().outlineColor, quint32(0xFF0000));
    QCOMPARE(cues[7].runs.first().outlineAlpha, 223);
    QCOMPARE(cues[7].runs.first().shadowColor, quint32(0x0000FF));
    QCOMPARE(cues[7].runs.first().shadowAlpha, 239);

    // BorderStyle 3 uses the BackColour for an opaque line box.
    QCOMPARE(cues[0].layout.borderStyle, 1);
    QCOMPARE(cues[8].layout.borderStyle, 3);
    QVERIFY(cues[8].layout.hasBackColor);
    QCOMPARE(cues[8].layout.backColor, quint32(0x000000));
    QCOMPARE(cues[8].layout.backAlpha, 127);
}

void TestUcodecMedia::subtitleKaraoke()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 640\n"
            "PlayResY: 360\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
            "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
            "Alignment, MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Arial,40,&H00FFFFFF,&H0000FFFF,&H00000000,"
            "&H00000000,0,0,0,0,100,100,0,0,1,2,1,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
            "{\\k30}He{\\kf40}llo{\\ko30}!\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 1);
    const SubtitleCue &cue = cues.first();
    QCOMPARE(cue.text, QStringLiteral("Hello!"));

    QVERIFY(cue.hasSecondaryColor);
    QCOMPARE(cue.secondaryColor, quint32(0xFFFF00));
    QCOMPARE(cue.runs.first().color, quint32(0xFFFFFF));

    QCOMPARE(cue.karaoke.size(), 3);
    QCOMPARE(cue.karaoke.at(0).start, 0);
    QCOMPARE(cue.karaoke.at(0).length, 2);
    QCOMPARE(cue.karaoke.at(0).startMs, 0);
    QCOMPARE(cue.karaoke.at(0).durationMs, 300);
    QVERIFY(!cue.karaoke.at(0).fill);
    QVERIFY(!cue.karaoke.at(0).outline);

    QCOMPARE(cue.karaoke.at(1).start, 2);
    QCOMPARE(cue.karaoke.at(1).length, 3);
    QCOMPARE(cue.karaoke.at(1).startMs, 300);
    QCOMPARE(cue.karaoke.at(1).durationMs, 400);
    QVERIFY(cue.karaoke.at(1).fill);

    QCOMPARE(cue.karaoke.at(2).start, 5);
    QCOMPARE(cue.karaoke.at(2).length, 1);
    QCOMPARE(cue.karaoke.at(2).startMs, 700);
    QCOMPARE(cue.karaoke.at(2).durationMs, 300);
    QVERIFY(cue.karaoke.at(2).outline);

    QCOMPARE(cue.layoutAt(1000000).elapsedMs, qint64(1000));
}

void TestUcodecMedia::subtitleTransitions()
{
    const QString ass =
            "[Script Info]\n"
            "PlayResX: 1280\n"
            "PlayResY: 720\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
            "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
            "Alignment, MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,"
            "&H00000000,0,0,0,0,100,100,0,0,1,2,1,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
            "MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,"
            "{\\t(0,500,\\fscx150\\fscy80\\frz90\\fs60)}Grow\n"
            "Dialogue: 0,0:00:10.00,0:00:20.00,Default,,0,0,0,,"
            "{\\t(\\alpha&H80&\\1c&H00FF00&\\3c&HFF0000&\\4c&H0000FF&)}Fade\n"
            "Dialogue: 0,0:00:20.00,0:00:30.00,Default,,0,0,0,,"
            "{\\t(1000,2000,\\fscx50)}Late\n"
            "Dialogue: 0,0:00:30.00,0:00:40.00,Default,,0,0,0,,"
            "Before{\\t(0,1000,\\fscx120)}After\n";

    QVector<SubtitleCue> cues;
    QVERIFY(SubtitleParser::parseAss(ass, &cues));
    QCOMPARE(cues.size(), 4);

    // \t target values animate; they must not become static run styles.
    QCOMPARE(cues[0].transitions.size(), 1);
    QCOMPARE(cues[0].transitions.first().start, 0);
    QCOMPARE(cues[0].transitions.first().startMs, 0);
    QCOMPARE(cues[0].transitions.first().endMs, 500);
    QVERIFY(cues[0].transitions.first().hasScaleX);
    QCOMPARE(cues[0].transitions.first().scaleX, 150.0);
    QVERIFY(cues[0].transitions.first().hasScaleY);
    QCOMPARE(cues[0].transitions.first().scaleY, 80.0);
    QVERIFY(cues[0].transitions.first().hasRotation);
    QCOMPARE(cues[0].transitions.first().rotation, 90.0);
    QVERIFY(cues[0].transitions.first().hasFontSize);
    QCOMPARE(cues[0].transitions.first().fontSize, 60);
    QCOMPARE(cues[0].runs.first().scaleX, 100.0);
    QCOMPARE(cues[0].runs.first().fontSize, 48);

    // A transition without times runs until the cue ends.
    QCOMPARE(cues[1].transitions.size(), 1);
    QCOMPARE(cues[1].transitions.first().startMs, 0);
    QCOMPARE(cues[1].transitions.first().endMs, 10000);
    QVERIFY(cues[1].transitions.first().hasAlpha);
    QCOMPARE(cues[1].transitions.first().alpha, 127);
    QVERIFY(cues[1].transitions.first().hasColor);
    QCOMPARE(cues[1].transitions.first().color, quint32(0x00FF00));
    QCOMPARE(cues[1].transitions.first().outlineColor, quint32(0x0000FF));
    QCOMPARE(cues[1].transitions.first().shadowColor, quint32(0xFF0000));

    QCOMPARE(cues[2].transitions.first().startMs, 1000);
    QCOMPARE(cues[2].transitions.first().endMs, 2000);
    QCOMPARE(cues[2].transitions.first().scaleX, 50.0);

    // The transition starts at the text position where the tag occurs.
    QCOMPARE(cues[3].text, QStringLiteral("BeforeAfter"));
    QCOMPARE(cues[3].transitions.size(), 1);
    QCOMPARE(cues[3].transitions.first().start, 6);
    QCOMPARE(cues[3].transitions.first().scaleX, 120.0);
    QCOMPARE(cues[3].runs.first().scaleX, 100.0);
}

void TestUcodecMedia::pgsDecoder()
{
    const QByteArray palette = pgsPalette(
            0, {{1, 235, 128, 128, 255}, {2, 235, 128, 128, 128},
                {3, 16, 128, 128, 255}});
    // 2x2 object, two white pixels per line.
    const QByteArray objectRle("\x01\x01\x00\x00\x01\x01\x00\x00", 8);
    TestPgsObject ref;
    ref.id = 1;
    ref.x = 2;
    ref.y = 3;

    QByteArray packet;
    packet += pgsPcs(8, 8, 0, 0xc0, {ref});
    packet += palette;
    packet += pgsObject(1, 2, 2, objectRle);
    packet += pgsEnd();

    PgsDecoder decoder;
    QVector<BitmapSubtitleFrame> frames = decoder.feed(packet, 1000000);
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames[0].ptsUs, qint64(1000000));
    QCOMPARE(frames[0].canvasWidth, 8);
    QCOMPARE(frames[0].canvasHeight, 8);
    QVERIFY(!frames[0].image.isNull());
    QCOMPARE(frames[0].image.size(), QSize(8, 8));
    const QColor white = frames[0].image.pixelColor(2, 3);
    QCOMPARE(white.alpha(), 255);
    QVERIFY(white.red() > 240 && white.green() > 240 && white.blue() > 240);
    QCOMPARE(frames[0].image.pixelColor(4, 4).alpha(), 0);
    QCOMPARE(frames[0].image.pixelColor(1, 3).alpha(), 0);

    // The ".sup"/M2TS 13-byte headers and segments split across feeds work.
    // Standalone .sup files carry the display set PTS in each segment header,
    // so it overrides the demuxer timestamp passed to feed().
    QByteArray sup;
    sup += pgsSupFromSegment(pgsPcs(8, 8, 0, 0xc0, {ref}), 90000);
    sup += pgsSupFromSegment(palette, 90000);
    sup += pgsSupFromSegment(pgsObject(1, 2, 2, objectRle), 90000);
    sup += pgsSupFromSegment(pgsEnd(), 90000);
    sup += pgsSupFromSegment(pgsPcs(8, 8, 1, 0xc0, {}), 270000);
    sup += pgsSupFromSegment(pgsEnd(), 270000);

    PgsDecoder supDecoder;
    QVERIFY(supDecoder.feed(sup.left(5), 2000000).isEmpty());
    QVERIFY(supDecoder.feed(sup.mid(5, 10), 2000000).isEmpty());
    frames = supDecoder.feed(sup.mid(15), 2000000);
    QCOMPARE(frames.size(), 2);
    QCOMPARE(frames[0].ptsUs, qint64(1000000));
    QCOMPARE(frames[0].image.pixelColor(2, 3).alpha(), 255);
    QCOMPARE(frames[1].ptsUs, qint64(3000000));
    QVERIFY(frames[1].image.isNull());

    // A composition with no objects clears the display.
    PgsDecoder blankDecoder;
    frames = blankDecoder.feed(
            pgsPcs(8, 8, 0, 0xc0, {}) + pgsEnd(), 3000000);
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames[0].canvasWidth, 8);
    QCOMPARE(frames[0].canvasHeight, 8);
    QVERIFY(frames[0].image.isNull());

    // Cropped composition objects are placed at the composition position.
    const QByteArray fullObjectRle("\x00\xc0\x04\x01\x00\x00", 6);
    QByteArray croppedRle;
    for (int i = 0; i < 4; ++i)
        croppedRle += fullObjectRle;
    TestPgsObject cropped;
    cropped.id = 2;
    cropped.x = 1;
    cropped.y = 2;
    cropped.cropped = true;
    cropped.cropX = 1;
    cropped.cropY = 1;
    cropped.cropW = 2;
    cropped.cropH = 2;
    PgsDecoder croppedDecoder;
    frames = croppedDecoder.feed(
            pgsPcs(8, 8, 0, 0xc0, {cropped}) + palette +
                    pgsObject(2, 4, 4, croppedRle) + pgsEnd(),
            4000000);
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames[0].image.pixelColor(1, 2).alpha(), 255);
    QCOMPARE(frames[0].image.pixelColor(2, 3).alpha(), 255);
    QCOMPARE(frames[0].image.pixelColor(0, 2).alpha(), 0);
    QCOMPARE(frames[0].image.pixelColor(3, 4).alpha(), 0);

    // A palette update reuses cached objects.
    PgsDecoder updateDecoder;
    frames = updateDecoder.feed(packet, 5000000);
    QCOMPARE(frames.size(), 1);
    QByteArray update;
    update += pgsPcs(8, 8, 1, 0, {ref});
    update += pgsPalette(1, {{1, 16, 128, 128, 255}});
    update += pgsEnd();
    frames = updateDecoder.feed(update, 6000000);
    QCOMPARE(frames.size(), 1);
    const QColor black = frames[0].image.pixelColor(2, 3);
    QCOMPARE(black.alpha(), 255);
    QVERIFY(black.red() < 16 && black.green() < 16 && black.blue() < 16);
}

void TestUcodecMedia::supTrack()
{
    const QByteArray palette = pgsPalette(0, {{1, 235, 128, 128, 255}});
    const QByteArray objectRle("\x01\x01\x00\x00\x01\x01\x00\x00", 8);
    TestPgsObject ref;
    ref.id = 1;
    ref.x = 2;
    ref.y = 3;

    QByteArray sup;
    sup += pgsSupFromSegment(pgsPcs(8, 8, 0, 0xc0, {ref}), 90000);
    sup += pgsSupFromSegment(palette, 90000);
    sup += pgsSupFromSegment(pgsObject(1, 2, 2, objectRle), 90000);
    sup += pgsSupFromSegment(pgsEnd(), 90000);
    // Palette update at 2s: normal composition state reuses the cached object.
    sup += pgsSupFromSegment(pgsPcs(8, 8, 1, 0, {ref}), 180000);
    sup += pgsSupFromSegment(pgsPalette(1, {{1, 16, 128, 128, 255}}), 180000);
    sup += pgsSupFromSegment(pgsEnd(), 180000);
    // Clear screen at 3s.
    sup += pgsSupFromSegment(pgsPcs(8, 8, 1, 0xc0, {}), 270000);
    sup += pgsSupFromSegment(pgsEnd(), 270000);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("sample.sup");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(sup), qint64(sup.size()));
    file.close();

    SupTrack track;
    QVERIFY(track.load(path));
    QCOMPARE(track.displaySetCount(), 3);
    QVERIFY(track.frameAt(500000).isNull());

    QImage image = track.frameAt(1500000);
    QCOMPARE(image.size(), QSize(8, 8));
    QCOMPARE(image.pixelColor(2, 3).alpha(), 255);
    QVERIFY(image.pixelColor(2, 3).red() > 240);

    image = track.frameAt(2500000);
    const QColor black = image.pixelColor(2, 3);
    QCOMPARE(black.alpha(), 255);
    QVERIFY(black.red() < 16 && black.green() < 16 && black.blue() < 16);

    QVERIFY(track.frameAt(3500000).isNull());
    // Backward seek replays from the last epoch start.
    image = track.frameAt(1500000);
    QCOMPARE(image.pixelColor(2, 3).alpha(), 255);
    QVERIFY(image.pixelColor(2, 3).red() > 240);
}

void TestUcodecMedia::dvbSubDecoder()
{
    // 4-bit pixel strings, one line per field. The object sits at (0,0) in a
    // 2x2 region placed at (4,5).
    QByteArray packet("\x20", 1); // data_identifier
    packet += dvbDisplayDefinition(8, 8);
    packet += dvbPage(4, 0, 2, {{0, QPoint(4, 5)}});
    packet += dvbClut(0, 4, {{1, 235, 128, 128, 0}});
    packet += dvbRegion(0, 2, 2, 4, 0, true, 0, {{1, 0, 0, 0}});
    packet += dvbObject(1, QByteArray("\x11\x11\x00", 3),
                        QByteArray("\x11\x11\x00", 3));
    packet += dvbEnd();

    DvbSubDecoder decoder;
    decoder.setFallbackCanvasSize(QSize(8, 8));
    QVector<BitmapSubtitleFrame> frames = decoder.feed(packet, 1000000);
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames[0].ptsUs, qint64(1000000));
    QCOMPARE(frames[0].endUs, qint64(5000000));
    QCOMPARE(frames[0].image.size(), QSize(8, 8));
    const QColor white = frames[0].image.pixelColor(4, 5);
    QCOMPARE(white.alpha(), 255);
    QVERIFY(white.red() > 240 && white.green() > 240 && white.blue() > 240);
    QCOMPARE(frames[0].image.pixelColor(5, 6).alpha(), 255);
    QCOMPARE(frames[0].image.pixelColor(3, 5).alpha(), 0);
    QCOMPARE(frames[0].image.pixelColor(6, 7).alpha(), 0);

    // The same page version can still carry a CLUT update; the cached region
    // and object data are re-rendered at the end of that display set.
    QByteArray paletteUpdate;
    paletteUpdate += dvbPage(0, 0, 2, {{0, QPoint(4, 5)}});
    paletteUpdate += dvbClut(0, 4, {{1, 16, 128, 128, 0}});
    paletteUpdate += dvbEnd();
    frames = decoder.feed(paletteUpdate, 6000000);
    QCOMPARE(frames.size(), 1);
    const QColor black = frames[0].image.pixelColor(4, 5);
    QCOMPARE(black.alpha(), 255);
    QVERIFY(black.red() < 16 && black.green() < 16 && black.blue() < 16);

    // 2-bit pixel string (01 01 = two pixels of colour 1).
    QByteArray twoBit;
    twoBit += dvbPage(0, 0, 2, {{0, QPoint(0, 0)}});
    twoBit += dvbClut(0, 2, {{1, 235, 128, 128, 0}});
    twoBit += dvbRegion(0, 2, 2, 2, 0, true, 0, {{1, 0, 0, 0}});
    twoBit += dvbObject(1, QByteArray("\x10\x54\x00", 3),
                        QByteArray("\x10\x54\x00", 3));
    twoBit += dvbEnd();
    {
        DvbSubDecoder bit2;
        bit2.setFallbackCanvasSize(QSize(4, 4));
        frames = bit2.feed(twoBit, 2000000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].endUs, qint64(0));
        QCOMPARE(frames[0].image.pixelColor(0, 0).alpha(), 255);
        QCOMPARE(frames[0].image.pixelColor(1, 1).alpha(), 255);
        QCOMPARE(frames[0].image.pixelColor(2, 0).alpha(), 0);
    }

    // 8-bit pixel string uses one byte per pixel and an end-of-line marker.
    QByteArray eightBit;
    eightBit += dvbPage(0, 0, 2, {{0, QPoint(0, 0)}});
    eightBit += dvbClut(0, 8, {{1, 235, 128, 128, 0}});
    eightBit += dvbRegion(0, 2, 2, 8, 0, true, 0, {{1, 0, 0, 0}});
    eightBit += dvbObject(1, QByteArray("\x12\x01\x01\x00\x00", 5),
                          QByteArray("\x12\x01\x01\x00\x00", 5));
    eightBit += dvbEnd();
    {
        DvbSubDecoder bit8;
        bit8.setFallbackCanvasSize(QSize(4, 4));
        frames = bit8.feed(eightBit, 3000000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].image.pixelColor(0, 0).alpha(), 255);
        QCOMPARE(frames[0].image.pixelColor(1, 1).alpha(), 255);
    }

    // A 2-bit object in a 4-bit region uses the default 2->4 mapping table
    // (11 -> 15), so entry 15 of the CLUT is used.
    QByteArray mapped;
    mapped += dvbPage(0, 0, 2, {{0, QPoint(0, 0)}});
    mapped += dvbClut(0, 4, {{15, 235, 128, 128, 0}});
    mapped += dvbRegion(0, 2, 2, 4, 0, true, 0, {{1, 0, 0, 0}});
    mapped += dvbObject(1, QByteArray("\x10\xff\x00", 3),
                        QByteArray("\x10\xff\x00", 3));
    mapped += dvbEnd();
    {
        DvbSubDecoder mapDecoder;
        mapDecoder.setFallbackCanvasSize(QSize(4, 4));
        frames = mapDecoder.feed(mapped, 3500000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].image.pixelColor(0, 0).alpha(), 255);
        QCOMPARE(frames[0].image.pixelColor(1, 1).alpha(), 255);
    }

    // Segments split across PES packets are buffered; the data_identifier is
    // only present at the start of each PES payload.
    {
        DvbSubDecoder split;
        split.setFallbackCanvasSize(QSize(8, 8));
        QVERIFY(split.feed(packet.left(9), 4000000).isEmpty());
        frames = split.feed(packet.mid(9), 4000000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].image.pixelColor(4, 5).alpha(), 255);
    }

    // A page without regions clears the display.
    {
        DvbSubDecoder clear;
        clear.setFallbackCanvasSize(QSize(8, 8));
        frames = clear.feed(dvbPage(0, 1, 0, {}) + dvbEnd(), 5000000);
        QCOMPARE(frames.size(), 1);
        QVERIFY(frames[0].image.isNull());
    }

    // Display window offsets are added to region positions and expand the
    // canvas beyond the fallback video size.
    QByteArray windowPacket;
    windowPacket += dvbDisplayWindow(26, 21, 5, 25, 3, 20);
    windowPacket += dvbPage(0, 0, 2, {{0, QPoint(2, 2)}});
    windowPacket += dvbClut(0, 4, {{1, 235, 128, 128, 0}});
    windowPacket += dvbRegion(0, 2, 2, 4, 0, true, 0, {{1, 0, 0, 0}});
    windowPacket += dvbObject(1, QByteArray("\x11\x11\x00", 3),
                              QByteArray("\x11\x11\x00", 3));
    windowPacket += dvbEnd();
    {
        DvbSubDecoder window;
        window.setFallbackCanvasSize(QSize(8, 8));
        frames = window.feed(windowPacket, 6000000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].image.size(), QSize(26, 21));
        QCOMPARE(frames[0].image.pixelColor(7, 5).alpha(), 255);
        QCOMPARE(frames[0].image.pixelColor(6, 5).alpha(), 0);
    }

    // reset() clears stream state but keeps the video-sized fallback canvas,
    // so a page without a display definition still renders at video geometry.
    QByteArray noDefinition;
    noDefinition += dvbPage(0, 0, 2, {{0, QPoint(4, 5)}});
    noDefinition += dvbClut(0, 4, {{1, 235, 128, 128, 0}});
    noDefinition += dvbRegion(0, 2, 2, 4, 0, true, 0, {{1, 0, 0, 0}});
    noDefinition += dvbObject(1, QByteArray("\x11\x11\x00", 3),
                              QByteArray("\x11\x11\x00", 3));
    noDefinition += dvbEnd();
    {
        DvbSubDecoder reset;
        reset.setFallbackCanvasSize(QSize(8, 8));
        reset.reset();
        frames = reset.feed(noDefinition, 7000000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].image.size(), QSize(8, 8));
        QCOMPARE(frames[0].image.pixelColor(4, 5).alpha(), 255);
    }
}

void TestUcodecMedia::tsDvbPesCompletes()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int pmtPid = 0x1000;
    const int audioPid = 0x101;
    const int subtitlePid = 0x102;
    int patCc = 0;
    int pmtCc = 0;
    int audioCc = 0;
    int subtitleCc = 0;

    QByteArray ts;
    ts += tsPsiPacket(0, tsPat(pmtPid), &patCc);
    ts += tsPsiPacket(pmtPid, tsPmt(audioPid, subtitlePid), &pmtCc);

    const QByteArray adts("\xff\xf1\x50\x80\x00\x1f\xfc", 7);
    for (const QByteArray &packet :
         tsPackets(audioPid, tsPes(0xc0, 0, adts), &audioCc)) {
        ts += packet;
    }

    QByteArray subtitleData("\x20", 1);
    subtitleData += dvbDisplayDefinition(8, 8);
    subtitleData += dvbPage(0, 0, 2, {{0, QPoint(2, 2)}});
    subtitleData += dvbClut(0, 4, {{1, 235, 128, 128, 0}});
    subtitleData += dvbRegion(0, 2, 2, 4, 0, true, 0, {{1, 0, 0, 0}});
    subtitleData += dvbObject(1, QByteArray("\x11\x11\x00", 3),
                              QByteArray("\x11\x11\x00", 3));
    subtitleData += dvbEnd();
    for (const QByteArray &packet :
         tsPackets(subtitlePid, tsPes(0xbd, 90000, subtitleData), &subtitleCc)) {
        ts += packet;
    }

    // Sparse PES streams must not wait for the next start code (or EOF): the
    // subtitle packet has a declared length and completes on its own.
    for (int i = 1; i <= 10; ++i) {
        for (const QByteArray &packet :
             tsPackets(audioPid, tsPes(0xc0, quint32(i) * 9000, adts), &audioCc)) {
            ts += packet;
        }
    }

    const QString path = writeFile(dir, QStringLiteral("dvb.ts"), ts);
    QVERIFY(!path.isEmpty());

    TsDemuxer demuxer;
    QString error;
    QVERIFY2(demuxer.open(path, &error), qPrintable(error));
    int subtitleStream = -1;
    for (const StreamInfo &stream : demuxer.streams()) {
        if (stream.type == StreamInfo::Subtitle) {
            QCOMPARE(stream.subtitle.format, QStringLiteral("dvb"));
            subtitleStream = stream.index;
        }
    }
    QCOMPARE(subtitleStream, subtitlePid);

    DvbSubDecoder decoder;
    decoder.setFallbackCanvasSize(QSize(8, 8));
    bool seenSubtitle = false;
    int subtitleReadIndex = -1;
    for (int i = 0; i < 8; ++i) {
        Packet packet;
        if (!demuxer.readPacket(packet))
            break;
        if (packet.stream != subtitlePid)
            continue;
        seenSubtitle = true;
        subtitleReadIndex = i;
        QCOMPARE(packet.pts, qint64(1000000));
        const QVector<BitmapSubtitleFrame> frames =
                decoder.feed(packet.data, packet.pts);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].image.pixelColor(2, 2).alpha(), 255);
        break;
    }
    QVERIFY(seenSubtitle);
    QVERIFY(subtitleReadIndex <= 2);
}

void TestUcodecMedia::tenBitFramesDownconvert()
{
    const auto put16 = [](QByteArray &buf, int index, quint16 v) {
        qToLittleEndian(v, reinterpret_cast<uchar *>(buf.data() + index));
    };

    // 4x2 luma + 2x1 chroma, 10-bit sample values.
    const quint16 luma[8] = {0, 1023, 512, 1020, 256, 768, 64, 960};

    // P010: 2 planes, 10 bits left-aligned in 16-bit words, interleaved UV.
    QByteArray p010y(4 * 2 * 2, '\0');
    QByteArray p010uv(2 * 1 * 4, '\0');
    for (int i = 0; i < 8; ++i)
        put16(p010y, i * 2, quint16(luma[i] << 6));
    put16(p010uv, 0, quint16(512 << 6));  // U0
    put16(p010uv, 2, quint16(1020 << 6)); // V0
    put16(p010uv, 4, quint16(256 << 6));  // U1
    put16(p010uv, 6, quint16(1023 << 6)); // V1

    ucodec_frame frame{};
    frame.data[0] = reinterpret_cast<uint8_t *>(p010y.data());
    frame.data[1] = reinterpret_cast<uint8_t *>(p010uv.data());
    frame.linesize[0] = 8;
    frame.linesize[1] = 8;
    frame.format = UCODEC_FMT_P010;
    frame.width = 4;
    frame.height = 2;
    frame.pts = 42;

    VideoFrame out = videoFrameFromUcodec(&frame, ColorSpace::BT2020, true);
    QVERIFY(out.isValid());
    QCOMPARE(out.format, int(UCODEC_FMT_YUV420P));
    QCOMPARE(out.width, 4);
    QCOMPARE(out.height, 2);
    QCOMPARE(out.chromaWidth, 2);
    QCOMPARE(out.chromaHeight, 1);
    QCOMPARE(out.fullRange, true);
    QCOMPARE(out.pts, qint64(42));
    const quint8 wantY[8] = {0, 255, 128, 255, 64, 192, 16, 240};
    for (int i = 0; i < 8; ++i)
        QCOMPARE(static_cast<quint8>(out.y.at(i)), wantY[i]);
    QCOMPARE(static_cast<quint8>(out.u.at(0)), quint8(128));
    QCOMPARE(static_cast<quint8>(out.v.at(0)), quint8(255));
    QCOMPARE(static_cast<quint8>(out.u.at(1)), quint8(64));
    QCOMPARE(static_cast<quint8>(out.v.at(1)), quint8(255));

    // YUV420P10LE: 3 planes, sample in the low bits.
    QByteArray p10y(4 * 2 * 2, '\0');
    QByteArray p10u(2 * 1 * 2, '\0');
    QByteArray p10v(2 * 1 * 2, '\0');
    for (int i = 0; i < 8; ++i)
        put16(p10y, i * 2, luma[i]);
    put16(p10u, 0, 512);
    put16(p10u, 2, 256);
    put16(p10v, 0, 1020);
    put16(p10v, 2, 1023);

    ucodec_frame frame10{};
    frame10.data[0] = reinterpret_cast<uint8_t *>(p10y.data());
    frame10.data[1] = reinterpret_cast<uint8_t *>(p10u.data());
    frame10.data[2] = reinterpret_cast<uint8_t *>(p10v.data());
    frame10.linesize[0] = 8;
    frame10.linesize[1] = 4;
    frame10.linesize[2] = 4;
    frame10.format = UCODEC_FMT_YUV420P10;
    frame10.width = 4;
    frame10.height = 2;
    frame10.pts = 43;

    VideoFrame out10 = videoFrameFromUcodec(&frame10, ColorSpace::BT709, false);
    QVERIFY(out10.isValid());
    QCOMPARE(out10.format, int(UCODEC_FMT_YUV420P));
    QCOMPARE(out10.chromaWidth, 2);
    QCOMPARE(out10.chromaHeight, 1);
    QCOMPARE(out10.fullRange, false);
    for (int i = 0; i < 8; ++i)
        QCOMPARE(static_cast<quint8>(out10.y.at(i)), wantY[i]);
    QCOMPARE(static_cast<quint8>(out10.u.at(0)), quint8(128));
    QCOMPARE(static_cast<quint8>(out10.u.at(1)), quint8(64));
    QCOMPARE(static_cast<quint8>(out10.v.at(0)), quint8(255));
    QCOMPARE(static_cast<quint8>(out10.v.at(1)), quint8(255));

    // Screenshot/thumbnail CPU path accepts the converted frame too.
    const QImage image = videoFrameToImage(out, 0);
    QCOMPARE(image.size(), QSize(4, 2));
}

QTEST_GUILESS_MAIN(TestUcodecMedia)

#include "test_ucodec_media.moc"
