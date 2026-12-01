// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_UCODEC_PROXY_H
#define DMR_UCODEC_PROXY_H

#include <player_backend.h>
#include <player_engine.h>

#include "media/audiodecoder.h"
#include "media/audiomixer.h"
#include "media/audiooutput.h"
#include "media/dvbsubdecoder.h"
#include "media/mediasource.h"
#include "media/pgsdecoder.h"
#include "media/subtitle.h"
#include "media/suptrack.h"
#include "media/videoframe.h"

#include <QElapsedTimer>
#include <QImage>
#include <QMutex>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <deque>
#include <memory>
#include <thread>

extern "C" {
#include <ucodec/ucodec.h>
}

namespace dmr {

class UcodecGLWidget;

// Self contained playback backend built on libucodec: in-tree demuxers,
// ucodec hardware/software video decoding, dlopen'ed audio decoders and a
// PulseAudio sink. No FFmpeg and no libmpv are used at runtime.
class UcodecProxy : public Backend
{
    Q_OBJECT

public:
    explicit UcodecProxy(QWidget *parent = nullptr);
    ~UcodecProxy() override;

    // Keep the surface used by PlayerEngine/MainWindow instead of casts to
    // the old mpv backend.
    void setDecodeModel(const QVariant &value);
    QVariant getDecodeModel();
    void refreshDecode();
    void updateRoundClip(bool roundClip);
    void pollingEndOfPlayback();

    const PlayingMovieInfo &playingMovieInfo() override;
    bool isPlayable() const override;

    qint64 duration() const override;
    qint64 elapsed() const override;
    QSize videoSize() const override;

    void setPlaySpeed(double times) override;
    void savePlaybackPosition() override;

    void updateSubStyle(const QString &font, int sz) override;
    void setSubCodepage(const QString &cp) override;
    QString subCodepage() override;
    void addSubSearchPath(const QString &path) override;
    void firstInit() override;
    bool loadSubtitle(const QFileInfo &fi) override;
    void toggleSubtitle() override;
    bool isSubVisible() override;
    void selectSubtitle(int id) override;
    void selectTrack(int id) override;
    void setSubDelay(double secs) override;
    double subDelay() const override;

    int aid() const override;
    int sid() const override;

    void changeSoundMode(SoundMode mode) override;
    int volume() const override;
    bool muted() const override;

    void setVideoAspect(double r) override;
    double videoAspect() const override;
    int videoRotation() const override;
    void setVideoRotation(int degree) override;

    QImage takeScreenshot() override;
    void burstScreenshot() override;
    void stopBurstScreenshot() override;

    QVariant getProperty(const QString &name) override;
    void setProperty(const QString &name, const QVariant &value) override;

    void nextFrame() override;
    void previousFrame() override;
    void makeCurrent() override;
    void changehwaccelMode(hwaccelMode mode) override;

public slots:
    void play() override;
    void pauseResume() override;
    void stop() override;

    void seekForward(int secs) override;
    void seekBackward(int secs) override;
    void seekAbsolute(int pos) override;

    void volumeUp() override;
    void volumeDown() override;
    void changeVolume(int value) override;
    void toggleMute() override;
    void setMute(bool mute) override;

protected:
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;

private slots:
    void onRenderTick();
    void restoreExternalSubtitles();

private:
    struct PacketQueue;
    struct FrameQueue;

    struct ExternalSubtitle {
        int id = -1;
        QString path;
        QString title;
        QString format;
        QVector<media::SubtitleCue> cues;
        std::shared_ptr<media::SupTrack> bitmap;
    };

    void openMedia();
    void closeMedia();
    void startThreads();
    void stopThreads();

    void demuxLoop();
    void videoLoop();
    void audioLoop();

    bool createVideoDecoder();
    void destroyVideoDecoder();

    static void ramFrameCallback(const ucodec_frame *frame, void *user);
    void onDecodedFrame(const ucodec_frame *frame);

    void handleSubtitlePacket(const media::Packet &packet);
    void updateMovieInfo();
    void reselectStreams();

    void seekInternal(qint64 targetUs, bool keepPaused);
    qint64 currentPositionUs() const;
    qint64 clampPositionUs(qint64 us) const;
    void finishPlayback();
    void setState(PlayState state);

    void displayFrame(const media::VideoFrame &frame);
    void presentPausedFrames();
    void updateSubtitleWidget(qint64 positionUs);
    QVector<media::SubtitleCue> activeSubtitles(qint64 positionUs) const;
    QImage activeBitmapFrame(qint64 positionUs);
    void resetBitmapSubtitles();
    void trimBitmapSubtitles(qint64 targetUs);
    void seedBitmapSubtitles(qint64 targetUs);
    QImage screenshotImage(bool withSubtitles);

    void applyAudioSettings();
    void recreateAudioDecoder();

    void startBurstStep();
    void processBurstTick();

private:
    // Media/demux state. Only touched by the GUI thread while the worker
    // threads are stopped.
    std::unique_ptr<media::MediaSource> m_source;
    QList<media::StreamInfo> m_streams;
    media::StreamInfo m_videoInfo;
    media::StreamInfo m_audioInfo;
    media::StreamInfo m_subInfo;
    int m_videoStreamIndex = -1;
    int m_audioStreamIndex = -1;
    int m_subtitleStreamIndex = -1;
    std::atomic<bool> m_hasVideo{false};
    std::atomic<bool> m_hasAudio{false};

    ucodec_decoder *m_decoder = nullptr;
    QByteArray m_videoHeaders; // VPS/SPS/PPS (Annex-B) from container extradata
    std::atomic<bool> m_needVideoHeaders{false};
    media::AudioDecoder *m_audioDecoder = nullptr;
    media::AudioMixer m_mixer;
    media::AudioOutput m_audioOutput;
    mutable QMutex m_mixerMutex;
    mutable QMutex m_audioOutputMutex;

    std::unique_ptr<PacketQueue> m_videoPackets;
    std::unique_ptr<PacketQueue> m_audioPackets;
    std::unique_ptr<FrameQueue> m_frames;
    std::thread m_demuxThread;
    std::thread m_videoThread;
    std::thread m_audioThread;

    std::atomic<bool> m_abort{false};
    std::atomic<bool> m_demuxDone{false};
    std::atomic<bool> m_videoDone{false};
    std::atomic<bool> m_audioDone{false};
    std::atomic<bool> m_seeking{false};
    std::atomic<bool> m_pausedFlag{false};
    std::atomic<bool> m_eofReached{false};
    std::atomic<bool> m_fatalError{false};
    std::atomic<bool> m_errorEmitted{false};
    std::atomic<bool> m_audioStarted{false};
    std::atomic<qint64> m_audioSyncUs{0};
    std::atomic<qint64> m_durationUs{0};
    std::atomic<int> m_videoWidth{0};
    std::atomic<int> m_videoHeight{0};
    std::atomic<int> m_volume{100};
    std::atomic<bool> m_muted{false};
    std::atomic<int> m_soundMode{int(SoundMode::Stereo)};
    std::atomic<double> m_speed{1.0};
    std::atomic<int> m_decodeMode{DecodeMode::AUTO};
    std::atomic<bool> m_pauseOnStart{false};
    std::atomic<qint64> m_lastPresentedPts{-1};
    std::atomic<qint64> m_lastElapsedUs{0};
    std::atomic<int> m_consecutiveDecodeErrors{0};
    // Decoder health. ucodec can switch a hardware session to its software
    // engine mid-stream, and some profiles decode "successfully" without ever
    // producing a picture; both need player-side accounting.
    std::atomic<int> m_decoderPath{UCODEC_PATH_SW};
    std::atomic<int> m_videoPacketsFed{0};
    std::atomic<int> m_videoFramesDelivered{0};
    std::atomic<int> m_invalidVideoFrames{0};
    std::atomic<bool> m_waitKeyframeAfterFallback{false};
    // Bounded keyframe wait: a fallback resumes on a keyframe, but demuxers
    // without reliable key flags must not stall the feed forever.
    int m_fallbackKeyWait = 0;
    // After seekInternal() recreates the decoder, drop packets until the first
    // keyframe. Some containers only index clusters, so the demuxer's first
    // packet can be mid-GOP; a fresh decoder cannot decode it.
    std::atomic<bool> m_waitKeyframeAfterSeek{false};
    int m_seekKeyWait = 0;
    // Raw elementary streams have no display timestamps. Frames get a
    // monotonic cadence in decoder output (display) order instead of the
    // demuxer's decode-order packet timestamps. Video thread only.
    qint64 m_rawDisplayPtsUs = -1;

    // Playback clock. Wall clock before audio starts and when the file has no
    // audio; audio device clock otherwise.
    mutable QMutex m_clockMutex;
    QElapsedTimer m_clock;
    qint64 m_clockBaseUs = 0;
    qint64 m_pausedPositionUs = 0;

    UcodecGLWidget *m_gl = nullptr;
    media::VideoFrame m_currentFrame;
    std::deque<media::VideoFrame> m_frameHistory;
    int m_userRotation = 0;
    int m_containerRotation = 0;
    double m_aspect = 0.0;

    bool m_presentAfterSeek = false;
    int m_pendingStep = 0;

    QTimer m_renderTimer;
    qint64 m_lastEmittedElapsedUs = -1;
    bool m_allDone = false;
    qint64 m_stallLastUs = -1;
    QElapsedTimer m_stallTimer;

    // Subtitles
    mutable QMutex m_cueMutex;
    QVector<media::SubtitleCue> m_embeddedCues;
    mutable QMutex m_bitmapMutex;
    std::unique_ptr<media::PgsDecoder> m_pgsDecoder;
    std::unique_ptr<media::DvbSubDecoder> m_dvbDecoder;
    QVector<media::BitmapSubtitleFrame> m_bitmapFrames;
    QVector<ExternalSubtitle> m_externalSubs;
    int m_activeExternal = -1;
    int m_nextExternalId = 1000000;
    int m_sid = -1;
    bool m_subVisible = false;
    double m_subDelaySecs = 0.0;
    QString m_subCodepage = QStringLiteral("auto");
    QString m_subFont;
    int m_subFontSize = 28;

    PlayingMovieInfo m_movieInfo;
    mutable QMutex m_infoMutex;

    // Burst screenshots
    bool m_bursting = false;
    bool m_burstWaiting = false;
    int m_burstIndex = 0;
    qint64 m_burstSavedPosUs = 0;
    QVector<qint64> m_burstTargetsUs;
    qint64 m_burstTargetUs = 0;
    QElapsedTimer m_burstWaitTimer;
    media::VideoFrame m_burstLastFrame;
};

} // namespace dmr

#endif // DMR_UCODEC_PROXY_H
