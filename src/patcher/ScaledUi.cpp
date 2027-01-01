#include "pch.h"
#include "ScaledUi.h"

#include "cad.h"
#include "CodeEdit.h"
#include "LiveZoom.h"
#include "renderer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

using Element = ScaledUi::Element;
using Decor = GameDllHooks::UIRenderElement;

// Transparent in the decoration pass: the engine's palette conversion never makes it.
static constexpr Pixel kKey = 0xF81F;
static constexpr int kCursorPitch = 64;

namespace
{
    struct Game
    {
        Element** elements;
        Decor** decor;
        Pixel* cursorSaved;
        int* cursorRect;
        int* cursorRedraw;
        int* hintTexts;
        void* hintCallback;
    };

    Game g_game{};

    // The game draws its cursor on the surface after the frame and presents asynchronously (the
    // ddraw wrapper's thread). Redrawing the UI under the cursor on every frame erases it for a
    // moment, which shows as a blinking cursor, so the pixels under it are written only when they
    // change. What the last frame wrote:
    struct LastBlit
    {
        int x = 0, y = 0, width = 0, height = 0;
        uint64_t frame = 0;
        std::vector<Pixel> pixels;
    };
    std::unordered_map<const void*, LastBlit> g_lastBlits;
    uint64_t g_uiFrame = 0;
    bool g_cursorDisturbed = false;  // this frame wrote over the cursor
    // The scaled decorations on the screen (key elsewhere): this frame's, last frame's, and their boxes.
    std::vector<Pixel> g_decorLast, g_decorNow;
    std::vector<U8> g_decorFade;  // with g_decorNow: a fading pixel's vanish level (0..31), 0 if opaque
    bool g_decorLastValid = false;
    UIScale::Rect g_decorBox, g_decorLastBox;
    // Under the strategic map: the scaled decorations above it (key elsewhere), which the map
    // carries in its own buffer (drawUiElement), and their box.
    std::vector<Pixel> g_coverDecor;
    UIScale::Rect g_coverDecorBox;

    struct CursorRect
    {
        int left = 0, top = 0, right = 0, bottom = 0;
        bool valid = false;
        bool hits(int x, int y) const { return valid && x >= left && x < right && y >= top && y < bottom; }
        bool overlaps(const CursorRect& o) const
        {
            return valid && o.valid && left < o.right && o.left < right && top < o.bottom && o.top < bottom;
        }
    };

    // Where scaled UI pixels are written again this frame, under the cursor too (whole 16 x 8
    // tiles): the screen after a zoom or a UI list change, the tiles of gone decoration pixels.
    CursorRect g_uiRepaint;

    // Whether this frame's present loop copied the world under the cursor: the scaled
    // decorations are written there again, as in g_uiRepaint.
    bool g_worldUnderCursor = false;

    // The strategic map, when it covers this frame.
    Element* g_frameCover = nullptr;

    // Where the cursor is on the surface now (the game's save-under rectangle), clipped to it.
    CursorRect cursorOnScreen()
    {
        const int* const r = g_game.cursorRect;
        if (!r || r[2] <= 0 || r[3] <= 0)
            return {};

        CursorRect c;
        c.left = std::max(0, r[0]);
        c.top = std::max(0, r[1]);
        c.right = std::min<int>(Screen::width_, r[0] + std::min(r[2], kCursorPitch));
        c.bottom = std::min<int>(Screen::height_, r[1] + std::min(r[3], kCursorPitch));
        c.valid = c.right > c.left && c.bottom > c.top;
        return c;
    }

    // Where the game keeps a screen pixel its cursor covers.
    Pixel* cursorSavePixel(const int x, const int y)
    {
        return g_game.cursorSaved + (y - g_game.cursorRect[1]) * kCursorPitch + x - g_game.cursorRect[0];
    }

    // The game puts back what it saved when it erases its cursor: make that the screen as it
    // is now, inside `region`.
    void refreshCursorSave(const UIScale::Rect& region)
    {
        const CursorRect c = cursorOnScreen();
        if (!c.valid)
            return;

        const int left = std::max(c.left, region.x), right = std::min(c.right, region.x + region.width);
        const int top = std::max(c.top, region.y), bottom = std::min(c.bottom, region.y + region.height);
        if (right <= left)
            return;

        const auto* const surface = static_cast<const U8*>(g_moduleState->surface.renderer);
        for (int y = top; y < bottom; ++y)
            std::memcpy(cursorSavePixel(left, y),
                surface + static_cast<size_t>(y) * g_moduleState->pitch + left * sizeof(Pixel), (right - left) * sizeof(Pixel));
    }

    // Bilinear taps of a scaled image: screen pixels [first, first + count) along one axis,
    // from the image of `inSize` pixels that starts at logical pixel `origin` of the logical
    // axis (`logical` pixels on `real`). The centre of a screen pixel is at (o + .5) * logical / real.
    struct Tap
    {
        int i0, i1, weight;  // the second tap's weight, 0..256
    };

    void buildTaps(std::vector<Tap>& taps, int first, int count, int real, int logical, int origin, int inSize)
    {
        taps.resize(count);
        for (int n = 0; n < count; ++n)
        {
            float u = (first + n + 0.5f) * logical / real - 0.5f - origin;
            u = std::clamp(u, 0.0f, static_cast<float>(inSize - 1));
            const int i0 = static_cast<int>(u);
            taps[n] = { i0, std::min(i0 + 1, inSize - 1), static_cast<int>((u - i0) * 256 + 0.5f) };
        }
    }

    // Four RGB565 pixels with the weights of their taps (each 0..256). A pixel equal to
    // `key` does not count; the result is false when less than half the weight is left.
    bool blendPixels(const Pixel (&p)[4], int wx, int wy, bool keyed, Pixel key, Pixel& out)
    {
        const int w[4] = { (256 - wx) * (256 - wy), wx * (256 - wy), (256 - wx) * wy, wx * wy };
        int sum = 0, r = 0, g = 0, b = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (keyed && p[i] == key)
                continue;
            sum += w[i];
            r += w[i] * (p[i] >> 11);
            g += w[i] * ((p[i] >> 5) & 63);
            b += w[i] * (p[i] & 31);
        }
        if (sum == 0 || (keyed && sum < 32768))
            return false;
        out = static_cast<Pixel>((((r + sum / 2) / sum) << 11) | (((g + sum / 2) / sum) << 5) | ((b + sum / 2) / sum));
        return true;
    }

    UIScale::Rect UnionRect(const UIScale::Rect& a, const UIScale::Rect& b)
    {
        if (a.width <= 0 || a.height <= 0)
            return b;
        if (b.width <= 0 || b.height <= 0)
            return a;

        const int left = std::min(a.x, b.x);
        const int top = std::min(a.y, b.y);
        const int right = std::max(a.x + a.width, b.x + b.width);
        const int bottom = std::max(a.y + a.height, b.y + b.height);
        return { left, top, right - left, bottom - top };
    }

    // `t` sixteenths of `to`.
    Pixel Blend565(const Pixel from, const Pixel to, const int t)
    {
        const U32 a = (from & 0xF81Fu) | ((from & 0x07E0u) << 16);
        const U32 b = (to & 0xF81Fu) | ((to & 0x07E0u) << 16);
        const U32 blend = ((a * (16 - t) + b * t + 0x01004008u) >> 4) & 0x07E0F81Fu;
        return static_cast<Pixel>((blend & 0xF81Fu) | ((blend >> 16) & 0x07E0u));
    }

    // The map goes back to the screen here this frame. Zoomed, the map's grid is not the
    // screen's.
    void markScreen(const ScaledUi::DrawData& data, const char mask, const int left, const int top, const int right, const int bottom)
    {
        if (LiveZoom::IsActive())
            LiveZoom::MarkScreen(left, top, right, bottom);
        else
            GameDllHooks::sub_10055E00(data.closedAreaGameDataArray, nullptr, mask, left, top, right, bottom);
    }
}

bool ScaledUi::Scaled(const Element* const element)
{
    return UIScale::Active() && element->type != UIFilter::getCustomType() &&
        (!element->uiEventArea || Scales(element->uiEventArea->tag));
}

// A point outside the scaled element maps outside the logical one: the callers' bounds
// checks see it, and a forced handler (a capture) still gets it, as in the original.
void ScaledUi::MapPoint(const Element* const element, int& x, int& y)
{
    if (!Scaled(element))
        return;
    x = UIScale::UnmapX(x + element->leftX, Screen::width_) - element->leftX;
    y = UIScale::UnmapY(y + element->topY, Screen::height_) - element->topY;
}

UIScale::Rect ScaledUi::ElementRect(const Element* const element)
{
    if (Scaled(element))
        return UIScale::MapRect(element->leftX, element->topY, element->rightX, element->bottomY, Screen::width_, Screen::height_);
    return { element->leftX, element->topY, element->rightX - element->leftX + 1, element->bottomY - element->topY + 1 };
}

bool ScaledUi::IsCover(const Element* const element)
{
    return UIScale::Active() && !Scaled(element) && (!element->uiEventArea || element->uiEventArea->tag != 'FILD') &&
        element->leftX <= 0 && element->topY <= 0 &&
        element->rightX >= Screen::width_ - 1 && element->bottomY >= Screen::height_ - 1;
}

// The game shows nothing under it (it owns every tile), so the scaled elements under it stay
// off, whatever path the frame takes. The decorations above it go into its own buffer, scaled
// (PutOverCover).
static Element* findCover(Element* ui)
{
    for (; ui; ui = ui->prev)
        if (ScaledUi::IsCover(ui))
            return ui;
    return nullptr;
}

// A scaled element is drawn whole on each frame (drawElements). It still takes the tiles
// wholly under it, as the original draw takes its own: the list runs top first, and an
// unscaled element below (the strategic map) blits any tile left marked, a pending compose (2)
// included, over the scaled pixels. The partial tiles stay with the map, which puts the scaled
// pixels into its buffer before it blits them (PutOverCover).
void ScaledUi::TakeTiles(const Element* const element, const GameDllHooks::DrawUiElementData& data)
{
    const UIScale::Rect r = ElementRect(element);
    GameDllHooks::GameData tiles{};
    tiles.mask = 0xFF;
    tiles.maskValue = 0xFC;
    tiles.x = (r.x + 15) >> 4;
    tiles.y = (r.y + 7) >> 3;
    tiles.maxX = (r.x + r.width) >> 4;
    tiles.maxY = (r.y + r.height) >> 3;
    if (tiles.maxX > tiles.x && tiles.maxY > tiles.y && data.fn_79900(data.dword_103B708, &tiles))
        while (data.fn_79950(data.dword_103B708, &tiles)) {}
}

// What is scaled above the strategic map, into its buffer where it is about to blit (screen
// pixels, inclusive): the scaled elements over it (as last blitted), then the scaled
// decorations. Its blit then puts them back on the screen, cursor handled, whenever it repaints
// a tile that is not wholly under a scaled element (those it leaves alone, see drawUiElement).
void ScaledUi::PutOverCover(const Element* const cover, int left, int top, int right, int bottom)
{
    const auto put = [&](const UIScale::Rect& box, const Pixel* pixels, int stride, bool keyed)
    {
        const int x0 = std::max({ left, box.x, cover->leftX }), x1 = std::min({ right + 1, box.x + box.width, cover->rightX + 1 });
        const int y0 = std::max({ top, box.y, cover->topY }), y1 = std::min({ bottom + 1, box.y + box.height, cover->bottomY + 1 });
        for (int y = y0; y < y1; ++y)
        {
            const Pixel* const from = pixels + static_cast<size_t>(y - box.y) * stride - box.x;
            Pixel* const to = cover->sprites + static_cast<size_t>(y - cover->topY) * cover->stride - cover->leftX;
            for (int x = x0; x < x1; ++x)
                if (!keyed || from[x] != kKey)
                    to[x] = from[x];
        }
    };

    for (const Element* ui = cover->next; ui; ui = ui->next)
    {
        const auto it = g_lastBlits.find(ui);
        if (it != g_lastBlits.end() && ScaledUi::Scaled(ui))
        {
            const LastBlit& last = it->second;
            put({ last.x, last.y, last.width, last.height }, last.pixels.data(), last.width, false);
        }
    }
    // ponytail: a fading chat line stays whole over the map until it goes (g_decorFade is not
    // carried here); blend with to[x] by its level if that shows.
    if (g_coverDecorBox.width > 0 && g_coverDecor.size() == static_cast<size_t>(Screen::width_) * Screen::height_)
        put(g_coverDecorBox, g_coverDecor.data() + static_cast<size_t>(g_coverDecorBox.y) * Screen::width_ + g_coverDecorBox.x,
            Screen::width_, true);
}

// The element's whole buffer on the surface, nearest pixel. Elements are opaque.
static bool blitElement(const Element* const ui, bool& wroteCursor)
{
    wroteCursor = false;
    const int width = ui->rightX - ui->leftX + 1;
    const int height = ui->bottomY - ui->topY + 1;
    if (!ui->sprites || width <= 0 || height <= 0 || ui->stride < width)
        return false;

    const UIScale::Rect r = ScaledUi::ElementRect(ui);
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
    const int x1 = std::min(Screen::width_, r.x + r.width), y1 = std::min(Screen::height_, r.y + r.height);
    if (x1 <= x0 || y1 <= y0)
        return false;

    static std::vector<Pixel> scaled;
    try
    {
        scaled.resize(static_cast<size_t>(x1 - x0) * (y1 - y0));
    }
    catch (...)
    {
        return false;
    }

    // Bilinear: the buffers are pixel art, and nearest pixel makes uneven strokes at a fractional scale.
    static std::vector<Tap> columns, rows;
    buildTaps(columns, x0, x1 - x0, Screen::width_, UIScale::GetState().logicalWidth, ui->leftX, width);
    buildTaps(rows, y0, y1 - y0, Screen::height_, UIScale::GetState().logicalHeight, ui->topY, height);

    Pixel* out = scaled.data();
    for (const Tap& ty : rows)
    {
        const Pixel* const row0 = ui->sprites + static_cast<size_t>(ty.i0) * ui->stride;
        const Pixel* const row1 = ui->sprites + static_cast<size_t>(ty.i1) * ui->stride;
        for (const Tap& tx : columns)
        {
            const Pixel taps[4] = { row0[tx.i0], row0[tx.i1], row1[tx.i0], row1[tx.i1] };
            Pixel mixed;
            *out++ = blendPixels(taps, tx.weight, ty.weight, false, 0, mixed) ? mixed : taps[0];
        }
    }

    const int w = x1 - x0, h = y1 - y0;
    LastBlit& last = g_lastBlits[ui];
    last.frame = g_uiFrame;

    // The cursor is on the surface over this element: leave its pixels alone while they are the
    // ones written last frame (they are, unless the element changed there).
    const CursorRect cursor = cursorOnScreen();
    const int cl = std::max(x0, cursor.left), ct = std::max(y0, cursor.top);
    const int cr = std::min(x1, cursor.right), cb = std::min(y1, cursor.bottom);
    const bool underCursor = cursor.valid && cr > cl && cb > ct;
    bool keepCursorPixels = false;
    // Not where this frame's present loop copied the world under the cursor: the world is
    // presented under scaled elements (they close no area), so it is there now, not the element.
    if (underCursor && !g_worldUnderCursor && !cursor.overlaps(g_uiRepaint) &&
        last.x == x0 && last.y == y0 && last.width == w && last.height == h)
    {
        keepCursorPixels = true;
        for (int y = ct; y < cb && keepCursorPixels; ++y)
            keepCursorPixels = std::equal(
                scaled.data() + static_cast<size_t>(y - y0) * w + (cl - x0),
                scaled.data() + static_cast<size_t>(y - y0) * w + (cr - x0),
                last.pixels.data() + static_cast<size_t>(y - y0) * w + (cl - x0));
    }

    if (!keepCursorPixels)
        copyToRendererSurfaceRect(0, 0, w, h, x0, y0, w, scaled.data());
    else
    {
        // Above, below, left of and right of the cursor's rectangle.
        const auto part = [&](int left, int top, int right, int bottom)
        {
            if (right > left && bottom > top)
                copyToRendererSurfaceRect(left - x0, top - y0, right - left, bottom - top, left, top, w, scaled.data());
        };
        part(x0, y0, x1, ct);
        part(x0, cb, x1, y1);
        part(x0, ct, cl, cb);
        part(cr, ct, x1, cb);
    }
    if (underCursor && !keepCursorPixels)
    {
        g_cursorDisturbed = true;
        wroteCursor = true;
    }

    last.x = x0;
    last.y = y0;
    last.width = w;
    last.height = h;
    last.pixels = scaled;
    return true;
}

// After the world and the scaled elements: what composeDecor made, on the surface.
static void drawDecor()
{
    if (g_decorBox.width <= 0 || !g_moduleState || !g_moduleState->surface.renderer)
    {
        g_decorLastValid = false;
        g_decorLastBox = {};
        return;
    }

    const int width = Screen::width_;
    const int x0 = g_decorBox.x, x1 = g_decorBox.x + g_decorBox.width;
    const int y0 = g_decorBox.y, y1 = g_decorBox.y + g_decorBox.height;
    auto* const surface = static_cast<uint8_t*>(g_moduleState->surface.renderer);
    const uint32_t pitch = g_moduleState->pitch;

    // As for the elements: what the cursor covers is written only when it changed since the
    // last frame, unless the world went over it this frame.
    const CursorRect cursor = cursorOnScreen();
    for (int y = y0; y < y1; ++y)
    {
        Pixel* const out = reinterpret_cast<Pixel*>(surface + static_cast<size_t>(y) * pitch);
        for (int x = x0; x < x1; ++x)
        {
            const size_t at = static_cast<size_t>(y) * width + x;
            Pixel mixed = g_decorNow[at];
            if (mixed == kKey)
                continue;
            const bool fading = g_decorFade.size() == g_decorNow.size() && g_decorFade[at] != 0;
            if (fading)
                mixed = Blend565(mixed, out[x], g_decorFade[at] >> 1);  // as the vanishing blitter: level / 32 of the world
            if (cursor.hits(x, y))
            {
                // What the game puts back when it erases its cursor must be the decoration,
                // not the world it saved under it (the screen shows that as a hole as soon
                // as the cursor is redrawn in place, and as a trail when it moves).
                Pixel* const saved = cursorSavePixel(x, y);
                if (!fading && !g_cursorDisturbed && !g_worldUnderCursor && !g_uiRepaint.hits(x, y) &&
                    g_decorLastValid && g_decorLast[at] == mixed)
                {
                    // Unchanged: the cursor stays on screen, the game redraws it over its
                    // corrected save-under.
                    if (*saved != mixed)
                    {
                        *saved = mixed;
                        g_cursorDisturbed = true;
                    }
                    continue;
                }
                *saved = mixed;
                g_cursorDisturbed = true;
            }
            out[x] = mixed;
        }
    }

    g_decorLast.swap(g_decorNow);
    g_decorLastBox = g_decorBox;
    g_decorLastValid = true;
}

// Before the present, so that the world can go back first where it must: the decorations
// (in-game menu frame details, chat) of this frame, scaled, into g_decorNow. A decoration
// draws itself at logical positions, into any UI buffer it is given (the zoom presentation
// uses the same callback). Give it a logical-size buffer of the transparent colour (magenta:
// the engine's palette conversion never makes it), then scale the pixels it drew.
// True when some of last frame's scaled pixels are gone: a decoration that changes marks its
// tiles in its own (logical) pixels, not where it was drawn, so its old pixels (a sent chat
// line, a closed input line) are marked here for the world to cover them. Only where they are
// over the world: the scaled elements are blitted whole on each frame, and the surface is on
// screen while the frame is made, so the world presented under them shows as a blink.
// `gone` gets the tiles that held a gone pixel, under the elements too.
static bool composeDecor(const ScaledUi::DrawData& data, Element* const cover, UIScale::Rect& gone)
{
    gone = {};
    const int lw = UIScale::GetState().logicalWidth, lh = UIScale::GetState().logicalHeight;
    const int width = Screen::width_, height = Screen::height_;
    const size_t screenPixels = static_cast<size_t>(width) * height;
    g_decorBox = {};
    if (cover)
        g_decorLastValid = false;
    else
        g_coverDecorBox = {};
    if (!UIScale::Active() || !g_moduleState || !g_moduleState->surface.renderer)
    {
        g_decorLastValid = false;
        g_coverDecorBox = {};
        return false;
    }

    static std::vector<Pixel> scratch;
    static std::vector<U8> levels;  // a fading chat line's pixels: their vanish level (renderer's VanishCapture)
    try
    {
        scratch.assign(static_cast<size_t>(lw) * lh, kKey);
        levels.assign(scratch.size(), 0);
        if (g_decorLast.size() != screenPixels)
            g_decorLastValid = false;
    }
    catch (...)
    {
        g_decorLastValid = false;
        return false;
    }

    Element target{};
    target.sprites = scratch.data();
    target.stride = lw;
    target.rightX = target.clipRight = lw - 1;
    target.bottomY = target.clipBottom = lh - 1;

    // A fading pixel blends with what is under it: here the key, which turns it pink. It is
    // drawn whole instead, with its level, and blended with the world in drawDecor.
    using Fn = void(__thiscall*)(Decor*, Element*);
    g_vanishCapture = { scratch.data(), levels.data(), levels.size(), kKey };
    for (Decor* uiObj = data.uiRenderElem; uiObj; uiObj = uiObj->prev)
        if (!GetUIFilter().shouldIgnoreDecor(uiObj->type) && (!cover || uiObj->type > cover->type))
            reinterpret_cast<Fn>(uiObj->vtable[8])(uiObj, &target);
    g_vanishCapture = {};

    // The logical pixels the decorations drew, as a box, then those on the screen (bilinear,
    // the key not counting; two pixels of margin for the filter).
    int minX = lw, minY = lh, maxX = -1, maxY = -1;
    for (int y = 0; y < lh; ++y)
    {
        const Pixel* const row = scratch.data() + static_cast<size_t>(y) * lw;
        for (int x = 0; x < lw; ++x)
            if (row[x] != kKey)
            {
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
    }

    bool fading = false;
    if (maxX >= 0)
    {
        const int x0 = std::max(0, UIScale::MapX(minX, width) - 2), x1 = std::min(width, UIScale::MapX(maxX + 1, width) + 2);
        const int y0 = std::max(0, UIScale::MapY(minY, height) - 2), y1 = std::min(height, UIScale::MapY(maxY + 1, height) + 2);
        static std::vector<Tap> columns, rows;
        buildTaps(columns, x0, x1 - x0, width, lw, 0, lw);
        buildTaps(rows, y0, y1 - y0, height, lh, 0, lh);
        try
        {
            g_decorNow.assign(screenPixels, kKey);
            g_decorFade.assign(screenPixels, 0);
        }
        catch (...)
        {
            g_decorLastValid = false;
            return false;
        }
        for (int y = y0; y < y1; ++y)
        {
            const Tap& ty = rows[y - y0];
            const Pixel* const row0 = scratch.data() + static_cast<size_t>(ty.i0) * lw;
            const Pixel* const row1 = scratch.data() + static_cast<size_t>(ty.i1) * lw;
            const U8* const fade0 = levels.data() + static_cast<size_t>(ty.i0) * lw;
            const U8* const fade1 = levels.data() + static_cast<size_t>(ty.i1) * lw;
            for (int x = x0; x < x1; ++x)
            {
                const Tap& tx = columns[x - x0];
                const Pixel taps[4] = { row0[tx.i0], row0[tx.i1], row1[tx.i0], row1[tx.i1] };
                Pixel mixed;
                if (blendPixels(taps, tx.weight, ty.weight, true, kKey, mixed))
                {
                    const size_t at = static_cast<size_t>(y) * width + x;
                    g_decorNow[at] = mixed;
                    g_decorFade[at] = std::max({ fade0[tx.i0], fade0[tx.i1], fade1[tx.i0], fade1[tx.i1] });
                    fading |= g_decorFade[at] != 0;
                }
            }
        }
        g_decorBox = { x0, y0, x1 - x0, y1 - y0 };
    }

    // Under the strategic map, only those above it (as the game composes them into an element):
    // the map carries them in its own buffer, so that its own repaints (after this hook, and on
    // the frames that skip it) keep them. It repaints whole, from fresh map pixels, when they change.
    if (cover)
    {
        bool changed = g_decorBox.width > 0 || g_coverDecorBox.width > 0;
        if (g_decorBox.width > 0 && g_coverDecorBox.width > 0 && g_coverDecor.size() == screenPixels)
        {
            changed = false;
            const UIScale::Rect both = UnionRect(g_coverDecorBox, g_decorBox);
            for (int y = both.y; y < both.y + both.height && !changed; ++y)
            {
                const size_t at = static_cast<size_t>(y) * width + both.x;
                changed = !std::equal(g_decorNow.begin() + at, g_decorNow.begin() + at + both.width, g_coverDecor.begin() + at);
            }
        }
        if (changed)
        {
            g_coverDecor.swap(g_decorNow);
            g_coverDecorBox = g_decorBox;
            cover->vtable->fn2(cover);
        }
        g_decorBox = {};  // not drawn over the frame
        return false;
    }

    // The elements drawElements blits.
    static std::vector<UIScale::Rect> elements;
    elements.clear();
    for (Element* ui = *g_game.elements; ui; ui = ui->prev)
        if (!GetUIFilter().shouldIgnore(ui->type) && ScaledUi::Scaled(ui))
            elements.push_back(ScaledUi::ElementRect(ui));
    const auto underElement = [](int x, int y)
    {
        for (const UIScale::Rect& r : elements)
            if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height)
                return true;
        return false;
    };

    // A fading pixel blends with the world under it, which must be this frame's: the world
    // goes back under it on each frame (over the elements, which are blitted whole anyway).
    if (fading)
    {
        const UIScale::Rect& box = g_decorBox;
        for (int ty = box.y & ~7; ty < box.y + box.height; ty += 8)
            for (int tx = box.x & ~15; tx < box.x + box.width; tx += 16)
            {
                bool overWorld = false;
                for (int y = std::max(ty, box.y); y < std::min(ty + 8, box.y + box.height) && !overWorld; ++y)
                    for (int x = std::max(tx, box.x); x < std::min(tx + 16, box.x + box.width) && !overWorld; ++x)
                        overWorld = g_decorFade[static_cast<size_t>(y) * width + x] != 0 && !underElement(x, y);
                if (overWorld)
                    markScreen(data, 16, tx, ty, tx + 15, ty + 7);
            }
    }

    // Both buffers hold the key outside their boxes: compare their union.
    if (!g_decorLastValid || g_decorLastBox.width <= 0)
        return false;
    bool changed = g_decorBox.width <= 0;
    const UIScale::Rect both = UnionRect(g_decorLastBox, g_decorBox);
    for (int y = both.y; y < both.y + both.height && !changed; ++y)
    {
        const size_t at = static_cast<size_t>(y) * width + both.x;
        changed = !std::equal(g_decorNow.begin() + at, g_decorNow.begin() + at + both.width, g_decorLast.begin() + at);
    }
    if (!changed)
        return false;

    // Last frame's pixels, tile by tile (16 x 8): a pixel is gone when this frame draws none there.
    const bool noneNow = g_decorBox.width <= 0;  // g_decorNow is not this frame's then
    const UIScale::Rect& last = g_decorLastBox;
    for (int ty = last.y & ~7; ty < last.y + last.height; ty += 8)
        for (int tx = last.x & ~15; tx < last.x + last.width; tx += 16)
        {
            const int x0 = std::max(tx, last.x), x1 = std::min(tx + 16, last.x + last.width);
            const int y0 = std::max(ty, last.y), y1 = std::min(ty + 8, last.y + last.height);
            bool goneHere = false, overWorld = false;
            for (int y = y0; y < y1 && !overWorld; ++y)
                for (int x = x0; x < x1 && !overWorld; ++x)
                {
                    const size_t at = static_cast<size_t>(y) * width + x;
                    if (g_decorLast[at] == kKey || (!noneNow && g_decorNow[at] != kKey))
                        continue;
                    goneHere = true;
                    overWorld = !underElement(x, y);
                }
            if (overWorld)
                markScreen(data, 16, tx, ty, tx + 15, ty + 7);
            if (goneHere)
                gone = UnionRect(gone, { tx, ty, 16, 8 });
        }
    return gone.width > 0;
}

// After the world is presented. Not marked for the present loop: mask 16 copies the world over the tile.
static void drawElements(Element* const cover)
{
    // Only the elements over the cover, if any (it is not scaled itself).
    Element* lowest = cover ? cover : *g_game.elements;
    while (!cover && lowest && lowest->prev)
        lowest = lowest->prev;

    ++g_uiFrame;
    g_cursorDisturbed = false;
    for (Element* ui = lowest; ui; ui = ui->next)
    {
        bool wroteCursor = false;
        if (GetUIFilter().shouldIgnore(ui->type) || !ScaledUi::Scaled(ui) || !blitElement(ui, wroteCursor))
            continue;

        // What the game restores under its cursor is older than this write. Only an element's
        // pixels are fresh: the surface elsewhere still has the cursor of the last frame.
        if (wroteCursor)
            refreshCursorSave(ScaledUi::ElementRect(ui));
    }

    // Elements that are gone.
    for (auto it = g_lastBlits.begin(); it != g_lastBlits.end();)
        it = it->second.frame == g_uiFrame ? std::next(it) : g_lastBlits.erase(it);

    // The decorations (in-game menu frame details, chat) go over the elements.
    drawDecor();

    // The game redraws its cursor only when told to: tell it when this frame wrote over it.
    if (g_cursorDisturbed)
        *g_game.cursorRedraw = 1;
}

// The game marks the area of an element it adds or removes in its own (logical)
// pixels, which is not where the scaled element was. Redraw the whole screen when
// the list of scaled elements changes. Under the strategic map, the world must not
// come back (this runs after the closed areas, the map re-blits only its marked UI
// tiles, and the world stayed until the map was closed): the map repaints itself
// whole instead, as the game asks every element to on a full UI repaint (+0x04).
static bool repaintOnListChange(const ScaledUi::DrawData& data, Element* const cover)
{
    static uint64_t last = 0;

    uint64_t hash = 0;
    if (UIScale::Active())
    {
        hash = 1469598103934665603ull;
        const auto mix = [&hash](uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
        for (const Element* ui = *g_game.elements; ui; ui = ui->prev)
        {
            if (GetUIFilter().shouldIgnore(ui->type) || !ScaledUi::Scaled(ui))
                continue;
            mix(reinterpret_cast<uintptr_t>(ui));
            mix(static_cast<uint32_t>(ui->leftX));
            mix(static_cast<uint32_t>(ui->topY));
            mix(static_cast<uint32_t>(ui->rightX));
            mix(static_cast<uint32_t>(ui->bottomY));
        }
    }

    if (hash == last)
        return false;
    last = hash;
    if (cover)
        cover->vtable->fn2(cover);
    else
        markScreen(data, 30, 0, 0, Screen::width_ - 1, Screen::height_ - 1);
    return true;
}

// The hint of the element under the cursor (slot after the cursor type; it fills the
// text of the bottom bar), as the original, with the position mapped. `out` is
// type byte + 4 bytes of payload: 2 + text pointer, or 3 + callback, tag and index.
static int __fastcall uiHint(Element* self, void* /*dummy*/, int x, int y, char* out)
{
    if (GetUIFilter().shouldIgnore(self->type))
        return 0;
    ScaledUi::MapPoint(self, x, y);

    using ZoneHint = int(__thiscall*)(GameDllHooks::ZoneHandler*, int, int, char*);
    const auto hint = [](GameDllHooks::ZoneHandler* zone, int zx, int zy, char* buffer)
    {
        return reinterpret_cast<ZoneHint>(reinterpret_cast<void**>(zone->vtable)[0x30 / sizeof(void*)])(zone, zx, zy, buffer);
    };

    // A forced handler (or the zone under the point) that gives no hint leaves the element's own.
    if (self->forced)
    {
        if (hint(self->forced, x, y, out))
            return 1;
    }
    else
    {
        if (x < 0 || x >= self->rightX - self->leftX + 1 || y < 0 || y >= self->bottomY - self->topY + 1)
            return 0;

        const uint8_t zoneId = self->zoneBuffer[y * self->stride + x];
        for (GameDllHooks::ZoneHandler* zone = self->zoneList; zone; zone = zone->next)
            if (zone->zoneId == zoneId)
            {
                if (hint(zone, x, y, out))
                    return 1;
                break;
            }
    }

    const int index = self->var_24;
    if (index == 0)
        return 0;

    if (index > 0)
    {
        out[0] = 2;
        const int text = (*reinterpret_cast<int* const*>(g_game.hintTexts))[index];
        std::memcpy(out + 1, &text, sizeof(text));
        return 1;
    }

    out[0] = 3;
    const int callback = static_cast<int>(reinterpret_cast<uintptr_t>(g_game.hintCallback));
    const int tag = self->uiEventArea->tag;
    const int zero = 0;
    std::memcpy(out + 1, &callback, sizeof(callback));
    std::memcpy(out + 9, &index, sizeof(index));
    std::memcpy(out + 13, &tag, sizeof(tag));
    std::memcpy(out + 17, &zero, sizeof(zero));
    return 1;
}

// An element composes the decorations above it into its own buffer, at their logical place.
// The strategic map is not scaled, so it gets them scaled from composeDecor instead: the list
// is hidden while it composes.
static void __cdecl composeElements()
{
    for (Element* ui = *g_game.elements; ui; ui = ui->prev)
    {
        Decor* const decor = *g_game.decor;
        const bool hide = decor && ScaledUi::IsCover(ui);
        if (hide)
            *g_game.decor = nullptr;
        ui->vtable->fn_A1000(ui);
        if (hide)
            *g_game.decor = decor;
    }
}

// The map copies follow. What has to go back under them is marked first, and the whole frame
// is made off screen: the world, each scaled element whole, then the decorations would show one
// after another (a confirm box blinks off, the never-painted buffer of a covered panel flashes).
void ScaledUi::BeginFrame(const DrawData& data)
{
    g_frameCover = findCover(*g_game.elements);
    const bool listChanged = repaintOnListChange(data, g_frameCover);
    UIScale::Rect gone;
    const bool decorChanged = composeDecor(data, g_frameCover, gone);

    g_worldUnderCursor = false;
    g_uiRepaint = {};
    if (listChanged)
        g_uiRepaint = { 0, 0, Screen::width_, Screen::height_, true };
    else if (decorChanged)
        g_uiRepaint = { gone.x, gone.y, gone.x + gone.width, gone.y + gone.height, true };

    beginOffscreenFrame();
}

void ScaledUi::NoteCopy(const int left, const int top, const int right, const int bottom)
{
    g_worldUnderCursor = g_worldUnderCursor ||
        cursorOnScreen().overlaps({ left, top, right + 1, bottom + 1, true });
}

// The copies put the world over every tile the interface does not close, partial ones
// included, so the scaled elements go on last.
void ScaledUi::EndFrame()
{
    if (g_moduleState->surface.renderer)
        drawElements(g_frameCover);
}

// mov esi, [elements]; then for each: mov eax, [esi]; mov ecx, esi; call [eax+24h]; mov esi, [esi+8]
static std::vector<U8> composeLoopBytes(const void* const elements)
{
    std::vector<U8> code{ 0x8B, 0x35, 0, 0, 0, 0, 0x3B, 0xF7, 0x74, 0x0E, 0x8B, 0x06, 0x8B, 0xCE,
                          0xFF, 0x50, 0x24, 0x8B, 0x76, 0x08, 0x3B, 0xF7, 0x75, 0xF2 };
    std::memcpy(&code[2], &elements, 4);
    return code;
}

FeatureSpec ScaledUi::Feature(const Layout& layout)
{
    return { "interface scale", [a = layout](CodeEdit& code)
    {
        static constexpr U8 kHintStart[]{ 0x53, 0x55, 0x56, 0x8B, 0xF1 };

        g_lastBlits.clear();
        g_decorLastValid = false;
        g_decorBox = g_decorLastBox = g_coverDecorBox = {};

        g_game =
        {
            .elements = code.at<Element*>(a.elements),
            .decor = code.at<Decor*>(a.elements + 4),
            .cursorSaved = code.at<Pixel>(a.cursorSaved),
            .cursorRect = code.at<int>(a.cursorRect),
            .cursorRedraw = code.at<int>(a.cursorRedraw),
            .hintTexts = code.at<int>(a.hintTexts),
            .hintCallback = code.at<void>(a.hintCallback),
        };

        code.call(a.composeLoop, composeLoopBytes(g_game.elements), &composeElements);
        code.bytes(a.hint, kHintStart, reinterpret_cast<void(*)()>(&uiHint));

        const char* const state = code.apply();
        UIScale::Allow(code.ok());
        return state;
    } };
}
