// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ucodecglwidget.h"

#include <QOpenGLContext>
#include <QOpenGLShaderProgram>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QVector>
#include <QVector2D>
#include <QVector3D>

#include <cmath>

namespace dmr {

namespace {

const char *kVertexShader = R"(
attribute vec2 position;
attribute vec2 vTexCoord;
uniform vec2 uTexX;
uniform vec2 uTexY;
varying vec2 texCoord;
void main()
{
    vec2 p = vTexCoord - 0.5;
    texCoord = vec2(dot(uTexX, p), dot(uTexY, p)) + 0.5;
    gl_Position = vec4(position, 0.0, 1.0);
}
)";

const char *kFragmentShader = R"(
varying vec2 texCoord;
uniform sampler2D texY;
uniform sampler2D texU;
uniform sampler2D texV;
uniform int uFormat;      // 0 = planar YUV, 1 = BGRA
uniform float uYBlack;
uniform float uYScale;
uniform float uUVScale;
uniform vec3 uCoeffR;
uniform vec3 uCoeffG;
uniform vec3 uCoeffB;
uniform vec2 uRectOrigin;
uniform vec2 uRectSize;
uniform float uRadius;

void main()
{
    if (uRadius > 0.5) {
        vec2 p = gl_FragCoord.xy - uRectOrigin;
        vec2 halfSize = uRectSize * 0.5;
        vec2 q = abs(p - halfSize) - (halfSize - vec2(uRadius));
        float d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - uRadius;
        if (d > 0.0)
            discard;
    }

    if (uFormat == 1) {
        gl_FragColor = vec4(texture2D(texY, texCoord).rgb, 1.0);
        return;
    }

    float y = (texture2D(texY, texCoord).r - uYBlack) * uYScale;
    float u = (texture2D(texU, texCoord).r - 0.5) * uUVScale;
    float v = (texture2D(texV, texCoord).r - 0.5) * uUVScale;
    vec3 yuv = vec3(y, u, v);
    vec3 rgb = vec3(dot(uCoeffR, yuv), dot(uCoeffG, yuv), dot(uCoeffB, yuv));
    gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)";

} // namespace

UcodecGLWidget::UcodecGLWidget(QWidget *parent)
    : QOpenGLWidget(parent)
{
    setAttribute(Qt::WA_TranslucentBackground);
    setAutoFillBackground(false);
    setMinimumSize(64, 64);
    m_subtitleFont.setBold(true);
    m_subtitleFont.setPixelSize(m_subtitleSize);
}

UcodecGLWidget::~UcodecGLWidget()
{
    makeCurrent();
    if (m_textures[0])
        glDeleteTextures(3, m_textures);
    m_vbo.destroy();
    delete m_program;
    m_program = nullptr;
    doneCurrent();
}

void UcodecGLWidget::setFrame(const media::VideoFrame &frame)
{
    if (!frame.isValid())
        return;
    m_frame = frame;
    m_dirty = true;
    if (m_videoSize.isEmpty())
        m_videoSize = QSize(frame.width, frame.height);
    update();
}

void UcodecGLWidget::clearFrame()
{
    m_frame = media::VideoFrame();
    m_dirty = false;
    update();
}

void UcodecGLWidget::setVideoSize(const QSize &size)
{
    if (size.isValid() && size != m_videoSize) {
        m_videoSize = size;
        update();
    }
}

void UcodecGLWidget::setAspectRatio(double ratio)
{
    m_aspect = ratio > 0.01 ? ratio : 0.0;
    update();
}

void UcodecGLWidget::setRotation(int rotation)
{
    m_rotation = ((rotation % 360) + 360) % 360;
    if (m_rotation % 90 != 0)
        m_rotation = 0;
    update();
}

void UcodecGLWidget::setRoundedClip(bool rounded)
{
    m_rounded = rounded;
    update();
}

void UcodecGLWidget::setSubtitleCues(const QVector<media::SubtitleCue> &cues)
{
    if (m_subtitleCues == cues)
        return;
    m_subtitleCues = cues;
    update();
}

void UcodecGLWidget::setSubtitleImage(const QImage &image)
{
    if (image.isNull() && m_subtitleImage.isNull())
        return;
    const qint64 key = image.isNull() ? 0 : image.cacheKey();
    if (!image.isNull() && key == m_subtitleImageKey)
        return;
    m_subtitleImage = image;
    m_subtitleImageKey = key;
    update();
}

void UcodecGLWidget::setSubtitleStyle(const QString &fontFamily, int pixelSize,
                                      const QColor &color)
{
    if (!fontFamily.isEmpty())
        m_subtitleFont.setFamily(fontFamily);
    m_subtitleSize = qBound(8, pixelSize, 200);
    m_subtitleFont.setPixelSize(m_subtitleSize);
    m_subtitleColor = color;
    update();
}

void UcodecGLWidget::initializeGL()
{
    initializeOpenGLFunctions();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glGenTextures(3, m_textures);
    m_texWidth = m_texHeight = 0;
    m_texChromaWidth = m_texChromaHeight = 0;
    m_texBgra = false;
    for (GLuint tex : m_textures) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    m_program = new QOpenGLShaderProgram(this);
    m_program->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader);
    m_program->addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader);
    m_program->bindAttributeLocation("position", 0);
    m_program->bindAttributeLocation("vTexCoord", 1);
    m_program->link();

    static const GLfloat verts[] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    m_vbo.create();
    m_vbo.bind();
    m_vbo.allocate(verts, sizeof(verts));
    m_vbo.release();
}

void UcodecGLWidget::resizeGL(int w, int h)
{
    Q_UNUSED(w)
    Q_UNUSED(h)
}

void UcodecGLWidget::uploadFrame()
{
    if (!m_frame.isValid())
        return;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    const bool bgra = m_frame.format == UCODEC_FMT_BGRA;
    const bool sizeChanged = bgra != m_texBgra ||
                             m_texWidth != m_frame.width ||
                             m_texHeight != m_frame.height ||
                             (!bgra && (m_texChromaWidth != m_frame.chromaWidth ||
                                        m_texChromaHeight != m_frame.chromaHeight));

    if (bgra) {
        glBindTexture(GL_TEXTURE_2D, m_textures[0]);
        if (sizeChanged) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_frame.width, m_frame.height, 0,
                         GL_BGRA, GL_UNSIGNED_BYTE, m_frame.y.constData());
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, m_frame.width, m_frame.height,
                            GL_BGRA, GL_UNSIGNED_BYTE, m_frame.y.constData());
        }
    } else {
        glBindTexture(GL_TEXTURE_2D, m_textures[0]);
        if (sizeChanged) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, m_frame.width, m_frame.height, 0,
                         GL_LUMINANCE, GL_UNSIGNED_BYTE, m_frame.y.constData());
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, m_frame.width, m_frame.height,
                            GL_LUMINANCE, GL_UNSIGNED_BYTE, m_frame.y.constData());
        }
        glBindTexture(GL_TEXTURE_2D, m_textures[1]);
        if (sizeChanged) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, m_frame.chromaWidth,
                         m_frame.chromaHeight, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                         m_frame.u.constData());
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, m_frame.chromaWidth,
                            m_frame.chromaHeight, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                            m_frame.u.constData());
        }
        glBindTexture(GL_TEXTURE_2D, m_textures[2]);
        if (sizeChanged) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, m_frame.chromaWidth,
                         m_frame.chromaHeight, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                         m_frame.v.constData());
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, m_frame.chromaWidth,
                            m_frame.chromaHeight, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                            m_frame.v.constData());
        }
    }

    m_texBgra = bgra;
    m_texWidth = m_frame.width;
    m_texHeight = m_frame.height;
    m_texChromaWidth = bgra ? 0 : m_frame.chromaWidth;
    m_texChromaHeight = bgra ? 0 : m_frame.chromaHeight;
    m_dirty = false;
}

QRectF UcodecGLWidget::videoRect() const
{
    QSizeF src;
    if (m_videoSize.isValid())
        src = QSizeF(m_videoSize);
    else if (m_frame.isValid())
        src = QSizeF(m_frame.width, m_frame.height);
    if (src.isEmpty() || width() <= 0 || height() <= 0)
        return QRectF(0, 0, width(), height());

    // m_videoSize is the display size (already transposed by the backend for
    // 90/270 degree rotation); the shader performs the pixel rotation.
    const double ar = m_aspect > 0.01 ? m_aspect : src.width() / src.height();
    const double widgetAr = double(width()) / double(height());
    if (ar > widgetAr) {
        const double h = double(width()) / ar;
        return QRectF(0.0, (double(height()) - h) / 2.0, double(width()), h);
    }
    const double w = double(height()) * ar;
    return QRectF((double(width()) - w) / 2.0, 0.0, w, double(height()));
}

void UcodecGLWidget::drawVideo()
{
    if (!m_program || !m_program->isLinked())
        return;
    if (m_dirty)
        uploadFrame();

    const qreal dpr = devicePixelRatioF();
    const QRectF rect = videoRect();
    glViewport(int(rect.x() * dpr), int((height() - rect.bottom()) * dpr),
               int(rect.width() * dpr), int(rect.height() * dpr));

    m_program->bind();
    m_vbo.bind();
    m_program->enableAttributeArray(0);
    m_program->enableAttributeArray(1);
    m_program->setAttributeBuffer(0, GL_FLOAT, 0, 2, 4 * sizeof(GLfloat));
    m_program->setAttributeBuffer(1, GL_FLOAT, 2 * sizeof(GLfloat), 2, 4 * sizeof(GLfloat));

    float texX[2] = {1.0f, 0.0f};
    float texY[2] = {0.0f, 1.0f};
    switch (m_rotation) {
    case 90:
        texX[0] = 0.0f; texX[1] = 1.0f;
        texY[0] = -1.0f; texY[1] = 0.0f;
        break;
    case 180:
        texX[0] = -1.0f; texX[1] = 0.0f;
        texY[0] = 0.0f; texY[1] = -1.0f;
        break;
    case 270:
        texX[0] = 0.0f; texX[1] = -1.0f;
        texY[0] = 1.0f; texY[1] = 0.0f;
        break;
    default:
        break;
    }
    m_program->setUniformValue("uTexX", QVector2D(texX[0], texX[1]));
    m_program->setUniformValue("uTexY", QVector2D(texY[0], texY[1]));

    const bool bgra = m_frame.format == UCODEC_FMT_BGRA;
    m_program->setUniformValue("uFormat", bgra ? 1 : 0);
    const bool limited = !m_frame.fullRange;
    m_program->setUniformValue("uYBlack", limited ? 16.0f / 255.0f : 0.0f);
    m_program->setUniformValue("uYScale", limited ? 1.164f : 1.0f);
    m_program->setUniformValue("uUVScale", limited ? 1.138f : 1.0f);

    float kr = 0.299f, kb = 0.114f;
    if (m_frame.color == media::ColorSpace::BT709) {
        kr = 0.2126f;
        kb = 0.0722f;
    } else if (m_frame.color == media::ColorSpace::BT2020) {
        kr = 0.2627f;
        kb = 0.0593f;
    }
    const float kg = 1.0f - kr - kb;
    const float rv = 2.0f * (1.0f - kr);
    const float bu = 2.0f * (1.0f - kb);
    const float gu = -2.0f * kb * (1.0f - kb) / kg;
    const float gv = -2.0f * kr * (1.0f - kr) / kg;
    m_program->setUniformValue("uCoeffR", QVector3D(1.0f, 0.0f, rv));
    m_program->setUniformValue("uCoeffG", QVector3D(1.0f, gu, gv));
    m_program->setUniformValue("uCoeffB", QVector3D(1.0f, bu, 0.0f));

    const float radius = m_rounded ? float(12.0 * dpr) : 0.0f;
    m_program->setUniformValue("uRectOrigin",
                               QVector2D(float(rect.x() * dpr),
                                         float((height() - rect.bottom()) * dpr)));
    m_program->setUniformValue("uRectSize",
                               QVector2D(float(rect.width() * dpr),
                                         float(rect.height() * dpr)));
    m_program->setUniformValue("uRadius", radius);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_textures[0]);
    m_program->setUniformValue("texY", 0);
    if (!bgra) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_textures[1]);
        m_program->setUniformValue("texU", 1);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, m_textures[2]);
        m_program->setUniformValue("texV", 2);
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    m_vbo.release();
    m_program->release();
}

void UcodecGLWidget::drawSubtitle()
{
    if (m_subtitleCues.isEmpty() && m_subtitleImage.isNull())
        return;
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    // Subtitle coordinates refer to the video frame, not to the widget with
    // its letterbox bars, so paint inside the displayed video rect.
    const QRectF video = videoRect();
    if (video.width() <= 0.0 || video.height() <= 0.0)
        return;
    painter.translate(video.topLeft());
    painter.setClipRect(QRectF(QPointF(0.0, 0.0), video.size()));

    if (!m_subtitleImage.isNull()) {
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.drawImage(QRectF(QPointF(0.0, 0.0), video.size()),
                          m_subtitleImage);
        return;
    }

    const QSize canvas(qRound(video.width()), qRound(video.height()));
    QFont font = m_subtitleFont;
    font.setPixelSize(m_subtitleSize);
    for (const media::SubtitleCue &cue : m_subtitleCues)
        paintCue(painter, cue, canvas, font, m_subtitleColor);
}

namespace {

QPainterPath assDrawingPath(const QString &commands, int scale)
{
    QPainterPath path;
    const double scaleValue = scale > 0 ? scale : 1.0;
    enum Command { NoCommand, MoveCommand, LineCommand, BezierCommand };
    Command command = NoCommand;
    QVector<double> values;

    auto flush = [&]() {
        switch (command) {
        case MoveCommand:
        case LineCommand:
            for (int i = 0; i + 1 < values.size(); i += 2) {
                if (command == MoveCommand && i == 0)
                    path.moveTo(values.at(i), values.at(i + 1));
                else
                    path.lineTo(values.at(i), values.at(i + 1));
            }
            break;
        case BezierCommand:
            for (int i = 0; i + 5 < values.size(); i += 6)
                path.cubicTo(values.at(i), values.at(i + 1),
                             values.at(i + 2), values.at(i + 3),
                             values.at(i + 4), values.at(i + 5));
            break;
        default:
            break;
        }
        values.clear();
    };

    int i = 0;
    while (i < commands.size()) {
        const QChar c = commands.at(i);
        if (c.isLetter()) {
            flush();
            switch (c.toLower().unicode()) {
            case 'm':
            case 'n':
                command = MoveCommand;
                break;
            case 'l':
                command = LineCommand;
                break;
            case 'b':
                command = BezierCommand;
                break;
            default:
                command = NoCommand;
                break;
            }
            ++i;
        } else if (c.isDigit() || c == QLatin1Char('-') ||
                   c == QLatin1Char('+') || c == QLatin1Char('.')) {
            const int start = i;
            if (c == QLatin1Char('-') || c == QLatin1Char('+'))
                ++i;
            while (i < commands.size() &&
                   (commands.at(i).isDigit() || commands.at(i) == QLatin1Char('.')))
                ++i;
            bool ok = false;
            const double value = commands.mid(start, i - start).toDouble(&ok);
            if (ok)
                values.append(value * scaleValue);
        } else {
            ++i;
        }
    }
    flush();
    return path;
}

QPainterPath assDrawingPath(const media::SubtitleDrawing &drawing)
{
    return assDrawingPath(drawing.commands, drawing.scale);
}

void applySubtitleClip(QPainter &painter, const QSize &canvas,
                       const media::SubtitleLayout &layout,
                       double scaleX, double scaleY)
{
    if (!layout.clip.enabled || scaleX <= 0.0 || scaleY <= 0.0)
        return;
    if (!layout.clip.path.isEmpty()) {
        QPainterPath path = assDrawingPath(layout.clip.path, layout.clip.pathScale);
        if (path.isEmpty())
            return;
        path = QTransform::fromScale(scaleX, scaleY).map(path);
        if (layout.clip.inverse) {
            QPainterPath full;
            full.addRect(QRectF(0, 0, canvas.width(), canvas.height()));
            painter.setClipPath(full.subtracted(path), Qt::IntersectClip);
        } else {
            painter.setClipPath(path, Qt::IntersectClip);
        }
        return;
    }
    const QRectF clipRect(layout.clip.x1 * scaleX,
                          layout.clip.y1 * scaleY,
                          (layout.clip.x2 - layout.clip.x1) * scaleX,
                          (layout.clip.y2 - layout.clip.y1) * scaleY);
    if (layout.clip.inverse) {
        QRegion region(0, 0, canvas.width(), canvas.height());
        region = region.subtracted(QRegion(clipRect.toAlignedRect()));
        painter.setClipRegion(region, Qt::IntersectClip);
    } else {
        painter.setClipRect(clipRect, Qt::IntersectClip);
    }
}

void paintDrawing(QPainter &painter, const media::SubtitleDrawing &drawing,
                  const QSize &canvas, int alignment,
                  const QColor &defaultColor,
                  const media::SubtitleLayout &layout)
{
    if (drawing.isEmpty() || !canvas.isValid() || layout.opacity <= 0)
        return;

    QPainterPath path = assDrawingPath(drawing);
    if (path.isEmpty())
        return;

    const double scaleX = layout.playResX > 0
            ? double(canvas.width()) / double(layout.playResX) : 1.0;
    const double scaleY = layout.playResY > 0
            ? double(canvas.height()) / double(layout.playResY) : 1.0;

    painter.save();
    painter.setOpacity(layout.opacity / 255.0);
    applySubtitleClip(painter, canvas, layout, scaleX, scaleY);

    path = QTransform::fromScale(scaleX, scaleY).map(path);
    const QRectF bounds = path.boundingRect();

    const int alignV = (alignment - 1) / 3; // 0 bottom, 1 middle, 2 top
    const int alignH = (alignment - 1) % 3; // 0 left, 1 center, 2 right
    int marginL = qMax(12, int(canvas.width() * 0.04));
    int marginR = marginL;
    int marginV = qMax(12, int(canvas.height() * 0.04));
    if (layout.marginL > 0)
        marginL = qRound(double(layout.marginL) * scaleX);
    if (layout.marginR > 0)
        marginR = qRound(double(layout.marginR) * scaleX);
    if (layout.marginV > 0)
        marginV = qRound(double(layout.marginV) * scaleY);
    marginL = qMin(marginL, canvas.width() / 3);
    marginR = qMin(marginR, canvas.width() / 3);
    marginV = qMin(marginV, canvas.height() / 2);

    double x = 0.0;
    double y = 0.0;
    if (layout.hasPosition) {
        const double anchorX = layout.posX * scaleX;
        const double anchorY = layout.posY * scaleY;
        if (alignH == 0)
            x = anchorX;
        else if (alignH == 2)
            x = anchorX - bounds.width();
        else
            x = anchorX - bounds.width() / 2.0;
        if (alignV == 0)
            y = anchorY - bounds.height();
        else if (alignV == 1)
            y = anchorY - bounds.height() / 2.0;
        else
            y = anchorY;
    } else {
        if (alignH == 0)
            x = marginL;
        else if (alignH == 2)
            x = canvas.width() - marginR - bounds.width();
        else
            x = (canvas.width() - bounds.width()) / 2.0;
        if (alignV == 0)
            y = canvas.height() - marginV - bounds.height();
        else if (alignV == 1)
            y = (canvas.height() - bounds.height()) / 2.0;
        else
            y = marginV;
    }
    path.translate(x - bounds.x(), y - bounds.y());

    const double border = layout.borderWidth >= 0 ? layout.borderWidth : 2.0;
    if (border <= 0.0) {
        painter.setPen(Qt::NoPen);
    } else {
        QPen pen(QColor(0, 0, 0, 220));
        pen.setWidthF(qMax(1.0, border * scaleY));
        painter.setPen(pen);
    }
    QColor fill = drawing.hasColor
            ? QColor::fromRgb(QRgb(drawing.color | 0xFF000000u))
            : defaultColor;
    fill.setAlpha(qBound(0, drawing.alpha, 255));
    painter.setBrush(fill);
    painter.drawPath(path);
    painter.restore();
}

} // namespace

void UcodecGLWidget::paintSubtitle(QPainter &painter, const media::SubtitleCue &cue,
                                   const QSize &canvas, const QFont &font,
                                   const QColor &defaultColor)
{
    const QString &text = cue.text;
    const QVector<media::SubtitleStyleRun> &runs = cue.runs;
    const media::SubtitleLayout &layout = cue.layout;
    const int alignment = cue.alignment;
    if (text.isEmpty() || !canvas.isValid() || layout.opacity <= 0)
        return;

    painter.save();
    painter.setOpacity(layout.opacity / 255.0);

    const double scaleX = layout.playResX > 0
            ? double(canvas.width()) / double(layout.playResX) : 0.0;
    const double scaleY = layout.playResY > 0
            ? double(canvas.height()) / double(layout.playResY) : 0.0;

    applySubtitleClip(painter, canvas, layout, scaleX, scaleY);

    QColor secondaryColor = cue.hasSecondaryColor
            ? QColor::fromRgb(QRgb(cue.secondaryColor | 0xFF000000u))
            : defaultColor;
    auto karaokeAt = [&](int position) -> const media::SubtitleKaraoke * {
        for (const media::SubtitleKaraoke &syllable : cue.karaoke) {
            if (position >= syllable.start &&
                position < syllable.start + syllable.length) {
                return &syllable;
            }
        }
        return nullptr;
    };
    // Style values at a character position with any active \t animations
    // applied. Completed transitions contribute their target values.
    auto effectiveStyle = [&](const media::SubtitleStyleRun *run,
                              int position) {
        media::SubtitleStyleRun result;
        if (run) {
            result = *run;
        } else {
            result.alpha = layout.alpha;
            result.borderWidth = -1.0;
            result.shadowX = -1.0;
            result.shadowY = -1.0;
            result.scaleX = 100.0;
            result.scaleY = 100.0;
            result.rotation = 0.0;
            result.spacing = 0.0;
            result.fontSize = 0;
            result.outlineAlpha = 220;
            result.shadowAlpha = 160;
        }
        auto mix = [](double from, double to, double fraction) {
            return from + (to - from) * fraction;
        };
        auto mixColor = [&](quint32 from, quint32 to, double fraction) {
            const int r = qRound(mix(double((from >> 16) & 0xFF),
                                     double((to >> 16) & 0xFF), fraction));
            const int g = qRound(mix(double((from >> 8) & 0xFF),
                                     double((to >> 8) & 0xFF), fraction));
            const int b = qRound(mix(double(from & 0xFF),
                                     double(to & 0xFF), fraction));
            return quint32((r << 16) | (g << 8) | b);
        };
        const qint64 elapsed = layout.elapsedMs;
        for (const media::SubtitleTransition &transition : cue.transitions) {
            if (transition.start > position || elapsed <= transition.startMs)
                continue;
            double fraction = 1.0;
            if (transition.endMs > transition.startMs &&
                elapsed < transition.endMs) {
                fraction = double(elapsed - transition.startMs) /
                           double(transition.endMs - transition.startMs);
            }
            if (transition.hasAlpha) {
                result.alpha = qRound(mix(result.alpha, transition.alpha,
                                          fraction));
            }
            if (transition.hasColor) {
                const quint32 base = result.hasColor
                        ? result.color : (defaultColor.rgb() & 0xFFFFFFu);
                result.color = mixColor(base, transition.color, fraction);
                result.hasColor = true;
            }
            if (transition.hasOutlineColor) {
                const quint32 base = result.hasOutlineColor
                        ? result.outlineColor : 0u;
                result.outlineColor = mixColor(base, transition.outlineColor,
                                               fraction);
                result.hasOutlineColor = true;
            }
            if (transition.hasShadowColor) {
                const quint32 base = result.hasShadowColor
                        ? result.shadowColor : 0u;
                result.shadowColor = mixColor(base, transition.shadowColor,
                                              fraction);
                result.hasShadowColor = true;
            }
            if (transition.hasFontSize) {
                const double base = result.fontSize > 0
                        ? result.fontSize : layout.fontSize;
                result.fontSize = qRound(mix(base, transition.fontSize,
                                             fraction));
            }
            if (transition.hasScaleX)
                result.scaleX = mix(result.scaleX, transition.scaleX, fraction);
            if (transition.hasScaleY)
                result.scaleY = mix(result.scaleY, transition.scaleY, fraction);
            if (transition.hasRotation) {
                result.rotation = mix(result.rotation, transition.rotation,
                                      fraction);
            }
        }
        return result;
    };

    QFont baseFont = font;
    if (!layout.fontFamily.isEmpty())
        baseFont.setFamily(layout.fontFamily);
    if (layout.fontSize > 0 && scaleY > 0.0)
        baseFont.setPixelSize(qMax(8, qRound(double(layout.fontSize) * scaleY)));
    const QFontMetrics baseMetrics(baseFont);

    auto styledFont = [&](const media::SubtitleStyleRun *run) {
        QFont styled = baseFont;
        if (run) {
            styled.setBold(run->bold);
            styled.setItalic(run->italic);
            if (!run->fontFamily.isEmpty())
                styled.setFamily(run->fontFamily);
            if (run->fontSize > 0 && scaleY > 0.0)
                styled.setPixelSize(qMax(8, qRound(double(run->fontSize) * scaleY)));
            if (run->spacing != 0.0 && scaleX > 0.0) {
                styled.setLetterSpacing(QFont::AbsoluteSpacing,
                                        run->spacing * scaleX);
            }
        }
        return styled;
    };
    auto runScaleX = [](const media::SubtitleStyleRun *run) {
        return run && run->scaleX != 0.0 ? run->scaleX / 100.0 : 1.0;
    };
    auto rangeWidth = [&](int start, int end) {
        if (start >= end)
            return 0;
        int total = 0;
        int cursor = start;
        for (const media::SubtitleStyleRun &run : runs) {
            const int runEnd = run.start + run.length;
            const int from = qMax(start, run.start);
            const int to = qMin(end, runEnd);
            if (to <= from)
                continue;
            if (from > cursor)
                total += baseMetrics.horizontalAdvance(text.mid(cursor, from - cursor));
            const media::SubtitleStyleRun effective =
                    effectiveStyle(&run, from);
            total += qRound(QFontMetrics(styledFont(&effective))
                                    .horizontalAdvance(text.mid(from, to - from)) *
                            runScaleX(&effective));
            cursor = to;
        }
        if (cursor < end)
            total += baseMetrics.horizontalAdvance(text.mid(cursor, end - cursor));
        return total;
    };

    int marginL = qMax(12, int(canvas.width() * 0.04));
    int marginR = marginL;
    int marginV = qMax(12, int(canvas.height() * 0.04));
    if (layout.marginL > 0 && scaleX > 0.0)
        marginL = qRound(double(layout.marginL) * scaleX);
    if (layout.marginR > 0 && scaleX > 0.0)
        marginR = qRound(double(layout.marginR) * scaleX);
    if (layout.marginV > 0 && scaleY > 0.0)
        marginV = qRound(double(layout.marginV) * scaleY);
    marginL = qMin(marginL, canvas.width() / 3);
    marginR = qMin(marginR, canvas.width() / 3);
    marginV = qMin(marginV, canvas.height() / 2);

    // \pos subtitles can sit anywhere; only keep a small wrap margin.
    const int wrapL = layout.hasPosition ? int(canvas.width() * 0.05) : marginL;
    const int wrapR = layout.hasPosition ? int(canvas.width() * 0.05) : marginR;
    const int maxWidth = qMax(1, canvas.width() - wrapL - wrapR);

    // Wrap by character so CJK text and styled runs are preserved; Latin text
    // prefers the last space on the line.
    struct Line {
        int start;
        int end;
    };
    QVector<Line> lines;
    int paragraphStart = 0;
    while (paragraphStart <= text.size()) {
        int paragraphEnd = text.indexOf(QLatin1Char('\n'), paragraphStart);
        if (paragraphEnd < 0)
            paragraphEnd = text.size();
        if (paragraphEnd == paragraphStart) {
            lines.append({paragraphStart, paragraphStart});
        } else {
            int lineStart = paragraphStart;
            int lastSpace = -1;
            int pos = paragraphStart;
            while (pos < paragraphEnd) {
                if (rangeWidth(lineStart, pos + 1) > maxWidth && pos > lineStart) {
                    if (lastSpace > lineStart) {
                        lines.append({lineStart, lastSpace});
                        lineStart = lastSpace + 1;
                        while (lineStart < paragraphEnd &&
                               text.at(lineStart) == QLatin1Char(' '))
                            ++lineStart;
                        lastSpace = -1;
                        pos = lineStart;
                        continue;
                    }
                    lines.append({lineStart, pos});
                    lineStart = pos;
                    lastSpace = -1;
                    continue;
                }
                if (text.at(pos) == QLatin1Char(' '))
                    lastSpace = pos;
                ++pos;
            }
            int lineEnd = paragraphEnd;
            while (lineEnd > lineStart &&
                   text.at(lineEnd - 1) == QLatin1Char(' '))
                --lineEnd;
            lines.append({lineStart, lineEnd});
        }
        if (paragraphEnd >= text.size())
            break;
        paragraphStart = paragraphEnd + 1;
    }
    if (lines.isEmpty()) {
        painter.restore();
        return;
    }

    struct LineMetrics {
        int ascent = 0;
        int height = 0;
    };
    QVector<LineMetrics> lineMetrics;
    lineMetrics.reserve(lines.size());
    int totalHeight = 0;
    for (const Line &line : lines) {
        LineMetrics metrics;
        metrics.ascent = baseMetrics.ascent();
        metrics.height = baseMetrics.lineSpacing();
        for (const media::SubtitleStyleRun &run : runs) {
            const int from = qMax(line.start, run.start);
            const int to = qMin(line.end, run.start + run.length);
            if (to <= from)
                continue;
            const media::SubtitleStyleRun effective =
                    effectiveStyle(&run, from);
            const QFontMetrics fm(styledFont(&effective));
            const double sy = effective.scaleY != 0.0
                    ? qAbs(effective.scaleY / 100.0) : 1.0;
            metrics.ascent = qMax(metrics.ascent, qRound(fm.ascent() * sy));
            metrics.height = qMax(metrics.height, qRound(fm.lineSpacing() * sy));
        }
        lineMetrics.append(metrics);
        totalHeight += metrics.height;
    }

    const int alignV = (alignment - 1) / 3; // 0 bottom, 1 middle, 2 top
    const int alignH = (alignment - 1) % 3; // 0 left, 1 center, 2 right
    int anchorX = 0;
    int anchorY = 0;
    int boxTop = 0;
    if (layout.hasPosition && layout.playResX > 0 && layout.playResY > 0) {
        anchorX = qRound(layout.posX * double(canvas.width()) / layout.playResX);
        anchorY = qRound(layout.posY * double(canvas.height()) / layout.playResY);
        if (alignV == 0)
            boxTop = anchorY - totalHeight;
        else if (alignV == 1)
            boxTop = anchorY - totalHeight / 2;
        else
            boxTop = anchorY;
    } else {
        if (alignV == 0)
            boxTop = canvas.height() - marginV - totalHeight;
        else if (alignV == 1)
            boxTop = (canvas.height() - totalHeight) / 2;
        else
            boxTop = marginV;
    }

    int lineTop = boxTop;
    for (int i = 0; i < lines.size(); ++i) {
        const Line &line = lines[i];
        const LineMetrics metrics = lineMetrics.at(i);
        const int y = lineTop + metrics.ascent;
        lineTop += metrics.height;
        if (line.end <= line.start)
            continue;
        const int lineWidth = rangeWidth(line.start, line.end);
        int x = 0;
        if (layout.hasPosition) {
            if (alignH == 0)
                x = anchorX;
            else if (alignH == 2)
                x = anchorX - lineWidth;
            else
                x = anchorX - lineWidth / 2;
        } else if (alignH == 0) {
            x = marginL;
        } else if (alignH == 2) {
            x = canvas.width() - marginR - lineWidth;
        } else {
            x = (canvas.width() - lineWidth) / 2;
        }

        // BorderStyle 3 draws an opaque box behind each line instead of an
        // outline around the glyphs.
        const bool boxMode = layout.borderStyle == 3;
        if (boxMode && lineWidth > 0) {
            QColor boxColor(0, 0, 0, 128);
            if (layout.hasBackColor) {
                boxColor = QColor::fromRgb(QRgb(layout.backColor | 0xFF000000u));
                boxColor.setAlpha(qBound(0, layout.backAlpha, 255));
            }
            const double pad = layout.borderWidth >= 0
                    ? layout.borderWidth * scaleY : 2.0 * scaleY;
            const int padPx = qMax(0, qRound(pad));
            painter.fillRect(QRectF(x - padPx,
                                    y - metrics.ascent - padPx,
                                    lineWidth + 2 * padPx,
                                    metrics.height + 2 * padPx),
                             boxColor);
        }

        // Rotation uses the alignment anchor as pivot so a rotated line stays
        // centered on its \pos point instead of shearing around each run.
        const double pivotX = layout.hasPosition ? double(anchorX)
                : (alignH == 0 ? double(x)
                               : alignH == 2 ? double(x + lineWidth)
                                             : x + lineWidth / 2.0);
        const double pivotY = layout.hasPosition ? double(anchorY)
                : double(y - metrics.ascent / 2);

        int cursor = line.start;
        auto drawRange = [&](int from, int to, const media::SubtitleStyleRun *run,
                             const media::SubtitleKaraoke *syllable) {
            if (to <= from)
                return;
            const QFont drawFont = styledFont(run);
            const int textAlpha = qBound(0, run ? run->alpha : layout.alpha, 255);
            QColor color = run && run->hasColor
                    ? QColor::fromRgb(QRgb(run->color | 0xFF000000u))
                    : defaultColor;
            color.setAlpha(textAlpha);
            double fill = -1.0;
            if (syllable) {
                const qint64 elapsed = layout.elapsedMs;
                if (elapsed < syllable->startMs) {
                    // Unsung syllable: secondary colour.
                    color = secondaryColor;
                    color.setAlpha(textAlpha);
                } else if (syllable->fill && syllable->durationMs > 0 &&
                           elapsed < qint64(syllable->startMs) + syllable->durationMs) {
                    fill = double(elapsed - syllable->startMs) /
                           double(syllable->durationMs);
                }
            }
            const double border = run && run->borderWidth >= 0
                    ? run->borderWidth : layout.borderWidth;
            double shadowX = run && run->shadowX >= 0 ? run->shadowX : layout.shadowX;
            double shadowY = run && run->shadowY >= 0 ? run->shadowY : layout.shadowY;
            if (shadowX < 0.0)
                shadowX = 0.0;
            if (shadowY < 0.0)
                shadowY = 0.0;

            const QString part = text.mid(from, to - from);
            const double glyphScaleX = runScaleX(run);
            const double glyphScaleY = run && run->scaleY != 0.0
                    ? run->scaleY / 100.0 : 1.0;
            const double rotation = run ? run->rotation : 0.0;
            // Rotate the run origin around the line anchor, then rotate the
            // glyphs around that new origin.
            const double radians = rotation * 3.14159265358979323846 / 180.0;
            const double cosA = std::cos(radians);
            const double sinA = std::sin(radians);
            const double dx = x - pivotX;
            const double dy = y - pivotY;
            const double rotatedX = pivotX + dx * cosA - dy * sinA;
            const double rotatedY = pivotY + dx * sinA + dy * cosA;
            QTransform glyphTransform;
            glyphTransform.translate(rotatedX, rotatedY);
            glyphTransform.rotate(rotation);
            glyphTransform.scale(glyphScaleX, glyphScaleY);
            glyphTransform.translate(-rotatedX, -rotatedY);
            QPainterPath path;
            path.addText(QPointF(rotatedX, rotatedY), drawFont, part);
            if (!glyphTransform.isIdentity())
                path = glyphTransform.map(path);
            if (!boxMode && (shadowX > 0.0 || shadowY > 0.0)) {
                QColor shadowColor(0, 0, 0, 160);
                if (run && run->hasShadowColor) {
                    shadowColor = QColor::fromRgb(
                            QRgb(run->shadowColor | 0xFF000000u));
                    shadowColor.setAlpha(qBound(0, run->shadowAlpha, 255));
                }
                QPainterPath shadowPath;
                shadowPath.addText(QPointF(rotatedX + shadowX * scaleX,
                                           rotatedY + shadowY * scaleY),
                                   drawFont, part);
                if (!glyphTransform.isIdentity())
                    shadowPath = glyphTransform.map(shadowPath);
                painter.fillPath(shadowPath, shadowColor);
            }
            if (!boxMode && (border < 0.0 || border > 0.0)) {
                QColor outlineColor(0, 0, 0, 220);
                if (run && run->hasOutlineColor) {
                    outlineColor = QColor::fromRgb(
                            QRgb(run->outlineColor | 0xFF000000u));
                    outlineColor.setAlpha(qBound(0, run->outlineAlpha, 255));
                }
                QPen pen(outlineColor);
                pen.setWidthF(border >= 0.0
                              ? qMax(0.0, border * scaleY)
                              : qMax(2.0, drawFont.pixelSize() / 12.0));
                if (pen.widthF() > 0.0)
                    painter.strokePath(path, pen);
            }
            if (fill >= 0.0 && fill < 1.0) {
                // \kf: keep the unsung part in the secondary colour and fill
                // the sung fraction with the primary colour.
                QColor unsung = secondaryColor;
                unsung.setAlpha(textAlpha);
                painter.fillPath(path, QBrush(unsung));
                const QRectF bounds = path.boundingRect();
                painter.save();
                painter.setClipRect(QRectF(bounds.left(), bounds.top(),
                                           bounds.width() * fill, bounds.height()),
                                    Qt::IntersectClip);
                painter.fillPath(path, QBrush(color));
                painter.restore();
            } else {
                painter.fillPath(path, QBrush(color));
            }
            x += qRound(QFontMetrics(drawFont).horizontalAdvance(part) * glyphScaleX);
        };
        // Karaoke syllables can be shorter than style runs, so split each
        // styled range at syllable boundaries.
        auto drawSegments = [&](int from, int to, const media::SubtitleStyleRun *run) {
            int position = from;
            while (position < to) {
                const media::SubtitleKaraoke *syllable = karaokeAt(position);
                int end = to;
                if (syllable) {
                    end = qMin(to, syllable->start + syllable->length);
                } else {
                    for (const media::SubtitleKaraoke &candidate : cue.karaoke) {
                        if (candidate.start > position) {
                            end = qMin(end, candidate.start);
                            break;
                        }
                    }
                }
                for (const media::SubtitleTransition &transition : cue.transitions) {
                    if (transition.start > position)
                        end = qMin(end, transition.start);
                }
                if (end <= position)
                    end = position + 1;
                const media::SubtitleStyleRun effective =
                        effectiveStyle(run, position);
                drawRange(position, end, &effective, syllable);
                position = end;
            }
        };

        for (const media::SubtitleStyleRun &run : runs) {
            const int runEnd = run.start + run.length;
            const int from = qMax(line.start, run.start);
            const int to = qMin(line.end, runEnd);
            if (to <= from)
                continue;
            if (from > cursor)
                drawSegments(cursor, from, nullptr);
            drawSegments(from, to, &run);
            cursor = to;
        }
        if (cursor < line.end)
            drawSegments(cursor, line.end, nullptr);
    }
    painter.restore();
}

void UcodecGLWidget::paintCue(QPainter &painter, const media::SubtitleCue &cue,
                              const QSize &canvas, const QFont &font,
                              const QColor &defaultColor)
{
    if (!cue.drawing.isEmpty())
        paintDrawing(painter, cue.drawing, canvas, cue.alignment,
                     defaultColor, cue.layout);
    if (!cue.text.isEmpty())
        paintSubtitle(painter, cue, canvas, font, defaultColor);
}

void UcodecGLWidget::paintGL()
{
    glClearColor(0.0f, 0.0f, 0.0f, m_rounded ? 0.0f : 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (m_frame.isValid())
        drawVideo();
    const qreal dpr = devicePixelRatioF();
    glViewport(0, 0, int(width() * dpr), int(height() * dpr));
    drawSubtitle();
}

QImage UcodecGLWidget::takeImage() const
{
    if (m_frame.isValid())
        return media::videoFrameToImage(m_frame, m_rotation);
    return QImage();
}

} // namespace dmr
