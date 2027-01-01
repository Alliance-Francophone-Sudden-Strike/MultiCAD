// The interface scale (ScaledUi) over a 64x48 screen at x2, and the resolutions. Runs under Wine.
#include "../src/patcher/ScaledUi.cpp"

#include <cstdio>

static int g_failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++g_failures; } } while (0)

using Hooks = GameDllHooks;

static constexpr int kWidth = 64, kHeight = 48;  // the logical screen is 32x24
static constexpr Pixel kWorld = 0x0841, kPanel = 0x2468, kBlock = 0xFFE0, kInk = 0xFFFF, kMap = 0x0123;

static ModuleStateLong g_module;
static std::vector<Pixel> g_surface(kWidth* kHeight, kWorld);
static std::vector<int> g_grid(2 + kRowStrideDwordSize * (kHeight / 8));
static int g_mapRepaints = 0;

static Pixel onScreen(const int x, const int y)
{
    const U8* const rows = static_cast<const U8*>(g_moduleState->surface.renderer);
    return reinterpret_cast<const Pixel*>(rows + y * g_moduleState->pitch)[x];
}

static void fillScreen(const Pixel pixel)
{
    for (int y = 0; y < kHeight; ++y)
    {
        U8* const rows = static_cast<U8*>(g_moduleState->surface.renderer);
        std::fill_n(reinterpret_cast<Pixel*>(rows + y * g_moduleState->pitch), kWidth, pixel);
    }
}

// Every pixel of the 64x48 screen or buffer is `inside` in the box (right, bottom out), else `outside`.
template <typename At>
static bool isBox(At at, const int left, const int top, const int right, const int bottom, const Pixel inside, const Pixel outside)
{
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x)
            if (at(x, y) != (x >= left && x < right && y >= top && y < bottom ? inside : outside))
                return false;
    return true;
}

// The 16x8 screen tiles the frame gives back to the map.
static int markedTiles()
{
    int count = 0;
    for (int y = 0; y < kHeight / 8; ++y)
        for (int x = 0; x < kWidth / 16; ++x)
            count += reinterpret_cast<const char*>(&g_grid[2 + kRowStrideDwordSize * y])[x] != 0;
    return count;
}

// A decoration: a block at logical (4..9, 2..5).
static void __thiscall drawBlock(Hooks::UIRenderElement*, Element* target)
{
    for (int y = 2; y <= 5; ++y)
        std::fill_n(target->sprites + y * target->stride + 4, 6, kBlock);
}

// A chat line that fades: one pixel at logical (20, 12), as the renderer keeps it.
static void __thiscall drawFading(Hooks::UIRenderElement*, Element* target)
{
    const size_t at = 12 * target->stride + 20;
    target->sprites[at] = kInk;
    g_vanishCapture.levels[at] = 16;
}

static void __thiscall repaintMap(Element*) { ++g_mapRepaints; }

static void testResolutions()
{
    const auto fitted = [](const char* value, S32 w, S32 h)
    {
        S32 width = 0, height = 0;
        if (!Screen::ParseResolution(value, width, height))
            return false;
        Screen::ClampToSupported(width, height);
        Screen::RoundToCells(width, height);
        return width == w && height == h;
    };
    CHECK(fitted("1920x1080", 1920, 1080));
    CHECK(fitted("1366x768", 1360, 768));
    CHECK(fitted("1921X1083", 1920, 1080));
    CHECK(fitted("300x200", 640, 480));
    CHECK(fitted("9999x9999", 3840, 2160));
    CHECK(fitted("640x10000", 640, 2160));
    S32 width, height;
    for (const char* const value : { "", "abc", "1920", "x", "0x0", "-5x600", "1920x" })
        CHECK(!Screen::ParseResolution(value, width, height));
}

int main()
{
    testResolutions();

    g_moduleState = &g_module;
    Screen::UpdateSize(kWidth, kHeight);
    g_module.surface.renderer = g_surface.data();
    g_module.pitch = kWidth * sizeof(Pixel);
    g_grid[0] = kWidth / 16;
    g_grid[1] = kHeight / 8;

    Element* elements = nullptr;
    Decor* decor = nullptr;
    std::vector<Pixel> cursorSaved(kCursorPitch * kCursorPitch, kWorld);
    int cursor[4]{}, cursorRedraw = 0;
    g_game = { &elements, &decor, cursorSaved.data(), cursor, &cursorRedraw };

    ScaledUi::DrawData data{};
    data.closedAreaGameDataArray = g_grid.data();
    const auto frame = [&]
    {
        std::fill(g_grid.begin() + 2, g_grid.end(), 0);
        cursorRedraw = 0;
        data.uiRenderElem = decor;
        ScaledUi::BeginFrame(data);
        if (markedTiles())  // the map copies, here whole
        {
            fillScreen(kWorld);
            ScaledUi::NoteCopy(0, 0, kWidth - 1, kHeight - 1);
        }
        ScaledUi::EndFrame();
    };

    // A panel at logical (2..5, 2..5).
    std::vector<Pixel> panelPixels(4 * 4, kPanel);
    Element panel{};
    panel.leftX = panel.topY = 2;
    panel.rightX = panel.bottomY = 5;
    panel.sprites = panelPixels.data();
    panel.stride = 4;

    // No scale: nothing is touched.
    CHECK(!ScaledUi::Scaled(&panel));
    CHECK(ScaledUi::ElementRect(&panel).x == 2 && ScaledUi::ElementRect(&panel).width == 4);

    UIScale::Allow(true);
    UIScale::Set(kWidth / 2, kHeight / 2, kWidth, kHeight);
    CHECK(UIScale::Active());

    // Where it is, and where a click on it goes. The battlefield and the strategic map keep the screen.
    const UIScale::Rect box = ScaledUi::ElementRect(&panel);
    CHECK(box.x == 4 && box.y == 4 && box.width == 8 && box.height == 8);
    int x = 5, y = 7;  // the last but one pixel of the panel, from its logical corner
    ScaledUi::MapPoint(&panel, x, y);
    CHECK(x == (5 + 2) / 2 - 2 && y == (7 + 2) / 2 - 2);
    Hooks::UiEventArea field{};
    for (const int tag : { 'FILD', 'TMAP' })
    {
        field.tag = tag;
        panel.uiEventArea = &field;
        CHECK(!ScaledUi::Scaled(&panel) && ScaledUi::ElementRect(&panel).width == 4);
    }
    panel.uiEventArea = nullptr;

    // It shows at its scaled place, and a new element gives the whole screen back to the map.
    elements = &panel;
    frame();
    CHECK(markedTiles() == 4 * 6);
    CHECK(isBox(onScreen, 4, 4, 12, 12, kPanel, kWorld));
    frame();
    CHECK(markedTiles() == 0 && isBox(onScreen, 4, 4, 12, 12, kPanel, kWorld));

    // The map copied over it (an aircraft passing under the panel): no trail.
    fillScreen(kWorld);
    frame();
    CHECK(isBox(onScreen, 4, 4, 12, 12, kPanel, kWorld));

    // The cursor over it, (6..9, 6..9): unchanged pixels under it are not written again, and what
    // the game puts back when it erases it is the panel.
    cursor[0] = cursor[1] = 6;
    cursor[2] = cursor[3] = 4;
    frame();
    CHECK(cursorRedraw == 0 || *cursorSavePixel(7, 7) == kPanel);
    std::fill(panelPixels.begin(), panelPixels.end(), static_cast<Pixel>(0x1234));
    frame();
    CHECK(cursorRedraw == 1);
    CHECK(onScreen(7, 7) == 0x1234 && *cursorSavePixel(6, 6) == 0x1234 && *cursorSavePixel(9, 9) == 0x1234);
    cursor[2] = cursor[3] = 0;
    std::fill(panelPixels.begin(), panelPixels.end(), kPanel);
    elements = nullptr;
    frame();
    CHECK(isBox(onScreen, 0, 0, 0, 0, 0, kWorld));

    // A decoration scales too, and leaves no ghost when it goes.
    void* blockTable[9]{}, * fadeTable[9]{};
    blockTable[8] = reinterpret_cast<void*>(&drawBlock);
    fadeTable[8] = reinterpret_cast<void*>(&drawFading);
    Decor block{}, fading{};
    block.vtable = blockTable;
    fading.vtable = fadeTable;
    decor = &block;
    frame();
    CHECK(isBox(onScreen, 8, 4, 20, 12, kBlock, kWorld));
    frame();
    CHECK(markedTiles() == 0 && isBox(onScreen, 8, 4, 20, 12, kBlock, kWorld));
    decor = nullptr;
    frame();
    CHECK(markedTiles() > 0 && isBox(onScreen, 0, 0, 0, 0, 0, kWorld));

    // A fading one blends with the world, not with the key (the chat turned pink).
    decor = &fading;
    frame();
    const Pixel mixed = onScreen(41, 25);
    CHECK(mixed != kWorld && mixed != kInk && mixed >> 11 == (mixed & 31));
    for (int i = 0; i < 3; ++i)
        frame();
    CHECK(onScreen(41, 25) == mixed);  // and does not add up over the frames
    decor = nullptr;
    frame();

    // Over the strategic map, which is not scaled: a dialog and a decoration never bring the
    // world back; the map repaints itself and carries both in its own buffer.
    Hooks::UiElementVtable mapTable{};
    mapTable.fn2 = &repaintMap;
    Hooks::UiEventArea tmap{};
    tmap.tag = 'TMAP';
    Element map{};
    map.vtable = &mapTable;
    map.rightX = kWidth - 1;
    map.bottomY = kHeight - 1;
    map.uiEventArea = &tmap;
    CHECK(ScaledUi::IsCover(&map) && !ScaledUi::IsCover(&panel));
    fillScreen(kMap);
    map.next = &panel;
    panel.prev = &map;
    elements = &panel;
    block.type = 1;
    decor = &block;
    frame();
    CHECK(markedTiles() == 0 && g_mapRepaints == 2);  // the list, then the decoration
    frame();
    CHECK(markedTiles() == 0 && g_mapRepaints == 2);
    std::vector<Pixel> mapPixels(kWidth * kHeight, kMap);
    map.sprites = mapPixels.data();
    map.stride = kWidth;
    ScaledUi::PutOverCover(&map, 0, 0, kWidth - 1, kHeight - 1);
    bool carried = true;
    for (y = 0; y < kHeight; ++y)
        for (x = 0; x < kWidth; ++x)
        {
            const bool inBlock = x >= 8 && x < 20 && y >= 4 && y < 12, inPanel = x >= 4 && x < 12 && y >= 4 && y < 12;
            carried &= mapPixels[y * kWidth + x] == (inBlock ? kBlock : inPanel ? kPanel : kMap);
        }
    CHECK(carried);

    std::printf("scaled_ui_test: %s\n", g_failures ? "FAILED" : "ok");
    return g_failures != 0;
}
