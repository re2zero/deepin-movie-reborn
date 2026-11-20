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

void UcodecGLWidget::setSubtitleText(const QString &text, int alignment)
{
    if (m_subtitleText == text && m_subtitleAlignment == alignment)
        return;
    m_subtitleText = text;
    m_subtitleAlignment = alignment;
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
    if (m_frame.format == UCODEC_FMT_BGRA) {
        glBindTexture(GL_TEXTURE_2D, m_textures[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_frame.width, m_frame.height, 0,
                     GL_BGRA, GL_UNSIGNED_BYTE, m_frame.y.constData());
    } else {
        glBindTexture(GL_TEXTURE_2D, m_textures[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, m_frame.width, m_frame.height, 0,
                     GL_LUMINANCE, GL_UNSIGNED_BYTE, m_frame.y.constData());
        glBindTexture(GL_TEXTURE_2D, m_textures[1]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, m_frame.chromaWidth,
                     m_frame.chromaHeight, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                     m_frame.u.constData());
        glBindTexture(GL_TEXTURE_2D, m_textures[2]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, m_frame.chromaWidth,
                     m_frame.chromaHeight, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                     m_frame.v.constData());
    }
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
    if (m_subtitleText.isEmpty())
        return;
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    QFont font = m_subtitleFont;
    font.setPixelSize(m_subtitleSize);
    const QFontMetrics fm(font);
    const int maxWidth = int(width() * 0.9);
    QStringList lines;
    const QStringList paragraphs = m_subtitleText.split(QLatin1Char('\n'));
    for (const QString &paragraph : paragraphs) {
        QString current;
        const QStringList words = paragraph.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (words.isEmpty()) {
            lines.append(QString());
            continue;
        }
        for (const QString &word : words) {
            QString candidate = current.isEmpty() ? word : current + QLatin1Char(' ') + word;
            if (fm.horizontalAdvance(candidate) > maxWidth && !current.isEmpty()) {
                lines.append(current);
                current = word;
            } else {
                current = candidate;
            }
        }
        if (!current.isEmpty())
            lines.append(current);
    }
    if (lines.isEmpty())
        return;

    const int lineHeight = fm.lineSpacing();
    const int totalHeight = lineHeight * lines.size();
    const int margin = qMax(12, int(height() * 0.04));
    int baselineY = 0;
    const int alignV = (m_subtitleAlignment - 1) / 3; // 0 bottom, 1 middle, 2 top
    if (alignV == 0)
        baselineY = height() - margin - totalHeight + fm.ascent();
    else if (alignV == 1)
        baselineY = (height() - totalHeight) / 2 + fm.ascent();
    else
        baselineY = margin + fm.ascent();

    const int alignH = (m_subtitleAlignment - 1) % 3; // 0 left, 1 center, 2 right
    QPen outline(QColor(0, 0, 0, 220));
    outline.setWidthF(qMax(2.0, m_subtitleSize / 12.0));
    for (int i = 0; i < lines.size(); ++i) {
        const QString &line = lines[i];
        int x = 0;
        const int lineWidth = fm.horizontalAdvance(line);
        if (alignH == 0)
            x = margin;
        else if (alignH == 2)
            x = width() - margin - lineWidth;
        else
            x = (width() - lineWidth) / 2;
        const int y = baselineY + i * lineHeight;
        QPainterPath path;
        path.addText(QPointF(x, y), font, line);
        painter.strokePath(path, outline);
        painter.fillPath(path, QBrush(m_subtitleColor));
    }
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
