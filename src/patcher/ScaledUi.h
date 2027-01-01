#pragma once

#include "GameDllHooks.h"
#include "PatchTypes.h"
#include "UIFilter.h"
#include "UIScale.h"
#include "ScreenConfig.h"

// Draws and clicks the interface at [Game] UIScale (UIScale.h): the engine lays it out on a
// smaller logical screen, mapped here to the real one. Elements and event areas of the
// battlefield, the strategic map and MultiCAD's own panels keep the real screen.
// HS_2 profile only. With no scale set, every function here leaves the game as it is.
namespace ScaledUi
{
    using Element = GameDllHooks::UiElementBase;
    using DrawData = GameDllHooks::DrawDecorUiElementData;

    struct Layout
    {
        uintptr_t elements;      // the elements' list, the top one first; the decorations' list follows it
        uintptr_t composeLoop;   // the loop that has each element draw itself into its buffer
        uintptr_t hint;          // thiscall (x, y, out): the bottom bar's text for the element under the cursor
        uintptr_t hintTexts;
        uintptr_t hintCallback;

        uintptr_t cursorSaved;   // what the game keeps under its cursor, in 64 px rows
        uintptr_t cursorRect;    // its x, y, width, height
        uintptr_t cursorRedraw;
    };

    FeatureSpec Feature(const Layout& layout);

    inline bool Scales(const int tag)
    {
        return UIScale::Active() && tag != 'FILD' && tag != 'TMAP' && tag != UIFilter::getCustomTag();
    }

    // An event area on the real screen.
    inline UIScale::Rect AreaRect(const int tag, const int x, const int y, const int width, const int height)
    {
        if (Scales(tag) && width > 0 && height > 0)
            return UIScale::MapRect(x, y, x + width - 1, y + height - 1, Screen::width_, Screen::height_);
        return { x, y, width, height };
    }

    // A screen point to the area's own pixels.
    inline void ToArea(const int tag, const int left, const int top, int& x, int& y)
    {
        if (Scales(tag))
        {
            x = UIScale::UnmapX(x, Screen::width_);
            y = UIScale::UnmapY(y, Screen::height_);
        }
        x -= left;
        y -= top;
    }

    bool Scaled(const Element* element);
    UIScale::Rect ElementRect(const Element* element);

    // The game gives a position from the logical left-top; the mouse is on the real screen.
    void MapPoint(const Element* element, int& x, int& y);

    // The topmost unscaled element that covers the screen: the strategic map.
    bool IsCover(const Element* element);

    // drawUiElement, for a scaled element.
    void TakeTiles(const Element* element, const GameDllHooks::DrawUiElementData& data);

    // What is scaled above the strategic map, into its buffer where it is about to blit.
    void PutOverCover(const Element* cover, int left, int top, int right, int bottom);

    // Around the frame's map copies, with the screen locked; only while UIScale::Active().
    void BeginFrame(const DrawData& data);
    void NoteCopy(int left, int top, int right, int bottom);
    void EndFrame();
}
