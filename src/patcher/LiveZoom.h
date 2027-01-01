#pragma once

#include "PatchTypes.h"

struct ZoomLayout;

// Mouse wheel zoom during a match. The game draws a smaller or larger map view into a layer
// of its own, which is scaled to the screen under the interface, kept at its size.
namespace LiveZoom
{
    FeatureSpec Feature(const ZoomLayout& layout);
    void Uninstall();

    // From the game's message dispatch, on its thread. The zoom changes as the next frame starts.
    bool OnWheel(int delta);

    // Zoomed: the interface closes no map cells.
    bool IsActive();

    // A screen point to where the zoomed picture shows it in the view. False, unchanged, if not zoomed.
    bool ToView(int& x, int& y);

    // How much of the map the zoomed screen shows. False, unchanged, if not zoomed.
    bool ShownSize(int& width, int& height);

    // Button messages, with the window's mouse position: a drag that starts on the battlefield
    // keeps it mapped to the view until the button is up.
    void OnMouseButton(unsigned message, int x, int y);

    // Right after the window's mouse position changes.
    void OnMouseMove();

    // Around the frame's map copies, with the screen locked. True if they go to the world layer;
    // EndWorld then draws it, scaled, if `copied` or the interface moved.
    bool BeginWorld();
    void EndWorld(bool copied);

    // The screen part, right and bottom included, gets the picture again at the next EndWorld.
    void MarkScreen(int left, int top, int right, int bottom);

    // HS2Engine draws the zoom indicator. `size` is the caller's sizeof(Indicator); fields may
    // only be added.
    struct Indicator
    {
        int size;
        int count;     // the levels in reach, the lowest first
        int home;      // the 1x level's index
        int position;  // the zoom on the levels, 256 for each, 0 = the lowest
        int visible;   // [Game] ZoomIndicator, PersistentZoomIndicator, 1.5 s after a zoom input
        int right;     // [Game] ZoomIndicator=right
    };

    // False for any other game dll.
    bool GetIndicator(Indicator& info);

    // Back to 1x, over the battlefield. HS2Engine only.
    void OnMiddleClick();

    // Each copy between them, in view pixels, right and bottom included.
    void NoteCopy(int left, int top, int right, int bottom);
}
