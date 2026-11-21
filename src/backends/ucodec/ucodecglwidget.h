// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DMR_UCODEC_GL_WIDGET_H
#define DMR_UCODEC_GL_WIDGET_H

#include "media/subtitle.h"
#include "media/videoframe.h"

#include <QColor>
#include <QFont>
#include <QOpenGLBuffer>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>

class QOpenGLShaderProgram;
class QPainter;

namespace dmr {

class UcodecGLWidget : public QOpenGLWidget, protected QOpenGLFunctions
{
    Q_OBJECT
public:
    explicit UcodecGLWidget(QWidget *parent = nullptr);
    ~UcodecGLWidget() override;

    void setFrame(const media::VideoFrame &frame);
    void clearFrame();
    bool hasFrame() const { return m_frame.isValid(); }

    QImage takeImage() const;

    void setVideoSize(const QSize &size);
    QSize videoSize() const { return m_videoSize; }

    void setAspectRatio(double ratio);
    double aspectRatio() const { return m_aspect; }

    void setRotation(int rotation);
    int rotation() const { return m_rotation; }

    void setRoundedClip(bool rounded);
    bool roundedClip() const { return m_rounded; }

    void setPlaying(bool playing) { m_playing = playing; }
    bool playing() const { return m_playing; }

    // Cues are already evaluated for the current position (layer order,
    // opacity and movement) and get painted in that order.
    void setSubtitleCues(const QVector<media::SubtitleCue> &cues);
    // Bitmap subtitle overlay (PGS). A null image clears it.
    void setSubtitleImage(const QImage &image);
    void setSubtitleStyle(const QString &fontFamily, int pixelSize, const QColor &color);

    // Shared by the on-screen renderer and screenshot export.
    static void paintSubtitle(QPainter &painter, const QString &text,
                              const QVector<media::SubtitleStyleRun> &runs,
                              const QSize &canvas, const QFont &font,
                              int alignment, const QColor &defaultColor,
                              const media::SubtitleLayout &layout = {});
    // Paints a cue's vector drawing (if any) and its text.
    static void paintCue(QPainter &painter, const media::SubtitleCue &cue,
                         const QSize &canvas, const QFont &font,
                         const QColor &defaultColor);

protected:
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;

private:
    void uploadFrame();
    void drawVideo();
    void drawSubtitle();
    QRectF videoRect() const;

    GLuint m_textures[3] = {0, 0, 0};
    QOpenGLShaderProgram *m_program = nullptr;
    QOpenGLBuffer m_vbo;
    media::VideoFrame m_frame;
    int m_texWidth = 0;
    int m_texHeight = 0;
    int m_texChromaWidth = 0;
    int m_texChromaHeight = 0;
    bool m_texBgra = false;
    bool m_dirty = false;
    QSize m_videoSize;
    double m_aspect = 0.0;
    int m_rotation = 0;
    bool m_rounded = false;
    bool m_playing = false;
    QVector<media::SubtitleCue> m_subtitleCues;
    QImage m_subtitleImage;
    qint64 m_subtitleImageKey = -1;
    QFont m_subtitleFont;
    int m_subtitleSize = 28;
    QColor m_subtitleColor = Qt::white;
};

} // namespace dmr

#endif // DMR_UCODEC_GL_WIDGET_H
