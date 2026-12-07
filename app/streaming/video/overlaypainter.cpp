#include "overlaypainter.h"

#include <QFont>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QPolygonF>
#include <QRectF>
#include <QtMath>

#include <Limelight.h>

#include <cmath>

#include "backend/systemproperties.h"
#include "settings/streamingpreferences.h"

using namespace Overlay;

namespace {

QFont menuFont(qreal pixelSize, QFont::Weight weight)
{
    QFont font = QGuiApplication::font();
    font.setPixelSize(qMax(1, qRound(pixelSize)));
    font.setWeight(weight);
    return font;
}

// Renderers require ARGB8888, which has the same byte layout as QImage's
// non-premultiplied ARGB32 on every platform we support.
SDL_Surface* imageToSurface(const QImage& image)
{
    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, image.width(), image.height(),
                                                          32, SDL_PIXELFORMAT_ARGB8888);
    if (surface == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to allocate overlay surface: %s",
                     SDL_GetError());
        return nullptr;
    }

    for (int y = 0; y < image.height(); y++) {
        SDL_memcpy((uint8_t*)surface->pixels + (y * surface->pitch),
                   image.constScanLine(y),
                   image.width() * 4);
    }

    return surface;
}

// Converts a premultiplied canvas straight into a new surface in a single pass,
// rather than through an intermediate non-premultiplied image.
SDL_Surface* canvasToSurface(const QImage& canvas)
{
    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, canvas.width(), canvas.height(),
                                                          32, SDL_PIXELFORMAT_ARGB8888);
    if (surface == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to allocate overlay surface: %s",
                     SDL_GetError());
        return nullptr;
    }

    // The same memory layout as imageToSurface() relies on. Qt converts to
    // the non-premultiplied format as it copies.
    QImage target((uchar*)surface->pixels, surface->w, surface->h, surface->pitch,
                  QImage::Format_ARGB32);
    QPainter painter(&target);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.drawImage(0, 0, canvas);
    painter.end();

    return surface;
}

// A soft shadow that lifts the card off the video, shaped like a blurred copy
// of the card offset downward: a solid body under the card whose edges fade
// out along a Gaussian curve. It's drawn in pieces rather than blurred. The
// corners are radial gradients around each corner's arc and the sides are
// linear gradients, so it's a dozen fills at any size, and opacity is exactly
// the darkness at the card's edge.
void drawCardShadow(QPainter& painter, const QRectF& cardRect, qreal radius,
                    qreal blur, qreal offsetY, qreal opacity)
{
    // Drawn in device pixels, whatever scale the painter has, and snapped to
    // whole pixels so the pieces meet without seams or overlaps
    const QTransform transform = painter.transform();
    const qreal scale = transform.m11();
    const QRectF shadowRect = transform.mapRect(cardRect.translated(0, offsetY));
    const int left = qRound(shadowRect.left());
    const int top = qRound(shadowRect.top());
    const int right = qRound(shadowRect.right());
    const int bottom = qRound(shadowRect.bottom());
    const int r = qMin(qRound(radius * scale), qMin(right - left, bottom - top) / 2);
    const int b = qMax(1, qRound(blur * scale));
    const int innerWidth = right - left - (2 * r);
    const int innerHeight = bottom - top - (2 * r);

    // exp(-4.5t²) runs from the edge (t = 0) to about 1% at the end of the
    // blur (t = 1), rescaled so that end is exactly transparent
    const qreal tail = std::exp(-4.5);
    auto addFalloff = [&](QGradient& gradient, qreal start) {
        const int steps = 8;
        for (int i = 0; i <= steps; i++) {
            const qreal t = (qreal)i / steps;
            const qreal strength = (std::exp(-4.5 * t * t) - tail) / (1.0 - tail);
            gradient.setColorAt(start + ((1.0 - start) * t),
                                QColor(0, 0, 0, qRound(255 * opacity * strength)));
        }
    };

    auto fillCorner = [&](int centerX, int centerY, int x, int y) {
        QRadialGradient gradient(centerX, centerY, r + b);
        addFalloff(gradient, (qreal)r / (r + b));
        painter.fillRect(QRect(x, y, r + b, r + b), gradient);
    };

    auto fillEdge = [&](const QPointF& from, const QPointF& to, const QRect& area) {
        QLinearGradient gradient(from, to);
        addFalloff(gradient, 0);
        painter.fillRect(area, gradient);
    };

    painter.save();
    painter.resetTransform();
    painter.setRenderHint(QPainter::Antialiasing, false);

    fillCorner(left + r, top + r, left - b, top - b);
    fillCorner(right - r, top + r, right - r, top - b);
    fillCorner(left + r, bottom - r, left - b, bottom - r);
    fillCorner(right - r, bottom - r, right - r, bottom - r);

    fillEdge(QPointF(0, top), QPointF(0, top - b), QRect(left + r, top - b, innerWidth, b));
    fillEdge(QPointF(0, bottom), QPointF(0, bottom + b), QRect(left + r, bottom, innerWidth, b));
    fillEdge(QPointF(left, 0), QPointF(left - b, 0), QRect(left - b, top + r, b, innerHeight));
    fillEdge(QPointF(right, 0), QPointF(right + b, 0), QRect(right, top + r, b, innerHeight));

    // The body, most of which the card covers, but the offset exposes a strip
    // of it below the card
    const QColor body(0, 0, 0, qRound(255 * opacity));
    painter.fillRect(QRect(left + r, top, innerWidth, bottom - top), body);
    painter.fillRect(QRect(left, top + r, r, innerHeight), body);
    painter.fillRect(QRect(right - r, top + r, r, innerHeight), body);

    painter.restore();
}

// The menu's colors and corners. TV mode's match TvTheme.qml and its dialog
// buttons, and the desktop's match the Material dark menus of the rest of the
// desktop app.
struct MenuPalette {
    QColor surface;
    QColor surfaceEdge;
    QColor title;
    QColor item;
    QColor selectedItem;
    // A value at the end of a row that isn't selected
    QColor itemValue;
    // Drawn around items that aren't selected, if valid
    QColor itemOutline;
    // The selected item's fill
    QColor highlight;
    qreal cardRadius;
    qreal itemRadius;
    qreal itemSpacing;
    // TV mode rings the selected item like the rest of its focus
    bool focusRing;
    QColor hintGlyphFill;
    QColor hintText;
};

// TvTheme.qml's colors
const QColor k_TvSurface(0x15, 0x19, 0x23);
const QColor k_TvSurfaceRaised(0x1E, 0x23, 0x31);
const QColor k_TvStroke(0x2B, 0x31, 0x42);
const QColor k_TvTextPrimary(0xEE, 0xF1, 0xF6);
const QColor k_TvTextSecondary(0xA7, 0xAE, 0xBD);
const QColor k_TvAccent(0x8A, 0xA4, 0xFF);
const QColor k_TvAccentText(0x0B, 0x0D, 0x12);
const QColor k_TvFocusGlow(0x8A, 0xA4, 0xFF, 0x47);

const MenuPalette& menuPalette()
{
    static const MenuPalette k_TvPalette = {
        QColor(0x1E, 0x23, 0x31, 0xF5), QColor(0xFF, 0xFF, 0xFF, 0x0F),
        k_TvAccent, k_TvTextPrimary, k_TvAccentText, k_TvTextSecondary,
        k_TvStroke, k_TvAccent,
        24, 14, 14, true,
        k_TvSurfaceRaised, k_TvTextPrimary
    };
    static const MenuPalette k_DesktopPalette = {
        QColor(0x42, 0x42, 0x42, 0xF2), QColor(0xFF, 0xFF, 0xFF, 0x14),
        QColor(0xFF, 0xFF, 0xFF, 0xB3), QColor(0xFF, 0xFF, 0xFF), QColor(0xFF, 0xFF, 0xFF),
        QColor(0xFF, 0xFF, 0xFF, 0xB3),
        QColor(), QColor(0xFF, 0xFF, 0xFF, 0x1F),
        4, 2, 6, false,
        Qt::transparent, QColor(0xFF, 0xFF, 0xFF, 0xB3)
    };
    return SystemProperties::isTvMode() ? k_TvPalette : k_DesktopPalette;
}

// TV mode's focus ring, as the QML views draw it: an accent ring a pixel out
// from the item, with a soft glow outside that
void drawFocusRing(QPainter& painter, const QRectF& itemRect, qreal radius, qreal scale)
{
    const qreal ringWidth = 3 * scale;
    const qreal glowWidth = 6 * scale;
    const qreal ringOffset = 1 * scale + ringWidth / 2;
    const qreal glowOffset = 1 * scale + ringWidth + glowWidth / 2;

    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(k_TvFocusGlow, glowWidth));
    painter.drawRoundedRect(itemRect.adjusted(-glowOffset, -glowOffset, glowOffset, glowOffset),
                            radius + glowOffset, radius + glowOffset);

    painter.setPen(QPen(k_TvAccent, ringWidth));
    painter.drawRoundedRect(itemRect.adjusted(-ringOffset, -ringOffset, ringOffset, ringOffset),
                            radius + ringOffset, radius + ringOffset);
}

// The marks drawn in the menu, as strokes rather than glyphs so they look the
// same whatever font is installed
enum class MenuMark { ChevronRight, ChevronUp, ChevronDown, Check };

void drawMenuMark(QPainter& painter, MenuMark mark, const QPointF& center, qreal size,
                  const QColor& color, qreal strokeWidth)
{
    const qreal h = size / 2;
    QPolygonF points;
    switch (mark) {
    case MenuMark::ChevronRight:
        points << QPointF(-h / 2, -h) << QPointF(h / 2, 0) << QPointF(-h / 2, h);
        break;
    case MenuMark::ChevronUp:
        points << QPointF(-h, h / 2) << QPointF(0, -h / 2) << QPointF(h, h / 2);
        break;
    case MenuMark::ChevronDown:
        points << QPointF(-h, -h / 2) << QPointF(0, h / 2) << QPointF(h, -h / 2);
        break;
    case MenuMark::Check:
        points << QPointF(-h, 0) << QPointF(-h / 3, h * 2 / 3) << QPointF(h, -h * 2 / 3);
        break;
    }
    points.translate(center);

    QPen pen(color, strokeWidth);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawPolyline(points);
}

}

SDL_Surface* Painter::paintGamepadMenu(const Menu& menu, int viewportHeight)
{
    const QList<MenuItem>& items = menu.items;
    if (items.isEmpty()) {
        return nullptr;
    }

    const MenuPalette& palette = menuPalette();

    // Everything below is authored against 1080p and scaled from there
    const qreal scale = qBound(0.75, viewportHeight / 1080.0, 3.0);

    const qreal cardRadius = palette.cardRadius * scale;
    const qreal itemRadius = palette.itemRadius * scale;
    const qreal cardPadding = 28 * scale;
    const qreal itemPaddingX = 20 * scale;
    const qreal itemHeight = 52 * scale;
    const qreal itemSpacing = palette.itemSpacing * scale;
    const qreal titleGap = 20 * scale;
    const qreal subtitleGap = 6 * scale;
    // Long game names are elided rather than widening the card without limit
    const qreal maxSubtitleWidth = 560 * scale;
    // Between a row's label and its value, and before its chevron or check
    const qreal valueGap = 32 * scale;
    const qreal markSize = 14 * scale;
    const qreal markGap = 14 * scale;
    const qreal markStroke = qMax(1.0, 2.5 * scale);
    // Above and below the rows of a menu that scrolls, for its arrows
    const qreal scrollArrowHeight = 24 * scale;
    const qreal footnoteGap = 18 * scale;
    const qreal hintGap = 22 * scale;
    const qreal hintSpacing = 28 * scale;
    const qreal glyphGap = 10 * scale;
    const qreal shadowBlur = 20 * scale;
    const qreal shadowOffset = 4 * scale;
    // Room for the shadow on every side. It reaches furthest below the card,
    // but the card stays centered in the image so it stays centered on screen.
    const qreal shadowMargin = shadowBlur + shadowOffset;

    QFont titleFont = menuFont(15 * scale, QFont::DemiBold);
    titleFont.setCapitalization(QFont::AllUppercase);
    titleFont.setLetterSpacing(QFont::AbsoluteSpacing, 1.5 * scale);
    // The game's name, in TV mode's display face like its other titles
    QFont subtitleFont = menuFont(26 * scale, QFont::DemiBold);
    if (SystemProperties::isTvMode()) {
        subtitleFont.setFamily(QStringLiteral("Sora"));
    }
    QFont itemFont = menuFont(21 * scale, QFont::Medium);
    QFont valueFont = menuFont(19 * scale, QFont::Normal);
    QFont hintFont = menuFont(14 * scale, QFont::Normal);
    QFont glyphFont = menuFont(13 * scale, QFont::Bold);

    QFontMetricsF titleMetrics(titleFont);
    QFontMetricsF subtitleMetrics(subtitleFont);
    QFontMetricsF itemMetrics(itemFont);
    QFontMetricsF valueMetrics(valueFont);
    QFontMetricsF hintMetrics(hintFont);
    QFontMetricsF glyphMetrics(glyphFont);

    const int firstVisible = qBound(0, menu.firstVisibleIndex, (int)items.size() - 1);
    const int visibleCount = qMin((int)items.size() - firstVisible, qMax(1, menu.maxVisibleItems));
    const bool scrolls = visibleCount < items.size();

    // Every row keeps a column for a chevron or check if any row has one,
    // so labels and values line up
    bool markColumn = false;
    for (const MenuItem& item : items) {
        markColumn = markColumn || item.submenu || item.checked;
    }
    const qreal markReserve = markColumn ? markSize + markGap : 0;

    // Each hint's glyph sits in a circle a little taller than the hint text,
    // stretched into a pill for a key name too wide to fit
    const qreal glyphDiameter = qRound(hintMetrics.height() * 1.5);
    const qreal hintRowHeight = qMax(glyphDiameter, hintMetrics.height());
    auto glyphWidth = [&](const ButtonHint& hint) {
        return qMax(glyphDiameter, qreal(qRound(glyphMetrics.horizontalAdvance(hint.glyph) + glyphDiameter * 0.8)));
    };
    qreal hintsWidth = 0;
    for (int i = 0; i < menu.hints.size(); i++) {
        hintsWidth += glyphWidth(menu.hints.at(i)) + glyphGap + hintMetrics.horizontalAdvance(menu.hints.at(i).text);
        if (i > 0) {
            hintsWidth += hintSpacing;
        }
    }

    // The focus ring is drawn outside the item rect, so the items need to sit
    // far enough inside the card to leave room for it and its glow.
    const qreal selectionMargin = (palette.focusRing ? 10 : 0) * scale;

    qreal contentWidth = qMax(titleMetrics.horizontalAdvance(menu.title), hintsWidth);
    contentWidth = qMax(contentWidth, qMin(subtitleMetrics.horizontalAdvance(menu.subtitle), maxSubtitleWidth));
    for (const MenuItem& item : items) {
        qreal rowWidth = itemMetrics.horizontalAdvance(item.label) + (itemPaddingX * 2);
        if (menu.alignRows) {
            if (!item.value.isEmpty()) {
                rowWidth += valueGap + valueMetrics.horizontalAdvance(item.value);
            }
            rowWidth += markReserve;
        }
        else {
            // Centered labels keep clear of the mark on both sides
            rowWidth += markReserve * 2;
        }
        contentWidth = qMax(contentWidth, rowWidth);
    }

    const qreal cardWidth = qMax(contentWidth + (cardPadding * 2) + (selectionMargin * 2),
                                 (menu.alignRows ? 480 : 420) * scale);
    const qreal textWidth = cardWidth - (cardPadding * 2);

    qreal footnoteHeight = 0;
    if (!menu.footnote.isEmpty()) {
        footnoteHeight = hintMetrics.boundingRect(QRectF(0, 0, textWidth, 100000),
                                                  Qt::AlignHCenter | Qt::TextWordWrap,
                                                  menu.footnote).height();
    }

    qreal cardHeight = (cardPadding * 2) + selectionMargin +
                       titleMetrics.height() + titleGap +
                       (itemHeight * visibleCount) + (itemSpacing * (visibleCount - 1));
    if (!menu.subtitle.isEmpty()) {
        cardHeight += subtitleGap + subtitleMetrics.height();
    }
    if (scrolls) {
        cardHeight += scrollArrowHeight * 2;
    }
    if (footnoteHeight > 0) {
        cardHeight += footnoteGap + footnoteHeight;
    }
    if (!menu.hints.isEmpty()) {
        cardHeight += hintGap + hintRowHeight;
    }

    QImage image(qRound(cardWidth + (shadowMargin * 2)),
                 qRound(cardHeight + (shadowMargin * 2)),
                 QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        return nullptr;
    }
    image.fill(Qt::transparent);

    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::TextAntialiasing);

    const QRectF cardRect(shadowMargin, shadowMargin, cardWidth, cardHeight);

    drawCardShadow(painter, cardRect, cardRadius, shadowBlur, shadowOffset, 0.6);

    painter.setPen(Qt::NoPen);
    painter.setBrush(palette.surface);
    painter.drawRoundedRect(cardRect, cardRadius, cardRadius);

    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(palette.surfaceEdge, 1));
    painter.drawRoundedRect(cardRect.adjusted(0.5, 0.5, -0.5, -0.5), cardRadius, cardRadius);

    const qreal contentLeft = cardRect.left() + cardPadding;
    const qreal contentRight = cardRect.right() - cardPadding;
    qreal y = cardRect.top() + cardPadding;

    painter.setFont(titleFont);
    painter.setPen(palette.title);
    painter.drawText(QRectF(contentLeft, y, contentRight - contentLeft, titleMetrics.height()),
                     Qt::AlignHCenter | Qt::AlignVCenter, menu.title);
    y += titleMetrics.height();

    if (!menu.subtitle.isEmpty()) {
        y += subtitleGap;
        painter.setFont(subtitleFont);
        painter.setPen(palette.item);
        painter.drawText(QRectF(contentLeft, y, contentRight - contentLeft, subtitleMetrics.height()),
                         Qt::AlignHCenter | Qt::AlignVCenter,
                         subtitleMetrics.elidedText(menu.subtitle, Qt::ElideRight, contentRight - contentLeft));
        y += subtitleMetrics.height();
    }
    y += titleGap;

    const qreal centerX = (contentLeft + contentRight) / 2;
    if (scrolls) {
        if (firstVisible > 0) {
            drawMenuMark(painter, MenuMark::ChevronUp, QPointF(centerX, y + scrollArrowHeight / 2),
                         markSize, palette.itemValue, markStroke);
        }
        y += scrollArrowHeight;
    }

    for (int i = firstVisible; i < firstVisible + visibleCount; i++) {
        const MenuItem& item = items.at(i);
        const bool selected = i == menu.selectedIndex;
        const QRectF itemRect(contentLeft + selectionMargin, y,
                              contentRight - contentLeft - (selectionMargin * 2), itemHeight);

        if (selected) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(palette.highlight);
            painter.drawRoundedRect(itemRect, itemRadius, itemRadius);
            if (palette.focusRing) {
                drawFocusRing(painter, itemRect, itemRadius, scale);
            }
        }
        else if (palette.itemOutline.isValid()) {
            const qreal outlineWidth = 2 * scale;
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(palette.itemOutline, outlineWidth));
            painter.drawRoundedRect(itemRect.adjusted(outlineWidth / 2, outlineWidth / 2,
                                                      -outlineWidth / 2, -outlineWidth / 2),
                                    itemRadius, itemRadius);
        }

        const QColor textColor = selected ? palette.selectedItem : palette.item;
        const QRectF textRect = itemRect.adjusted(itemPaddingX, 0, -itemPaddingX, 0);
        const QPointF markCenter(textRect.right() - markSize / 2, itemRect.center().y());
        if (item.submenu) {
            drawMenuMark(painter, MenuMark::ChevronRight, markCenter, markSize, textColor, markStroke);
        }
        else if (item.checked) {
            drawMenuMark(painter, MenuMark::Check, markCenter, markSize, textColor, markStroke);
        }

        if (menu.alignRows) {
            const QRectF rowRect = textRect.adjusted(0, 0, -markReserve, 0);
            qreal labelWidth = rowRect.width();
            if (!item.value.isEmpty()) {
                const qreal valueWidth = valueMetrics.horizontalAdvance(item.value);
                painter.setFont(valueFont);
                painter.setPen(selected ? palette.selectedItem : palette.itemValue);
                painter.drawText(rowRect, Qt::AlignRight | Qt::AlignVCenter, item.value);
                labelWidth -= valueWidth + valueGap;
            }

            painter.setFont(itemFont);
            painter.setPen(textColor);
            painter.drawText(QRectF(rowRect.left(), rowRect.top(), labelWidth, rowRect.height()),
                             Qt::AlignLeft | Qt::AlignVCenter,
                             itemMetrics.elidedText(item.label, Qt::ElideRight, labelWidth));
        }
        else {
            painter.setFont(itemFont);
            painter.setPen(textColor);
            painter.drawText(textRect.adjusted(markReserve, 0, -markReserve, 0),
                             Qt::AlignHCenter | Qt::AlignVCenter, item.label);
        }

        y += itemHeight + itemSpacing;
    }
    y -= itemSpacing;

    if (scrolls) {
        if (firstVisible + visibleCount < items.size()) {
            drawMenuMark(painter, MenuMark::ChevronDown, QPointF(centerX, y + scrollArrowHeight / 2),
                         markSize, palette.itemValue, markStroke);
        }
        y += scrollArrowHeight;
    }

    if (footnoteHeight > 0) {
        y += footnoteGap;
        painter.setFont(hintFont);
        painter.setPen(palette.hintText);
        painter.drawText(QRectF(contentLeft, y, textWidth, footnoteHeight),
                         Qt::AlignHCenter | Qt::TextWordWrap, menu.footnote);
        y += footnoteHeight;
    }

    if (!menu.hints.isEmpty()) {
        y += hintGap;

        qreal x = contentLeft + ((contentRight - contentLeft) - hintsWidth) / 2;
        for (const ButtonHint& hint : menu.hints) {
            const QRectF glyphRect(x, y + (hintRowHeight - glyphDiameter) / 2, glyphWidth(hint), glyphDiameter);
            const qreal borderWidth = qMax(1.0, 2 * scale);
            const qreal glyphRadius = (glyphDiameter - borderWidth) / 2;

            painter.setPen(QPen(hint.color, borderWidth));
            painter.setBrush(palette.hintGlyphFill);
            painter.drawRoundedRect(glyphRect.adjusted(borderWidth / 2, borderWidth / 2,
                                                       -borderWidth / 2, -borderWidth / 2),
                                    glyphRadius, glyphRadius);

            painter.setFont(glyphFont);
            painter.drawText(glyphRect, Qt::AlignCenter, hint.glyph);
            x += glyphRect.width() + glyphGap;

            const qreal hintTextWidth = hintMetrics.horizontalAdvance(hint.text);
            painter.setFont(hintFont);
            painter.setPen(palette.hintText);
            painter.drawText(QRectF(x, y, hintTextWidth + 1, hintRowHeight),
                             Qt::AlignLeft | Qt::AlignVCenter, hint.text);
            x += hintTextWidth + hintSpacing;
        }
    }

    painter.end();

    return imageToSurface(image.convertToFormat(QImage::Format_ARGB32));
}

namespace {

// The graph card is authored at a fixed pixel size to match the debug text
// overlay it sits beside, which uses a fixed font size rather than scaling with
// the viewport. The user can scale it from there, or have it follow the
// viewport like the gamepad menu does.
const QColor k_GraphGridColor(0xFF, 0xFF, 0xFF, 0x1F);
const QColor k_GraphValueColor(0xFF, 0xFF, 0xFF);
const QColor k_GraphTargetColor(0xFF, 0xFF, 0xFF, 0x70);

// The graph card's colors and corners. TV mode matches TvTheme.qml, and the
// desktop matches the Material dark style of the rest of the desktop app.
struct GraphPalette {
    QColor surface;
    QColor surfaceEdge;
    QColor text;
    QColor secondaryText;
    QColor chip;
    QColor plot;
    qreal cardRadius;
    qreal plotRadius;
};

const GraphPalette& graphPalette()
{
    static const GraphPalette k_TvPalette = {
        k_TvSurface, QColor(0xFF, 0xFF, 0xFF, 0x0F), k_TvTextPrimary, k_TvTextSecondary,
        // Chips and plots stay translucent, so they follow the card's opacity
        QColor(0x2B, 0x31, 0x42, 0xB3), QColor(0x0B, 0x0D, 0x12, 0x99),
        12, 4
    };
    // The desktop app's background, with Material's white text at full,
    // 70% and hint strengths
    static const GraphPalette k_DesktopPalette = {
        QColor(0x30, 0x30, 0x30, 0xF2), QColor(0xFF, 0xFF, 0xFF, 0x14),
        QColor(0xFF, 0xFF, 0xFF), QColor(0xFF, 0xFF, 0xFF, 0xB3),
        QColor(0xFF, 0xFF, 0xFF, 0x1F), QColor(0x00, 0x00, 0x00, 0x4D),
        4, 2
    };
    return SystemProperties::isTvMode() ? k_TvPalette : k_DesktopPalette;
}

// Opacity the card's colors are authored at, which the user's setting scales
constexpr qreal k_DefaultCardOpacity = 0.95;

struct GraphSpec {
    // A StreamingPreferences::PerformanceGraph, which also names the graph
    int id;
    float StatsGraphPoint::* field;
    // Per-interval spread, where the value is measured per frame. Null for
    // metrics sampled once an interval, which have no spread to show.
    float StatsGraphPoint::* minField;
    float StatsGraphPoint::* maxField;
    QColor color;
    const char* unit;
    int decimals;
    // Smallest full-scale value, so an idle graph doesn't amplify noise into
    // something that looks like a problem.
    qreal minScale;
    // Frametime graphs also print the frame rate they correspond to, and mark
    // the stream's target frametime.
    bool withFrameRate = false;
    // A second series drawn as a line over the first, with its current value
    // named alongside the main one. Null when a graph plots only one series.
    float StatsGraphPoint::* secondaryField = nullptr;
    const char* secondaryName = nullptr;
    QColor secondaryColor;
    // Values can be negative. The axis runs equally either side of zero,
    // which sits on the midpoint gridline.
    bool symmetric = false;
    // The secondary series is a count shown only in the label, summed over
    // the visible window, rather than drawn
    bool secondaryWindowSum = false;
};

// Rounds a full-scale value up to the next 1/2/5 x 10^n so the axis label reads
// cleanly and the plot doesn't rescale on every sample.
qreal niceCeil(qreal value)
{
    if (!(value > 0)) {
        return 1;
    }

    const qreal magnitude = std::pow(10.0, std::floor(std::log10(value)));
    const qreal normalized = value / magnitude;
    const qreal step = normalized <= 1 ? 1 : normalized <= 2 ? 2 : normalized <= 5 ? 5 : 10;
    return step * magnitude;
}

// The parts of a plot that don't depend on its data: the backdrop, which
// follows the card's opacity relative to the default, and a midpoint gridline,
// which is enough to read the shape against.
void drawPlotBackdrop(QPainter& painter, const QRectF& plotRect, qreal opacity)
{
    const GraphPalette& palette = graphPalette();
    QColor plotColor = palette.plot;
    plotColor.setAlphaF(qMin(1.0, plotColor.alphaF() * opacity));
    painter.setPen(Qt::NoPen);
    painter.setBrush(plotColor);
    painter.drawRoundedRect(plotRect, palette.plotRadius, palette.plotRadius);

    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(k_GraphGridColor, 1));
    const qreal midY = plotRect.center().y();
    painter.drawLine(QPointF(plotRect.left() + 1, midY), QPointF(plotRect.right() - 1, midY));
}

// Plots the data over a backdrop from drawPlotBackdrop(). target is a value to
// mark with a reference line, or 0 for none.
void drawGraph(QPainter& painter, const QRectF& plotRect, const GraphSpec& spec,
               const std::vector<StatsGraphPoint>& points, int maxPoints,
               qreal target, qreal frametimeMin, qreal frametimeMax)
{
    const GraphPalette& palette = graphPalette();

    // Scale against the spread, not just the mean, so a spike that only shows
    // up in the band is never clipped off the plot.
    qreal scale = qMax(spec.minScale, target);
    qreal windowMin = 0, windowMax = 0;
    const bool drawSecondary = spec.secondaryField && !spec.secondaryWindowSum;
    for (size_t i = 0; i < points.size(); i++) {
        const qreal low = spec.minField ? (qreal)(points[i].*spec.minField)
                                        : (qreal)(points[i].*spec.field);
        const qreal high = spec.maxField ? (qreal)(points[i].*spec.maxField)
                                         : (qreal)(points[i].*spec.field);
        if (i == 0 || low < windowMin) {
            windowMin = low;
        }
        if (i == 0 || high > windowMax) {
            windowMax = high;
        }
        scale = qMax(scale, spec.symmetric ? qMax(qAbs(low), qAbs(high)) : high);
        if (drawSecondary) {
            const qreal secondary = points[i].*spec.secondaryField;
            scale = qMax(scale, spec.symmetric ? qAbs(secondary) : secondary);
        }
    }
    // All visible frametime graphs share one close view of their combined
    // spread. Leave at least 1 ms, or 10% of that spread, at both edges.
    qreal baseline = 0;
    if (spec.withFrameRate && !points.empty()) {
        const qreal padding = qMax((qreal)1, (frametimeMax - frametimeMin) * 0.1);
        baseline = qMax((qreal)0, frametimeMin - padding);
        scale = frametimeMax + padding;
    }
    else {
        scale = niceCeil(scale);
        if (spec.symmetric) {
            baseline = -scale;
        }
    }
    const qreal plotRange = scale - baseline;
    const qreal midY = plotRect.center().y();

    // The data is drawn without antialiasing. Every plot redraws a long
    // polygon and polyline on every repaint, and antialiased fills and strokes
    // are among the slowest things QPainter's raster engine does, which adds
    // up on slower CPUs such as the Steam Deck's.
    painter.setRenderHint(QPainter::Antialiasing, false);

    // Draw the target only when it fits the data-focused frametime view.
    // An off-scale target must not flatten the observed variation.
    if (target > baseline && target < scale) {
        const qreal targetY = plotRect.bottom() -
                ((target - baseline) * plotRect.height() / plotRange);
        painter.setPen(QPen(k_GraphTargetColor, 1, Qt::DashLine));
        painter.drawLine(QPointF(plotRect.left() + 1, targetY),
                         QPointF(plotRect.right() - 1, targetY));
    }

    if (!points.empty() && maxPoints > 1) {
        const qreal stepX = plotRect.width() / (maxPoints - 1);
        const qreal valueToY = plotRect.height() / plotRange;

        // Anchor the newest sample to the right edge so a history that hasn't
        // filled the window grows leftward instead of stretching.
        auto pointAt = [&](size_t i, float StatsGraphPoint::* member) {
            const qreal x = plotRect.right() - ((points.size() - 1 - i) * stepX);
            const qreal y = plotRect.bottom() -
                    qBound((qreal)0,
                           ((qreal)(points[i].*member) - baseline) * valueToY,
                           plotRect.height());
            return QPointF(x, y);
        };

        QPolygonF line;
        line.reserve((int)points.size());
        for (size_t i = 0; i < points.size(); i++) {
            line.append(pointAt(i, spec.field));
        }

        painter.setClipRect(plotRect);

        if (spec.minField && spec.maxField) {
            // The spread within each interval, drawn behind the mean: the
            // maximum left to right, then the minimum back again.
            QPolygonF band;
            band.reserve((int)points.size() * 2);
            for (size_t i = 0; i < points.size(); i++) {
                band.append(pointAt(i, spec.maxField));
            }
            for (size_t i = points.size(); i-- > 0;) {
                band.append(pointAt(i, spec.minField));
            }

            QColor bandFill = spec.color;
            bandFill.setAlpha(0x40);
            painter.setPen(Qt::NoPen);
            painter.setBrush(bandFill);
            painter.drawPolygon(band);
        }
        else {
            // Nothing to shade between, so fill down to the baseline instead,
            // or to zero on a symmetric axis.
            QColor fill = spec.color;
            fill.setAlpha(0x4D);
            const qreal fillY = spec.symmetric ? midY : plotRect.bottom();
            QPolygonF area = line;
            area.append(QPointF(line.last().x(), fillY));
            area.append(QPointF(line.first().x(), fillY));

            painter.setPen(Qt::NoPen);
            painter.setBrush(fill);
            painter.drawPolygon(area);
        }

        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(spec.color, 1.5));
        painter.drawPolyline(line);

        if (drawSecondary) {
            QPolygonF secondaryLine;
            secondaryLine.reserve((int)points.size());
            for (size_t i = 0; i < points.size(); i++) {
                secondaryLine.append(pointAt(i, spec.secondaryField));
            }
            painter.setPen(QPen(spec.secondaryColor, 1.5));
            painter.drawPolyline(secondaryLine);
        }

        painter.setClipping(false);
    }

    painter.setRenderHint(QPainter::Antialiasing, true);

    // The window's range, so min and max are readable as numbers and not only
    // as the extent of the band.
    painter.setPen(palette.secondaryText);
    painter.drawText(plotRect.adjusted(6, 2, -6, 0), Qt::AlignLeft | Qt::AlignTop,
                     points.empty() ? QStringLiteral("--")
                                    : QStringLiteral("%1 - %2")
                                        .arg(windowMin, 0, 'f', spec.decimals)
                                        .arg(windowMax, 0, 'f', spec.decimals));
}

// The codec family, without the bit depth and chroma the other chips show
const char* codecName(int videoFormat)
{
    if (videoFormat & VIDEO_FORMAT_MASK_H264) {
        return "H.264";
    }
    else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
        return "HEVC";
    }
    else if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
        return "AV1";
    }
    return "Unknown codec";
}

// Everything the text overlay's first line says about the stream, split into
// chips. SDR and 4:2:0 are shown rather than left out, so each fact is always
// in the same place and a missing chip never has to be interpreted.
QStringList streamInfoChips(const StatsGraphStreamInfo& info)
{
    QStringList chips;

    if (info.width > 0 && info.height > 0) {
        chips.append(QStringLiteral("%1×%2").arg(info.width).arg(info.height));
    }
    if (info.frameRate > 0) {
        chips.append(QStringLiteral("%1 FPS").arg(info.frameRate));
    }
    // Nothing is shown when presentation isn't synchronized at all. Plain
    // "VRR" is the display's own adaptive sync; Moonlight's mode is "VRR
    // Pacing". Under Gamescope V-Sync is always on, so the chip shows how
    // Gamescope presents instead (TimestampPacer::DisplayMode values).
    static const char* const k_DisplayModeChips[] = {
        nullptr, "V-Sync", "VRR", "Tearing", "Frame limit"
    };
    const char* displayMode = info.displayMode < sizeof(k_DisplayModeChips) / sizeof(k_DisplayModeChips[0])
                                  ? k_DisplayModeChips[info.displayMode] : nullptr;
    if (info.syncMode == StatsGraphSyncMode::Vrr) {
        chips.append(QStringLiteral("VRR Pacing"));
    }
    else if (displayMode != nullptr) {
        chips.append(QString::fromUtf8(displayMode));
    }
    else if (info.syncMode == StatsGraphSyncMode::VSync) {
        chips.append(QStringLiteral("V-Sync"));
    }
    if (info.timestampPacing) {
        chips.append(QStringLiteral("Timestamp pacing"));
    }
    if (info.videoFormat != 0) {
        chips.append(QString::fromUtf8(codecName(info.videoFormat)));
        if (info.videoFormat & VIDEO_FORMAT_MASK_10BIT) {
            chips.append(info.outputBitsPerComponent == 8 ? QStringLiteral("10-bit -> 8-bit")
                                                          : QStringLiteral("10-bit"));
        }
        else {
            chips.append(QStringLiteral("8-bit"));
        }
        chips.append(info.hdr ? QStringLiteral("HDR") : QStringLiteral("SDR"));
        chips.append((info.videoFormat & VIDEO_FORMAT_MASK_YUV444) ? QStringLiteral("4:4:4")
                                                                   : QStringLiteral("4:2:0"));
    }
    if (info.renderer != nullptr) {
        chips.append(info.backendRenderer != nullptr
                             ? QStringLiteral("%1 + %2").arg(QString::fromUtf8(info.renderer),
                                                             QString::fromUtf8(info.backendRenderer))
                             : QString::fromUtf8(info.renderer));
    }
    if (info.upscaler != nullptr) {
        chips.append(QString::fromUtf8(info.upscaler));
    }

    return chips;
}

// The footer's account of what the card costs, as mean and peak. Costs under a
// millisecond get a second decimal so they don't all read as 0.0.
QString overlayCostText(const StatsGraphOverlayCost& cost)
{
    auto part = [](const char* name, int count, float mean, float peak) {
        if (count == 0) {
            return QStringLiteral("%1 --").arg(QString::fromUtf8(name));
        }
        const int decimals = peak < 1 ? 2 : 1;
        return QStringLiteral("%1 %2 ms (peak %3)")
                .arg(QString::fromUtf8(name))
                .arg(mean, 0, 'f', decimals)
                .arg(peak, 0, 'f', decimals);
    };

    return QStringLiteral("Overlay cost:  %1  ·  %2")
            .arg(part("paint", cost.paintCount, cost.paintMs, cost.paintMaxMs),
                 part("upload", cost.uploadCount, cost.uploadMs, cost.uploadMaxMs));
}

// Everything the graph card's static layer depends on. The layer is redrawn
// only when one of these changes.
struct GraphCardLayerKey {
    QSize size;
    qreal scale = 0;
    uint32_t visibleGraphs = 0;
    int plotHeight = 0;
    int backgroundOpacity = 0;
    int windowSeconds = 0;
    QStringList chips;
    bool tvMode = false;

    bool operator==(const GraphCardLayerKey& other) const
    {
        return size == other.size && scale == other.scale &&
               visibleGraphs == other.visibleGraphs && plotHeight == other.plotHeight &&
               backgroundOpacity == other.backgroundOpacity &&
               windowSeconds == other.windowSeconds && chips == other.chips &&
               tvMode == other.tvMode;
    }
};

}

SDL_Surface* Painter::paintStatsGraphs(const std::vector<StatsGraphPoint>& points,
                                       int maxPoints,
                                       const StatsGraphConfig& config,
                                       const StatsGraphStreamInfo& streamInfo,
                                       bool showStreamInfo,
                                       const StatsGraphOverlayCost& cost,
                                       qreal scale,
                                       QSize maxSize)
{
    // Graphs are dealt into the two columns in turn, so this order reads
    // across each row. The default graphs pair the network path in on the
    // left with the client pipeline on the right. Most opt-in graphs come
    // last, so turning them on never shifts a default graph across.
    static const GraphSpec k_Graphs[] = {
        { StreamingPreferences::PG_INCOMING_FRAMETIME, &StatsGraphPoint::incomingFrametimeMs,
          &StatsGraphPoint::incomingFrametimeMinMs, &StatsGraphPoint::incomingFrametimeMaxMs,
          QColor(0x26, 0xA6, 0x9A), " ms", 1, 20, true },
        { StreamingPreferences::PG_RENDERING_FRAMETIME, &StatsGraphPoint::renderingFrametimeMs,
          &StatsGraphPoint::renderingFrametimeMinMs, &StatsGraphPoint::renderingFrametimeMaxMs,
          QColor(0x4C, 0xAF, 0x50), " ms", 1, 20, true },
        // Everything on the wire, with the video payload inside it drawn over
        // the top, so the gap between the two is the FEC and packet overhead.
        { StreamingPreferences::PG_BANDWIDTH, &StatsGraphPoint::networkMbps,
          nullptr, nullptr,
          QColor(0xEC, 0x40, 0x7A), " Mbps", 1, 5, false,
          &StatsGraphPoint::videoMbps, "video", QColor(0xF8, 0xBB, 0xD0) },
        // Opt-in. Placed to land directly under the rendering frametime it sits
        // beside in the pipeline, which shifts the graphs after it along by one.
        { StreamingPreferences::PG_DECODING_FRAMETIME, &StatsGraphPoint::decodingFrametimeMs,
          &StatsGraphPoint::decodingFrametimeMinMs, &StatsGraphPoint::decodingFrametimeMaxMs,
          QColor(0x5C, 0x6B, 0xC0), " ms", 1, 20, true },
        { StreamingPreferences::PG_HOST_PROCESSING_LATENCY, &StatsGraphPoint::hostProcessingLatencyMs,
          &StatsGraphPoint::hostProcessingLatencyMinMs, &StatsGraphPoint::hostProcessingLatencyMaxMs,
          QColor(0x42, 0xA5, 0xF5), " ms", 1, 10 },
        { StreamingPreferences::PG_NETWORK_LATENCY, &StatsGraphPoint::networkLatencyMs,
          nullptr, nullptr,
          QColor(0xAB, 0x47, 0xBC), " ms", 0, 20 },
        { StreamingPreferences::PG_REASSEMBLY, &StatsGraphPoint::reassemblyMs,
          &StatsGraphPoint::reassemblyMinMs, &StatsGraphPoint::reassemblyMaxMs,
          QColor(0x26, 0xC6, 0xDA), " ms", 1, 5 },
        { StreamingPreferences::PG_NETWORK_JITTER, &StatsGraphPoint::networkJitterMs,
          nullptr, nullptr,
          QColor(0x7E, 0x57, 0xC2), " ms", 1, 5 },
        { StreamingPreferences::PG_QUEUE_DEPTH, &StatsGraphPoint::queueDepth,
          nullptr, nullptr,
          QColor(0x9C, 0xCC, 0x65), "", 0, 3 },
        { StreamingPreferences::PG_NETWORK_DROPS, &StatsGraphPoint::networkDroppedFrames,
          nullptr, nullptr,
          QColor(0xEF, 0x53, 0x50), "", 0, 4 },
        { StreamingPreferences::PG_JITTER_DROPS, &StatsGraphPoint::jitterDroppedFrames,
          nullptr, nullptr,
          QColor(0xFF, 0xA7, 0x26), "", 0, 4 },

        // Opt-in, in the order a frame passes through them
        { StreamingPreferences::PG_DECODING_TIME, &StatsGraphPoint::decodingTimeMs,
          &StatsGraphPoint::decodingTimeMinMs, &StatsGraphPoint::decodingTimeMaxMs,
          QColor(0x8D, 0x6E, 0x63), " ms", 1, 5 },
        { StreamingPreferences::PG_RENDERING_TIME, &StatsGraphPoint::renderingTimeMs,
          &StatsGraphPoint::renderingTimeMinMs, &StatsGraphPoint::renderingTimeMaxMs,
          QColor(0xD4, 0xE1, 0x57), " ms", 1, 10 },
        // Fixed pacing only. The spread's top edge is the buffer a pacer
        // following host timestamps would have needed in that interval.
        { StreamingPreferences::PG_PRESENTATION_LATENESS, &StatsGraphPoint::presentationLatenessMs,
          &StatsGraphPoint::presentationLatenessMinMs, &StatsGraphPoint::presentationLatenessMaxMs,
          QColor(0xFF, 0xCA, 0x28), " ms", 1, 5 },
        // Measured only: host capture start to the reported display time
        { StreamingPreferences::PG_CAPTURE_TO_DISPLAY_LATENCY, &StatsGraphPoint::captureToDisplayLatencyMs,
          &StatsGraphPoint::captureToDisplayLatencyMinMs, &StatsGraphPoint::captureToDisplayLatencyMaxMs,
          QColor(0xF4, 0x8F, 0xB1), " ms", 1, 20 },

        // Opt-in, timestamp pacing only. Lateness poking above the buffer
        // line is a frame ready after its target.
        { StreamingPreferences::PG_TS_BUFFER, &StatsGraphPoint::timestampLatenessMs,
          &StatsGraphPoint::timestampLatenessMinMs, &StatsGraphPoint::timestampLatenessMaxMs,
          QColor(0xFF, 0x8A, 0x65), " ms", 1, 5, false,
          &StatsGraphPoint::timestampBufferMs, "buffer", QColor(0xFF, 0xCC, 0xBC) },
        // What the viewer sees against what the host's raw timestamps would
        // have shown: the gap is what smoothing buys
        { StreamingPreferences::PG_TS_SMOOTHNESS, &StatsGraphPoint::presentedJerkMs,
          &StatsGraphPoint::presentedJerkMinMs, &StatsGraphPoint::presentedJerkMaxMs,
          QColor(0x66, 0xBB, 0x6A), " ms", 2, 2, false,
          &StatsGraphPoint::timestampHostJerkMs, "host", QColor(0xC8, 0xE6, 0xC9) },
        // Positive is late
        { StreamingPreferences::PG_TS_SCHEDULE_ERROR, &StatsGraphPoint::timestampScheduleErrorMs,
          &StatsGraphPoint::timestampScheduleErrorMinMs, &StatsGraphPoint::timestampScheduleErrorMaxMs,
          QColor(0xEF, 0x9A, 0x9A), " ms", 2, 1, false,
          nullptr, nullptr, QColor(), true },
        // How far smoothing moved frames from their raw timestamps. A
        // re-anchor snaps back to the raw timestamp, so it is counted instead.
        { StreamingPreferences::PG_TS_CORRECTION, &StatsGraphPoint::timestampCorrectionMs,
          &StatsGraphPoint::timestampCorrectionMinMs, &StatsGraphPoint::timestampCorrectionMaxMs,
          QColor(0x4D, 0xD0, 0xE1), " ms", 2, 2, false,
          &StatsGraphPoint::timestampReanchors, "re-anchors", QColor(0xB2, 0xEB, 0xF2), true, true },
        // Should sit near half a refresh. The trim keeps it there when the
        // stream rate locks to the refresh rate.
        { StreamingPreferences::PG_TS_VBLANK, &StatsGraphPoint::timestampVblankWaitMs,
          &StatsGraphPoint::timestampVblankWaitMinMs, &StatsGraphPoint::timestampVblankWaitMaxMs,
          QColor(0x95, 0x75, 0xCD), " ms", 1, 10, false,
          &StatsGraphPoint::timestampTrimMs, "trim", QColor(0xD1, 0xC4, 0xE9), true },
        { StreamingPreferences::PG_TS_RELEASE, &StatsGraphPoint::timestampReleaseToPresentMs,
          &StatsGraphPoint::timestampReleaseToPresentMinMs, &StatsGraphPoint::timestampReleaseToPresentMaxMs,
          QColor(0xA1, 0x88, 0x7F), " ms", 2, 2, false,
          &StatsGraphPoint::timestampRenderLeadMs, "lead", QColor(0xD7, 0xCC, 0xC8) },

        // Opt-in scores. Always drawn against the full 0-100% range.
        { StreamingPreferences::PG_INCOMING_SMOOTHNESS, &StatsGraphPoint::incomingSmoothness,
          nullptr, nullptr,
          QColor(0x80, 0xCB, 0xC4), "%", 2, 100 },
        { StreamingPreferences::PG_VRR_SMOOTHNESS, &StatsGraphPoint::vrrSmoothness,
          nullptr, nullptr,
          QColor(0xA5, 0xD6, 0xA7), "%", 2, 100 },

        // Opt-in audio. The buffer's low edge is how close playback came to
        // running dry, drawn against the target it is trying to hold.
        { StreamingPreferences::PG_AUDIO_BUFFER, &StatsGraphPoint::audioBufferedMs,
          &StatsGraphPoint::audioBufferedMinMs, &StatsGraphPoint::audioBufferedMaxMs,
          QColor(0x29, 0xB6, 0xF6), " ms", 0, 20, false,
          &StatsGraphPoint::audioTargetMs, "target", QColor(0xB3, 0xE5, 0xFC) },
        { StreamingPreferences::PG_AUDIO_TROUBLE, &StatsGraphPoint::audioTroubleEvents,
          nullptr, nullptr,
          QColor(0xFF, 0x70, 0x43), "", 0, 4, false,
          &StatsGraphPoint::audioUnderruns, "underruns", QColor(0xFF, 0xCC, 0xBC) },
        // A steady backend holds a flat line at its request size. Requests
        // arriving late or in bursts point at the backend, not the network.
        { StreamingPreferences::PG_AUDIO_DEVICE_INTERVAL, &StatsGraphPoint::audioDeviceIntervalMs,
          &StatsGraphPoint::audioDeviceIntervalMinMs, &StatsGraphPoint::audioDeviceIntervalMaxMs,
          QColor(0xBA, 0x68, 0xC8), " ms", 1, 20, false,
          &StatsGraphPoint::audioDeviceRequestMs, "request", QColor(0xE1, 0xBE, 0xE7) },
    };

    // Dealing one graph to each column in turn keeps the columns within one
    // graph of each other, whichever graphs are hidden. A lone graph gets the
    // card to itself.
    std::vector<std::vector<const GraphSpec*>> columns;
    int visibleCount = 0;
    for (const GraphSpec& spec : k_Graphs) {
        if (config.visibleGraphs & (1u << spec.id)) {
            if (columns.size() <= (size_t)(visibleCount % 2)) {
                columns.emplace_back();
            }
            columns[visibleCount % 2].push_back(&spec);
            visibleCount++;
        }
    }

    const QStringList chips = showStreamInfo ? streamInfoChips(streamInfo) : QStringList();
    if (columns.empty() && chips.isEmpty()) {
        return nullptr;
    }

    // Use the same vertical axis for every visible frametime graph. Keep
    // each graph's own windowMin/windowMax for its printed range.
    qreal frametimeMin = 0, frametimeMax = 0;
    bool haveFrametime = false;
    for (const auto& column : columns) {
        for (const GraphSpec* spec : column) {
            if (!spec->withFrameRate) {
                continue;
            }
            for (const StatsGraphPoint& point : points) {
                const qreal low = point.*spec->minField;
                const qreal high = point.*spec->maxField;
                if (!haveFrametime) {
                    frametimeMin = low;
                    frametimeMax = high;
                    haveFrametime = true;
                }
                else {
                    frametimeMin = qMin(frametimeMin, low);
                    frametimeMax = qMax(frametimeMax, high);
                }
            }
        }
    }

    const int graphColumns = (int)columns.size();
    int graphRows = 0;
    for (const auto& column : columns) {
        graphRows = qMax(graphRows, (int)column.size());
    }

    const GraphPalette& palette = graphPalette();

    // Laid out at 100% and drawn through a scaled painter, so text and lines
    // are rasterized at the final size rather than stretched.
    const qreal cardRadius = palette.cardRadius;
    const qreal cardPadding = 14;
    const qreal columnWidth = 304;
    const qreal columnGap = 16;
    const qreal contentWidth = qMax(1, graphColumns) * columnWidth +
                               qMax(0, graphColumns - 1) * columnGap;
    const qreal cardWidth = (cardPadding * 2) + contentWidth;
    const qreal labelHeight = 21;
    const qreal labelGap = 3;
    const qreal plotHeight = qMax(config.plotHeight, 16);
    const qreal graphGap = 10;
    const qreal shadowBlur = 12;
    const qreal shadowOffset = 2;
    // Room for the shadow on every side, as in paintGamepadMenu()
    const qreal shadowMargin = shadowBlur + shadowOffset;
    const qreal chipPaddingX = 8;
    const qreal chipHeight = 23;
    const qreal chipGap = 6;

    QFont headerFont = menuFont(15, QFont::DemiBold);
    headerFont.setCapitalization(QFont::AllUppercase);
    headerFont.setLetterSpacing(QFont::AbsoluteSpacing, 1.2);
    QFont labelFont = menuFont(15, QFont::Normal);
    QFont valueFont = menuFont(16, QFont::DemiBold);
    QFont scaleFont = menuFont(13, QFont::Normal);
    QFont chipFont = menuFont(14, QFont::DemiBold);

    QFontMetricsF headerMetrics(headerFont);
    QFontMetricsF chipMetrics(chipFont);
    QFontMetricsF scaleMetrics(scaleFont);

    // Chips flow left to right and wrap within the width the graphs set
    std::vector<QRectF> chipRects;
    qreal chipsHeight = 0;
    {
        qreal x = 0, y = 0;
        for (const QString& chip : chips) {
            const qreal width = qMin(chipMetrics.horizontalAdvance(chip) + (chipPaddingX * 2),
                                     contentWidth);
            if (x > 0 && x + width > contentWidth) {
                x = 0;
                y += chipHeight + chipGap;
            }
            chipRects.emplace_back(x, y, width, chipHeight);
            x += width + chipGap;
        }
        if (!chipRects.empty()) {
            chipsHeight = chipRects.back().bottom();
        }
    }

    const qreal graphHeight = labelHeight + labelGap + plotHeight;
    qreal cardHeight = cardPadding * 2;
    if (!chipRects.empty()) {
        cardHeight += chipsHeight;
        if (graphRows > 0) {
            cardHeight += graphGap;
        }
    }
    if (graphRows > 0) {
        cardHeight += headerMetrics.height() + graphGap +
                      (graphHeight * graphRows) + (graphGap * (graphRows - 1));
    }
    // The cost footer, below whatever the card shows above it
    const qreal footerHeight = scaleMetrics.height();
    cardHeight += graphGap + footerHeight;

    // Shrink to fit the space available rather than running off the screen,
    // down to a size that is still legible.
    const qreal naturalWidth = cardWidth + (shadowMargin * 2);
    const qreal naturalHeight = cardHeight + (shadowMargin * 2);
    if (maxSize.width() > 0) {
        scale = qMin(scale, maxSize.width() / naturalWidth);
    }
    if (maxSize.height() > 0) {
        scale = qMin(scale, maxSize.height() / naturalHeight);
    }
    scale = qMax(scale, 0.5);

    const qreal opacity = qBound(0, config.backgroundOpacity, 100) / 100.0;
    const qreal opacityFactor = opacity / k_DefaultCardOpacity;

    const QSize cardSize(qCeil(naturalWidth * scale), qCeil(naturalHeight * scale));
    const QRectF cardRect(shadowMargin, shadowMargin, cardWidth, cardHeight);
    const qreal contentLeft = cardRect.left() + cardPadding;
    const qreal contentRight = cardRect.right() - cardPadding;

    // Where the chips, the header and the grid of graphs sit
    const qreal chipsTop = cardRect.top() + cardPadding;
    qreal y = chipsTop;
    if (!chipRects.empty()) {
        y += chipsHeight;
        if (graphRows > 0) {
            y += graphGap;
        }
    }
    const qreal headerTop = y;
    if (graphRows > 0) {
        y += headerMetrics.height() + graphGap;
    }
    const qreal gridTop = y;

    auto labelRectAt = [&](int column, int row) {
        return QRectF(contentLeft + (column * (columnWidth + columnGap)),
                      gridTop + (row * (graphHeight + graphGap)),
                      columnWidth, labelHeight);
    };
    auto plotRectAt = [&](int column, int row) {
        const QRectF labelRect = labelRectAt(column, row);
        return QRectF(labelRect.left(), labelRect.bottom() + labelGap, columnWidth, plotHeight);
    };

    // Reused across repaints. This card republishes for as long as it is on
    // screen, and reallocating a megabyte of pixels every time churns the
    // allocator to no purpose. Only the stats graph sampling thread paints
    // here, so thread-local canvases need no additional synchronization.
    //
    // Most of the card is the same from one repaint to the next: the shadow,
    // the card itself, the chips, the header, and each graph's name and empty
    // plot. That is drawn once into its own layer and copied in, leaving only
    // the data and the values that go with it to paint each time. Nothing in
    // one layer overlaps anything in the other, so this draws exactly what
    // painting everything in one pass would.
    static thread_local QImage layer;
    static thread_local GraphCardLayerKey layerKey;
    static thread_local QImage image;

    GraphCardLayerKey key;
    key.size = cardSize;
    key.scale = scale;
    key.visibleGraphs = config.visibleGraphs;
    key.plotHeight = config.plotHeight;
    key.backgroundOpacity = config.backgroundOpacity;
    key.windowSeconds = config.windowSeconds;
    key.chips = chips;
    key.tvMode = SystemProperties::isTvMode();

    if (layer.isNull() || !(layerKey == key)) {
        layer = QImage(cardSize, QImage::Format_ARGB32_Premultiplied);
        if (layer.isNull()) {
            return nullptr;
        }
        layer.fill(Qt::transparent);

        QPainter painter(&layer);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::TextAntialiasing);
        painter.scale(scale, scale);

        drawCardShadow(painter, cardRect, cardRadius, shadowBlur, shadowOffset,
                       0.45 * qMin(1.0, opacityFactor));

        QColor surfaceColor = palette.surface;
        surfaceColor.setAlphaF(opacity);
        painter.setPen(Qt::NoPen);
        painter.setBrush(surfaceColor);
        painter.drawRoundedRect(cardRect, cardRadius, cardRadius);

        QColor edgeColor = palette.surfaceEdge;
        edgeColor.setAlphaF(qMin(1.0, edgeColor.alphaF() * opacityFactor));
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(edgeColor, 1));
        painter.drawRoundedRect(cardRect.adjusted(0.5, 0.5, -0.5, -0.5), cardRadius, cardRadius);

        if (!chipRects.empty()) {
            painter.setFont(chipFont);
            for (int i = 0; i < chips.size(); i++) {
                const QRectF chipRect = chipRects[i].translated(contentLeft, chipsTop);
                painter.setPen(Qt::NoPen);
                painter.setBrush(palette.chip);
                painter.drawRoundedRect(chipRect, chipHeight / 2, chipHeight / 2);

                painter.setBrush(Qt::NoBrush);
                painter.setPen(palette.text);
                painter.drawText(chipRect.adjusted(chipPaddingX, 0, -chipPaddingX, 0),
                                 Qt::AlignCenter,
                                 chipMetrics.elidedText(chips[i], Qt::ElideRight,
                                                        chipRect.width() - (chipPaddingX * 2)));
            }
        }

        if (graphRows > 0) {
            painter.setFont(headerFont);
            painter.setPen(palette.secondaryText);
            painter.drawText(QRectF(contentLeft, headerTop, contentRight - contentLeft, headerMetrics.height()),
                             Qt::AlignLeft | Qt::AlignVCenter,
                             QStringLiteral("Last %1 seconds").arg(config.windowSeconds));
        }

        for (int column = 0; column < graphColumns; column++) {
            for (int row = 0; row < (int)columns[column].size(); row++) {
                painter.setFont(labelFont);
                painter.setPen(palette.text);
                painter.drawText(labelRectAt(column, row), Qt::AlignLeft | Qt::AlignVCenter,
                                 StreamingPreferences::performanceGraphName(columns[column][row]->id));
                drawPlotBackdrop(painter, plotRectAt(column, row), opacityFactor);
            }
        }

        painter.end();
        layerKey = key;
    }

    if (image.size() != cardSize) {
        image = QImage(cardSize, QImage::Format_ARGB32_Premultiplied);
        if (image.isNull()) {
            return nullptr;
        }
    }
    // The same size and format, so the rows line up byte for byte
    SDL_memcpy(image.bits(), layer.constBits(), (size_t)layer.sizeInBytes());

    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::TextAntialiasing);
    painter.scale(scale, scale);

    // Frametime graphs mark the frametime the stream is meant to arrive at
    const qreal targetFrametimeMs = streamInfo.frameRate > 0 ? 1000.0 / streamInfo.frameRate : 0;

    for (int column = 0; column < graphColumns; column++) {
        for (int row = 0; row < (int)columns[column].size(); row++) {
            const GraphSpec& spec = *columns[column][row];
            QRectF valueRect = labelRectAt(column, row);
            if (!points.empty() && spec.withFrameRate) {
                // The equivalent frame rate is secondary to the frametime it comes
                // from, so it sits to its right in the smaller, dimmer label type.
                const float frametimeMs = points.back().*spec.field;
                const QString rateText = QStringLiteral("  (%1 FPS)")
                        .arg(frametimeMs > 0 ? qRound(1000.0 / frametimeMs) : 0);

                painter.setFont(scaleFont);
                painter.setPen(palette.secondaryText);
                painter.drawText(valueRect, Qt::AlignRight | Qt::AlignVCenter, rateText);
                valueRect.setRight(valueRect.right() - scaleMetrics.horizontalAdvance(rateText));
            }
            else if (!points.empty() && spec.secondaryField) {
                // Named in its own line colour, which doubles as the legend.
                // A count is totalled over the window instead.
                QString secondaryText;
                if (spec.secondaryWindowSum) {
                    qreal total = 0;
                    for (const StatsGraphPoint& point : points) {
                        total += point.*spec.secondaryField;
                    }
                    secondaryText = QStringLiteral("  (%1 %2)")
                            .arg(qRound(total))
                            .arg(QString::fromUtf8(spec.secondaryName));
                }
                else {
                    secondaryText = QStringLiteral("  (%1 %2)")
                            .arg(points.back().*spec.secondaryField, 0, 'f', spec.decimals)
                            .arg(QString::fromUtf8(spec.secondaryName));
                }

                painter.setFont(scaleFont);
                painter.setPen(spec.secondaryColor);
                painter.drawText(valueRect, Qt::AlignRight | Qt::AlignVCenter, secondaryText);
                valueRect.setRight(valueRect.right() - scaleMetrics.horizontalAdvance(secondaryText));
            }

            // A signed value too small to show reads as zero, not "-0.00"
            qreal value = points.empty() ? 0 : (qreal)(points.back().*spec.field);
            if (qAbs(value) < 0.5 * std::pow(10.0, -spec.decimals)) {
                value = 0;
            }
            painter.setFont(valueFont);
            painter.setPen(points.empty() ? palette.secondaryText : k_GraphValueColor);
            painter.drawText(valueRect, Qt::AlignRight | Qt::AlignVCenter,
                             points.empty() ? QStringLiteral("--")
                                            : QStringLiteral("%1%2")
                                                .arg(value, 0, 'f', spec.decimals)
                                                .arg(QString::fromUtf8(spec.unit)));

            painter.setFont(scaleFont);
            drawGraph(painter, plotRectAt(column, row), spec, points, maxPoints,
                      spec.withFrameRate ? targetFrametimeMs : 0,
                      frametimeMin, frametimeMax);
        }
    }

    const QRectF footerRect(contentLeft, cardRect.bottom() - cardPadding - footerHeight,
                            contentRight - contentLeft, footerHeight);
    painter.setFont(scaleFont);
    painter.setPen(palette.secondaryText);
    painter.drawText(footerRect, Qt::AlignLeft | Qt::AlignVCenter,
                     scaleMetrics.elidedText(overlayCostText(cost), Qt::ElideRight,
                                             footerRect.width()));

    painter.end();

    return canvasToSurface(image);
}

SDL_Surface* Painter::paintFill(QColor color)
{
    // Renderers stretch this over the viewport, so it only has to be large enough
    // to avoid edge cases with degenerate texture sizes.
    QImage image(16, 16, QImage::Format_ARGB32);
    if (image.isNull()) {
        return nullptr;
    }

    image.fill(color);

    return imageToSurface(image);
}
