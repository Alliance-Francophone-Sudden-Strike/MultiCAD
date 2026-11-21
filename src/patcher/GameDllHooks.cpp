#include "pch.h"
#include "GameDllHooks.h"
#include "renderer.h"
#include "UiFilter.h"
#include "types.h"
#include "ZoomIndicator.h"
#include "WorldIsolationTraits.h"
#include "GameIni.h"
#include "DllVersionDetector.h"

#include <bit>

namespace
{
    std::array<std::array<uintptr_t, 4>, kMaxIsolationUi> g_isolationUiTables{};
    std::array<std::array<uintptr_t, 6>, kMaxIsolationDecor> g_isolationDecorTables{};
    void** g_isolationDecorHead = nullptr;
    uintptr_t* g_isolationCursorDraw = nullptr;
    uintptr_t g_isolationFog = 0;
    uintptr_t g_isolationFirst = 0;
    uintptr_t g_isolationNext = 0;

    template<size_t N, size_t M>
    bool KnownIsolationTable(const void* table, const std::array<std::array<uintptr_t, N>, M>& known,
                             const std::array<size_t, N - 1>& slots)
    {
        for (const auto& entry : known)
            if (entry[0] && entry[0] == reinterpret_cast<uintptr_t>(table))
            {
                const auto* functions = static_cast<const uintptr_t*>(table);
                for (size_t i = 0; i < slots.size(); ++i)
                    if (functions[slots[i]] != entry[i + 1])
                        return false;
                return true;
            }
        return false;
    }

    bool KnownIsolationCursor()
    {
        if (!g_isolationCursorDraw)
            return false;
        const uintptr_t draw = *g_isolationCursorDraw;
        const uintptr_t known[] = {
            0,
            reinterpret_cast<uintptr_t>(&drawMainSurfacePaletteSpriteStencil),
            reinterpret_cast<uintptr_t>(&drawMainSurfacePaletteSpriteCompact),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceVanishingPaletteSprite),
            reinterpret_cast<uintptr_t>(&drawMainSurfacePaletteSprite),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceSprite),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceAnimationSprite),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceAnimationSpriteStencil),
            reinterpret_cast<uintptr_t>(&drawMainSurfacePaletteSpriteFrontStencil),
            reinterpret_cast<uintptr_t>(&drawMainSurfacePaletteSpriteBackStencil),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceShadowSprite),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceAdjustedSprite),
            reinterpret_cast<uintptr_t>(&drawMainSurfaceActualSprite)
        };
        return std::find(std::begin(known), std::end(known), draw) != std::end(known);
    }

    // The battlefield and the strategic map use the real screen.
    bool isScalableUiTag(int tag)
    {
        return tag != 'FILD' && tag != 'TMAP' && tag != UIFilter::getCustomTag();
    }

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
    // Where each decoration buffer holds anything but the key (0 for g_decorFade): the next
    // frame clears only that box, not the whole frame. The boxes swap with the buffers.
    Zoom::Rect g_decorNowContent, g_decorLastContent, g_coverDecorContent, g_decorFadeContent;

    template<typename T>
    void fillRect(std::vector<T>& buffer, const Zoom::Rect& box, T value, int stride)
    {
        for (int y = box.y; y < box.y + box.height; ++y)
            std::fill_n(buffer.begin() + static_cast<size_t>(y) * stride + box.x, box.width, value);
    }
    bool g_decorLastValid = false;
    Zoom::Rect g_decorBox, g_decorLastBox;
    // Under the strategic map: the scaled decorations above it (key elsewhere), which the map
    // carries in its own buffer (drawUiElement), and their box.
    std::vector<Pixel> g_coverDecor;
    Zoom::Rect g_coverDecorBox;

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
    int* g_wndMouse = nullptr;  // the game's mouse position (x, y), as dispatchWndMessage writes it
    // Where its last mouse message put it: the screen plus the crop offset before the first
    // battlefield frame, the screen in native mode, the frame below 1x (dispatchWndMessage).
    enum class MouseSpace { Crop, Native, Frame };
    MouseSpace g_wndMouseSpace = MouseSpace::Native;

    // Whether this frame's present loop copied the world under the cursor: the scaled
    // decorations are written there again, as in g_uiRepaint.
    bool g_worldUnderCursor = false;

    // The minimap/strategic-map viewport rectangles were redrawn for a zoom or pan change
    // (prepareUiElements): repaint the whole screen, or the old rectangle stays on it.
    bool g_viewportRepaint = false;

    // Where the cursor is on the surface now (the game's save-under rectangle).
    CursorRect cursorRectOf(const int* x, const int* y, const int* width, const int* height)
    {
        CursorRect c;
        c.valid = Zoom::GetState().cursorSaveRect(Screen::width_, Screen::height_, x, y, width, height,
            c.left, c.top, c.right, c.bottom);
        return c;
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
        // View mode (HS2Engine zoom out): the frame is reduced back to the logical size at present, taking screen
        // pixel MapX(p) for logical pixel p. Fill each logical pixel's span with that pixel alone,
        // so the round trip gives the UI 1:1 (bilinear would blend it with its neighbour).
        if (Screen::ViewMode())
        {
            for (int n = 0; n < count; ++n)
            {
                const int p = static_cast<int>(((first + n + 1LL) * logical - 1) / real) - origin;
                const int i0 = std::clamp(p, 0, inSize - 1);
                taps[n] = { i0, i0, 0 };
            }
            return;
        }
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
        // All the weight on the first tap (the view mode's taps, an aligned pixel): the same
        // result as below, without the divisions.
        if (wx == 0 && wy == 0)
        {
            if (keyed && p[0] == key)
                return false;
            out = p[0];
            return true;
        }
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

    // Alt alone, or AltGr (right Alt, which Windows reports with Ctrl).
    bool altOnly()
    {
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool rightAlt = (GetKeyState(VK_RMENU) & 0x8000) != 0;
        return alt && !shift && (!ctrl || rightAlt);
    }

    Zoom::Rect UnionRect(const Zoom::Rect& a, const Zoom::Rect& b)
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

}

bool GameDllHooks::KnownIsolationDecor(const UIRenderElement* element)
{
    return KnownIsolationTable(element->vtable, g_isolationDecorTables, {1, 2, 6, 7, 8});
}

bool GameDllHooks::KnownIsolationUi(const UiElementBase* element)
{
    if (!g_isolationDecorHead ||
        !KnownIsolationTable(element->vtable, g_isolationUiTables, {9, 11, 12}))
        return false;
    for (auto* decor = static_cast<UIRenderElement*>(*g_isolationDecorHead); decor; decor = decor->prev)
        if (!KnownIsolationDecor(decor))
            return false;
    return true;
}


void GameDllHooks::configureWorldIsolation(GameVersion version)
{
    g_isolationUiTables = {};
    g_isolationDecorTables = {};
    g_isolationDecorHead = nullptr;
    g_isolationCursorDraw = nullptr;
    g_isolationFog = g_isolationFirst = g_isolationNext = 0;

    const WorldIsolationAddresses* addresses = TryGetWorldIsolationAddresses(version);
    if (!addresses || !globals_)
        return;

    g_isolationUiTables = addresses->ui;
    g_isolationDecorTables = addresses->decor;
    for (auto& entry : g_isolationUiTables)
        if (entry[0])
            for (auto& address : entry)
                address = reinterpret_cast<uintptr_t>(globals_->getPtr<void>(address));
    for (auto& entry : g_isolationDecorTables)
        if (entry[0])
            for (auto& address : entry)
                address = reinterpret_cast<uintptr_t>(globals_->getPtr<void>(address));

    g_isolationDecorHead = globals_->getPtr<void*>(addresses->decorHead);
    g_isolationCursorDraw = globals_->getPtr<uintptr_t>(addresses->cursorDraw);
    g_isolationFog = reinterpret_cast<uintptr_t>(globals_->getPtr<void>(addresses->fnBlendMainWithWarFog));
    g_isolationFirst = reinterpret_cast<uintptr_t>(globals_->getPtr<void>(addresses->fnGetFirstDecorUi));
    g_isolationNext = reinterpret_cast<uintptr_t>(globals_->getPtr<void>(addresses->fnGetNextDecorUi));
}

int __declspec(noinline) __fastcall GameDllHooks::sub_1001D240(GameData5* self, void* /*dummy*/, int** a2)
{
    if (!self || !a2 || !a2[1] || !self->param_04)
        return 0;

    const int flags = a2[1][8];
    const uint8_t a2_byte28 = *((uint8_t*)a2 + 28);

    if (self->param_B3
        || (self->param_1A & 1) != 0
        || self->param_B8[0]
        || self->param_1C != a2_byte28 && (flags & 0x4000000) == 0
        || !(*(int(__thiscall**)(int*, int*))(*self->param_04 + 48))(self->param_04, a2[1]))
    {
        return 0;
    }

    if ((flags & 0x4200000) != 0)
    {
        if (self->param_17A >= self->param_04[0x51D])
            return 0;
    }
    else if ((flags & 0x1000000) == 0 || self->param_17A + 2 > self->param_04[1309])
    {
        return 0;
    }

    return 1;
}


// The stock routine re-reads the head after each unlink and dereferences it
// before testing for kObjRefNone, so emptying the list indexes entries[0xFFFF]
// and reads ~0x6FFF9 bytes past the array (crash at Game_Dll+0x30EE9). The tail
// of its second pass repeats the mistake, which is why both passes are
// reimplemented here instead of the deref being patched in place.
void GameDllHooks::unlinkObjectRefs(uint16_t* head, uint32_t object, const ObjectRefListData& data)
{
    ObjectRefEntry* const entries = data.entries;

    if (!head || !entries)
        return;

    // Strip matching nodes off the front of the list.
    for (uint16_t idx = *head; idx != kObjRefNone; idx = *head)
    {
        ObjectRefEntry& entry = entries[idx];

        if ((entry.flags & kObjRefInUse) == 0 || entry.object != object)
            break;

        *head = entry.next;
        entry.next = data.freeHead;
        data.freeHead = idx;
    }

    // Walk what is left, unlinking matches behind `prev`.
    uint16_t prev = *head;
    if (prev == kObjRefNone)
        return;

    for (uint16_t cur = entries[prev].next; cur != kObjRefNone; )
    {
        ObjectRefEntry& entry = entries[cur];

        if ((entry.flags & kObjRefInUse) != 0 && entry.object == object)
        {
            entries[prev].next = entry.next;
            entry.next = data.freeHead;
            data.freeHead = cur;
        }

        const uint16_t next = entries[prev].next;
        if (next == kObjRefNone)
            return;

        prev = next;
        cur = entries[prev].next;
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10030E80(uint16_t* self, void* /*dummy*/, uint32_t object)
{
    auto* const g = globals_;

    ObjectRefListData data
    {
        g->getValue<ObjectRefEntry*>(0xB31E8),
        *g->getPtr<uint16_t>(0xB31E0)
    };

    unlinkObjectRefs(self, object, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10031A40(uint16_t* self, void* /*dummy*/, uint32_t object)
{
    auto* const g = globals_;

    ObjectRefListData data
    {
        g->getValue<ObjectRefEntry*>(0xB3238),
        *g->getPtr<uint16_t>(0xB3230)
    };

    unlinkObjectRefs(self, object, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10031DE0(uint16_t* self, void* /*dummy*/, uint32_t object)
{
    auto* const g = globals_;

    ObjectRefListData data
    {
        g->getValue<ObjectRefEntry*>(0xB71E8),
        *g->getPtr<uint16_t>(0xB71E0)
    };

    unlinkObjectRefs(self, object, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10031DF0(uint16_t* self, void* /*dummy*/, uint32_t object)
{
    auto* const g = globals_;

    ObjectRefListData data
    {
        g->getValue<ObjectRefEntry*>(0xB31C8),
        *g->getPtr<uint16_t>(0xB31C0)
    };

    unlinkObjectRefs(self, object, data);
}

void __declspec(noinline) __cdecl GameDllHooks::sub_1003E7B0(UnkEntry* a1, int a2, int* a3, int a4)
{
    auto* const g = globals_;

    SomeRandCalcData data
    {
        a1,
        a2,
        a3,
        a4,
        g->getFn<int(__thiscall)(UnkEntry*, int)>(0x2560),
        *g->getPtr<int>(0x295144)
    };

    someRandCalc(data);
}

void __declspec(noinline) __cdecl GameDllHooks::sub_1003E7B0_de(UnkEntry* a1, int a2, int* a3, int a4)
{
    auto* const g = globals_;

    SomeRandCalcData data
    {
        a1,
        a2,
        a3,
        a4,
        g->getFn<int(__thiscall)(UnkEntry*, int)>(0x2650),
        *g->getPtr<int>(0x295110)
    };

    someRandCalc(data);
}

void __declspec(noinline) __cdecl GameDllHooks::sub_1003E7B0_fr(UnkEntry* a1, int a2, int* a3, int a4)
{
    auto* const g = globals_;

    SomeRandCalcData data
    {
        a1,
        a2,
        a3,
        a4,
        g->getFn<int(__thiscall)(UnkEntry*, int)>(0x2650),
        *g->getPtr<int>(0x299130)
    };

    someRandCalc(data);
}


void __declspec(noinline) __fastcall GameDllHooks::sub_10055A20(uint32_t* buffer, void* /*dummy*/, int shiftX, int shiftY)
{
    static constexpr uint32_t BUFFER_OFFSET = 8;

    const int rowBytes = (int)buffer[0];    // number of useful bytes in line
    const int height = (int)buffer[1];      // number of line
    const int colShift = shiftX >> 4;       // how many bytes to move in line
    const int rowShift = shiftY >> 3;       // how many lines to move

    // Quick check: if the shift completely takes the image out of bounds -> zero the entire buffer
    if (colShift > rowBytes || rowShift > height || -colShift > rowBytes || -rowShift > height)
    {
        // Zero out the useful part of each line
        for (int r = 0; r < height; ++r)
        {
            uint8_t* dest = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + r * kRowStrideByteSize;
            std::memset(dest, 0, (size_t)rowBytes);
        }
        return;
    }

    // Calculate the copy range inside the line
    const int absColShift = (colShift >= 0) ? colShift : -colShift;
    const int copyLen = rowBytes - absColShift; // Number of bytes to be copied from source to dest

    // If there are no useful bytes to copy, just zero everything within the destination area
    if (copyLen <= 0)
    {
        for (int r = 0; r < height; ++r)
        {
            uint8_t* dest = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + r * kRowStrideByteSize;
            std::memset(dest, 0, (size_t)rowBytes);
        }
        return;
    }

    // We choose the direction of traversal of lines so as not to overwrite the original lines before reading:
    // - if dest > src - iterate from bottom to top
    // - otherwise - iterate from top to bottom
    if (rowShift > 0)
    {
        // process from bottom to top
        for (int destR = height - 1; destR >= 0; --destR)
        {
            int srcR = destR - rowShift;

            uint8_t* dest = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + destR * kRowStrideByteSize;

            if (srcR < 0 || srcR >= height)
            {
                // No source - just zero the line
                std::memset(dest, 0, (size_t)rowBytes);
                continue;
            }

            uint8_t* src = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + srcR * kRowStrideByteSize;

            if (colShift >= 0)
            {
                // Copy src[0 .. copyLen-1] -> dest[colShift .. colShift+copyLen-1]
                std::memmove(dest + colShift, src, (size_t)copyLen);
                // Clear left prefix
                if (colShift > 0)
                    std::memset(dest, 0, (size_t)colShift);
            }
            else
            {
                // colShift < 0: copy src[absColShift .. absColShift+copyLen-1] -> dest[0 .. copyLen-1]
                std::memmove(dest, src + absColShift, (size_t)copyLen);
                // Clear right suffix
                if (absColShift > 0)
                    std::memset(dest + copyLen, 0, (size_t)absColShift);
            }
        }
    }
    else if (rowShift < 0)
    {
        // Process from top to bottom
        for (int destR = 0; destR < height; ++destR)
        {
            int srcR = destR - rowShift; // Since rowShift < 0, srcR > destR

            uint8_t* dest = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + destR * kRowStrideByteSize;

            if (srcR < 0 || srcR >= height)
            {
                std::memset(dest, 0, (size_t)rowBytes);
                continue;
            }

            uint8_t* src = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + srcR * kRowStrideByteSize;

            if (colShift >= 0)
            {
                std::memmove(dest + colShift, src, (size_t)copyLen);
                if (colShift > 0) std::memset(dest, 0, (size_t)colShift);
            }
            else
            {
                std::memmove(dest, src + absColShift, (size_t)copyLen);
                if (absColShift > 0) std::memset(dest + copyLen, 0, (size_t)absColShift);
            }
        }
    }
    else
    {
        // rowShift == 0: no line shifting - just copy in any direction
        for (int destR = 0; destR < height; ++destR)
        {
            uint8_t* dest = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + destR * kRowStrideByteSize;
            uint8_t* src = reinterpret_cast<uint8_t*>(buffer) + BUFFER_OFFSET + destR * kRowStrideByteSize;

            if (colShift >= 0)
            {
                std::memmove(dest + colShift, src, (size_t)copyLen);
                if (colShift > 0) std::memset(dest, 0, (size_t)colShift);
            }
            else
            {
                std::memmove(dest, src + absColShift, (size_t)copyLen);
                if (absColShift > 0) std::memset(dest + copyLen, 0, (size_t)absColShift);
            }
        }
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10055DC0(uint32_t* input)
{
    if (input[1] == 0)
        return;

    for (U32 i = 0, *v2 = &input[2]; i < input[1]; ++i)
    {
        memset(v2, 0, input[0]);
        v2 += kRowStrideDwordSize;
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10055E00(int* input, void* /*dummy*/, char a2, int a3, int a4, int a5, int a6)
{
    int v6 = a3 >> 4;
    int v7 = a6 >> 3;
    int v8 = a5 >> 4;
    int v9 = a4 >> 3;

    if (v6 < 0)
        v6 = 0;
    else if (v6 >= input[0])
        return;

    if (v9 < 0)
        v9 = 0;
    else if (v9 >= input[1])
        return;

    if (v8 < 0)
        return;
    else if (v8 >= input[0])
        v8 = input[0] - 1;

    if (v7 < 0)
        return;
    else if (v7 >= input[1])
        v7 = input[1] - 1;

    int v11 = v7 - v9 + 1;
    if (v11)
    {
        char* v12 = (char*)&input[kRowStrideDwordSize * v9 + 2] + v6;
        const int v13 = v8 - v6 + 1;
        do
        {
            if (v13)
            {
                int v15 = v13;
                do
                {
                    *v12++ |= a2;
                    --v15;
                } while (v15);
            }
            v12 += kRowStrideByteSize - v13;
            --v11;
        } while (v11);
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10055E90(int* input, void* /*dummy*/, char a2, int a3, int a4, __int16* a5)
{
    int v5 = *a5;
    int v6 = a5[1];
    int v7 = v6 + a5[3] + a4 - 1;
    int v8 = v6 + a4;
    int v9 = (v5 + a3) >> 4;
    int v10 = v7 >> 3;
    int v11 = (v5 + a5[2] + a3 - 1) >> 4;
    int v12 = v8 >> 3;

    if (v9 < 0)
        v9 = 0;
    else if (v9 >= *input)
        return;

    if (v12 < 0)
        v12 = 0;
    else if (v12 >= input[1])
        return;

    if (v11 < 0)
        return;
    else if (v11 >= *input)
        v11 = *input - 1;

    int v13 = input[1];
    if (v10 < 0)
        return;
    else if (v10 >= v13) v10 = v13 - 1;

    int v14 = v10 - v12 + 1;
    char* v15 = (char*)&input[kRowStrideDwordSize * v12 + 2] + v9;
    int v16 = v11 - v9 + 1;

    if (v14)
    {
        int v17 = v14;
        do
        {
            if (v16)
            {
                int v18 = v16;
                do
                {
                    *v15++ |= a2;
                    --v18;
                } while (v18);
            }
            v15 += kRowStrideByteSize - v16;
            --v17;
        } while (v17);
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10055F40(int* input, void* /*dummy*/, char a2, int a3, int a4, int a5, int a6)
{
    int v6 = a3 >> 4;
    int v7 = a6 >> 3;
    int v8 = a5 >> 4;
    int v9 = a4 >> 3;

    if (v6 < 0)
        v6 = 0;
    else if (v6 >= *input)
        return;

    if (v9 < 0)
        v9 = 0;
    else if (v9 >= input[1])
        return;

    if (v8 < 0)
        return;
    else if (v8 >= *input)
        v8 = *input - 1;

    int v10 = input[1];
    if (v7 < 0)
        return;
    else if (v7 >= v10)
        v7 = v10 - 1;

    char* v11 = (char*)&input[kRowStrideDwordSize * v9 + 2] + v6;
    int v12 = v8 - v6 + 1;
    int v13 = v7 - v9 + 1;

    if (v13)
    {
        int v14 = v13;
        do
        {
            if (v12)
            {
                int v15 = v12;
                do
                {
                    *v11++ &= -1 - a2;
                    --v15;
                } while (v15);
            }
            v11 += kRowStrideByteSize - v12;
            --v14;
        } while (v14);
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_10055FE0(int* input, void* /*dummy*/, char a2)
{
    const int width = input[0];
    const int height = input[1];
    if (height <= 0)
        return;

    const uint8_t clearMask = static_cast<uint8_t>(~a2);
    uint8_t* row = reinterpret_cast<uint8_t*>(input + 2);

    for (int r = 0; r < height; ++r)
    {
        for (int i = 0; i < width; ++i)
            row[i] &= clearMask;
        row += kRowStrideByteSize;
    }
}

// True iff (p[i] & mask) == mask for all i in [lo, hi], a native word at a time (SWAR).
static inline bool spanAllMasked(const uint8_t* p, int lo, int hi, uint8_t mask)
{
    constexpr int W = static_cast<int>(sizeof(size_t));
    const size_t ones = static_cast<size_t>(-1) / 0xFF;     // 0x01010101.. repunit
    const size_t maskB = static_cast<size_t>(mask) * ones;  // mask broadcast to every byte
    int i = lo;
    for (; i + W <= hi + 1; i += W)
    {
        size_t w;
        std::memcpy(&w, p + i, sizeof(w));
        if ((w & maskB) != maskB)
            return false;
    }
    for (; i <= hi; ++i)
        if ((mask & p[i]) != mask)
            return false;
    return true;
}

// True iff (p[i] & mask) != 0 for all i in [lo, hi], a native word at a time (has-zero-byte SWAR).
static inline bool spanAllHaveMask(const uint8_t* p, int lo, int hi, uint8_t mask)
{
    constexpr int W = static_cast<int>(sizeof(size_t));
    const size_t ones = static_cast<size_t>(-1) / 0xFF;     // 0x01010101.. repunit
    const size_t high = ones * 0x80;                        // 0x80808080..
    const size_t maskB = static_cast<size_t>(mask) * ones;
    int i = lo;
    for (; i + W <= hi + 1; i += W)
    {
        size_t w;
        std::memcpy(&w, p + i, sizeof(w));
        const size_t t = w & maskB;                         // per-byte p[i] & mask
        if ((t - ones) & ~t & high)                         // any zero byte -> some (p[i]&mask)==0
            return false;
    }
    for (; i <= hi; ++i)
        if ((p[i] & mask) == 0)
            return false;
    return true;
}

// First i in [lo, hiExcl) with (p[i] & mask) == mask, else hiExcl. Skips a native
// word of non-matching cells at a time (hasvalue SWAR), then pinpoints scalar.
static inline int findFirstAllMasked(const uint8_t* p, int lo, int hiExcl, uint8_t mask)
{
    constexpr int W = static_cast<int>(sizeof(size_t));
    const size_t ones = static_cast<size_t>(-1) / 0xFF;
    const size_t high = ones * 0x80;
    const size_t maskB = static_cast<size_t>(mask) * ones;
    int i = lo;
    for (; i + W <= hiExcl; i += W)
    {
        size_t w;
        std::memcpy(&w, p + i, sizeof(w));
        const size_t x = (w & maskB) ^ maskB;               // zero byte where (p[i]&mask)==mask
        if ((x - ones) & ~x & high)
            for (int j = i; j < i + W; ++j)
                if ((mask & p[j]) == mask)
                    return j;
    }
    for (; i < hiExcl; ++i)
        if ((mask & p[i]) == mask)
            return i;
    return hiExcl;
}

// First i in [lo, hiExcl) with (p[i] & mask) != 0, else hiExcl. Skips words with
// no matching cell (mask broadcast), then pinpoints scalar.
static inline int findFirstAnyMasked(const uint8_t* p, int lo, int hiExcl, uint8_t mask)
{
    constexpr int W = static_cast<int>(sizeof(size_t));
    const size_t ones = static_cast<size_t>(-1) / 0xFF;
    const size_t maskB = static_cast<size_t>(mask) * ones;
    int i = lo;
    for (; i + W <= hiExcl; i += W)
    {
        size_t w;
        std::memcpy(&w, p + i, sizeof(w));
        if ((w & maskB) != 0)
            for (int j = i; j < i + W; ++j)
                if ((p[j] & mask) != 0)
                    return j;
    }
    for (; i < hiExcl; ++i)
        if ((p[i] & mask) != 0)
            return i;
    return hiExcl;
}

int  __declspec(noinline) __fastcall GameDllHooks::sub_10056030(uint8_t* input, void* /*dummy*/, int x, int y, GameData* const gd)
{
    const int maxX = gd->maxX;
    const int maxY = gd->maxY;
    const uint8_t mask = gd->mask;
    const uint8_t maskValue = gd->maskValue;

    if (y >= maxY)
        return 0;

    uint8_t* line = &input[kRowStrideByteSize * y + 8];

    for (;;)
    {
        while (x >= maxX)
        {
            if (++y >= maxY)
                return 0;
            x = gd->x;
            line += kRowStrideByteSize;
        }
        x = findFirstAnyMasked(line, x, maxX, mask);
        if (x < maxX)
            break;
    }

    line[x] &= maskValue;

    int v11 = x + 1;
    if (v11 < maxX)
    {
        do
        {
            uint8_t v13 = line[v11];
            if ((v13 & mask) == 0)
                break;
            line[v11++] = maskValue & v13;
        } while (v11 < maxX);
    }

    int v14 = v11 - 1;
    int v15 = y + 1;

    if (v15 < maxY)
    {
        uint8_t* nextLine = line + kRowStrideByteSize;
        uint8_t* ptrMask = &input[kRowStrideByteSize * v15 + 9 + v14];

        while (v15 < maxY)
        {
            if (!spanAllHaveMask(nextLine, x, v14, mask))
                goto doneMasking;

            bool cond1 = (x <= gd->x) || ((nextLine[x - 1] & mask) == 0);
            bool cond2 = (v14 >= (gd->maxX - 1)) || ((*ptrMask & mask) == 0);

            if (cond1 && cond2)
            {
                for (int j = x; j <= v14; ++j)
                    nextLine[j] &= maskValue;

                ptrMask += kRowStrideByteSize;
                nextLine += kRowStrideByteSize;

                ++v15;
                if (v15 < maxY)
                    continue;
            }

            break;
        }
    }

doneMasking:
    gd->alignX = 16 * x;
    gd->alignY = 8 * y;
    gd->allowX = 16 * v14 + 15;
    gd->allowY = 8 * v15 - 1;

    return 1;
}

int  __declspec(noinline) __fastcall GameDllHooks::sub_10056170(uint8_t* input, void* /*dummy*/, int x, int y, GameData* const gd)
{
    const int maxX = gd->maxX;
    const int maxY = gd->maxY;
    const uint8_t mask = gd->mask;
    const uint8_t maskValue = gd->maskValue;

    if (y >= maxY)
        return 0;

    uint8_t* line = &input[kRowStrideByteSize * y + 8];

    for (;;)
    {
        while (x >= maxX)
        {
            if (++y >= maxY)
                return 0;
            x = gd->x;
            line += kRowStrideByteSize;
        }
        x = findFirstAllMasked(line, x, maxX, mask);
        if (x < maxX)
            break;
    }

    line[x] &= maskValue;

    int v10 = x + 1;
    if (v10 < maxX)
    {
        do
        {
            if ((mask & line[v10]) != mask)
                break;
            line[v10++] &= maskValue;
        } while (v10 < maxX);
    }

    int v13 = v10 - 1;
    int v12 = y + 1;

    if (v12 < maxY)
    {
        uint8_t* nextLine = line + kRowStrideByteSize;
        uint8_t* ptrMask = nextLine + 1 + v13;

        while (v12 < maxY)
        {
            if (!spanAllMasked(nextLine, x, v13, mask))
                goto doneMasking;

            bool cond1 = (x <= gd->x) || ((mask & nextLine[x - 1]) != mask);
            bool cond2 = (v13 >= maxX - 1) || ((*ptrMask & mask) != mask);

            if (cond1 && cond2)
            {
                for (int i = x; i <= v13; ++i)
                    nextLine[i] &= maskValue;

                ptrMask += kRowStrideByteSize;
                nextLine += kRowStrideByteSize;

                ++v12;
                continue;
            }
            break;
        }
    }

doneMasking:
    gd->alignX = 16 * x;
    gd->alignY = 8 * y;
    gd->allowX = 16 * v13 + 15;
    gd->allowY = 8 * v12 - 1;

    return 1;
}

int  __declspec(noinline) __fastcall GameDllHooks::sub_100563B0(uint8_t* input, void* /*dummy*/, int x, int y, GameData2* const gd)
{
    const uint8_t mask = gd->mask;
    const uint8_t maskValue = gd->maskValue;
    const uint8_t combinedMask = mask | maskValue;
    const uint8_t clearMask = static_cast<uint8_t>(-1 - combinedMask);

    const int maxX = gd->maxX;
    const int maxY = gd->maxY;

    if (y >= maxY)
        return 0;

    uint8_t* line = &input[kRowStrideByteSize * y + 8];

    for (;;)
    {
        while (x >= maxX)
        {
            ++y;
            if (y >= maxY)
                return 0;

            line += kRowStrideByteSize;
            x = gd->x;
        }
        const int found = findFirstAnyMasked(line, x, maxX, combinedMask);
        if (found < maxX)
        {
            x = found;
            break;
        }
        x = maxX;
    }

    uint8_t cellMask = line[x] & combinedMask;
    line[x] &= clearMask;

    int vNext = x + 1;
    if (vNext < maxX)
    {
        do
        {
            uint8_t val = line[vNext];
            if ((val & cellMask) == 0)
                break;
            line[vNext++] &= clearMask;
        } while (vNext < maxX);
    }

    int vEndX = vNext - 1;
    int vNextY = y + 1;

    if (vNextY < maxY)
    {
        line += kRowStrideByteSize;
        while (vNextY < maxY)
        {
            if (!spanAllHaveMask(line, x, vEndX, cellMask))
                goto doneMasking;

            for (int idx = x; idx <= vEndX; ++idx)
                line[idx] &= -1 - combinedMask;

            ++vNextY;
            line += kRowStrideByteSize;
        }
    }

doneMasking:
    gd->alignX = 16 * x;
    gd->alignY = 8 * y;
    gd->allowX = 16 * vEndX + 15;
    gd->allowY = 8 * vNextY - 1;
    gd->cellMask = cellMask;

    return 1;
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1005C170()
{
    auto* const g = globals_;

    int* dword_100ADF88 = g->getPtr<int>(0xADF88);
    int* dword_10299D64 = g->getPtr<int>(0x299D64);
    int* dword_10295C58 = g->getPtr<int>(0x295C58);
    char* byte_10295C5F = g->getPtr<char>(0x295C5F);
    char* byte_10295C60 = g->getPtr<char>(0x295C60);
    char* byte_10296CEE = g->getPtr<char>(0x296CEE);
    char* byte_102996E0 = g->getPtr<char>(0x2996E0);
    int16_t* word_10296C63 = g->getPtr<int16_t>(0x296C63);
    char* byte_102990E0 = g->getPtr<char>(0x2990E0);
    int dword_10383CAC = g->getValue<int>(0x383CAC);

    auto sub_10056740 = g->getFn<void(__cdecl)(void*)>(0x56740);
    auto sub_100592C0 = g->getFn<void(__stdcall)(void*, size_t)>(0x592C0);
    auto sub_1005C0D0 = g->getFn<void(__cdecl)(char*, char*)>(0x5C0D0);

    int& randSeed = *g->getPtr<int>(0x295144);
    auto randNext = [&randSeed]() {
        randSeed = 0x41C64E6D * randSeed + 0x3039;
        return HIWORD(randSeed) & 0x7FFF;
        };

    int count = *dword_10299D64;

    char tempBuffer[128];
    memcpy(tempBuffer, &byte_102990E0[128 * dword_10383CAC], sizeof(tempBuffer));

    size_t writeIndex = 2;
    *(uint16_t*)byte_10295C60 = (uint16_t)randNext();
    *dword_10295C58 = 2;

    int16_t* currentWord = word_10296C63;
    for (int i = 0; i < count; ++i, currentWord = currentWord + 73)
    {
        unsigned char flags = *((unsigned char*)currentWord - 3);
        // Condition when ordering unit to move
        if ((flags & 0x20) == 0)
        {
            int j = 0;
            bool skip = false;
            while (!*((unsigned char*)currentWord + j + 11))
            {
                if (++j >= 128)
                {
                    skip = true;
                    break;
                }
            }
            if (skip)
                continue;

            sub_1005C0D0(tempBuffer, (char*)currentWord + 11);

            writeIndex = *dword_10295C58;
            byte_10295C60[writeIndex++] = flags;
            if (flags & 0x40)
            {
                memcpy(&byte_10295C60[writeIndex], currentWord, 2 * sizeof(int16_t));
                writeIndex += 2 * sizeof(int16_t);
            }

            if ((char)flags < 0)
            {
                memcpy(&byte_10295C60[writeIndex], &currentWord[2], sizeof(int16_t));
                writeIndex += sizeof(int16_t);
            }

            count = *dword_10299D64;

            char lastChar = *((unsigned char*)currentWord + 6);
            byte_10295C60[writeIndex++] = lastChar;

            *dword_10295C58 = writeIndex;
        }
        else
        {
            switch (flags)
            {
            case 33:
            {
                char v10 = *((char*)currentWord + 6);
                byte_10295C60[writeIndex++] = 33;
                byte_10295C60[writeIndex++] = v10;
                *dword_10295C58 = writeIndex;

                if (v10 & 0x80)
                    byte_10295C60[writeIndex++] = *((char*)currentWord + 4);

                if (v10 & 0x40)
                {
                    memcpy(&byte_10295C60[writeIndex], currentWord, 2 * sizeof(int16_t));
                    writeIndex += 2 * sizeof(int16_t);
                }

                *dword_10295C58 = writeIndex;

                break;
            }
            case 34:
            {
                byte_10295C60[writeIndex++] = 34;

                byte_10295C60[writeIndex] = *((char*)currentWord + 6);
                *dword_10295C58 = ++writeIndex;
                break;
            }
            case 35:
            {
                // Case when saving game
                int v5 = *currentWord;
                byte_10295C60[writeIndex++] = 35;
                byte_10295C60[writeIndex++] = static_cast<char>(v5);
                *dword_10295C58 = writeIndex;
                if (v5 == 0)
                {
                    byte_10295C60[writeIndex] = *((char*)currentWord + 2);
                }
                else if (v5 == 2)
                {
                    char* src = *(char**)byte_10296CEE;
                    if (src)
                    {
                        for (int k = 0; k < 16; ++k)
                        {
                            byte_10295C5F[++writeIndex] = *src++;
                            *dword_10295C58 = writeIndex;
                        }
                        while (*src)
                        {
                            byte_10295C60[writeIndex++] = *src++;
                            *dword_10295C58 = writeIndex;
                        }

                        byte_10295C60[writeIndex] = *src;
                    }
                }
                *dword_10295C58 = ++writeIndex;
                break;
            }
            default:
                break;
            }
        }
    }

    memset(byte_102996E0, 0xFF, 0x680);
    byte_102996E0[1664] = -1;

    constexpr size_t kBlockSize = 146;
    for (int i = 0; i < count; ++i)
    {
        char* block = byte_10296CEE + i * kBlockSize;
        void* ptr = *reinterpret_cast<void**>(block);
        if (ptr != nullptr)
        {
            sub_10056740(ptr);
            count = *dword_10299D64;
            *reinterpret_cast<void**>(block) = nullptr;
        }
    }

    *dword_100ADF88 = g->getValue<int>(0x295618);
    *dword_10299D64 = 0;
    sub_100592C0(byte_10295C60, writeIndex);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1005C170_de()
{
    auto* const g = globals_;

    int* dword_100ADF88 = g->getPtr<int>(0xAFF88);
    int* dword_10299D64 = g->getPtr<int>(0x299D34);
    int* dword_10295C58 = g->getPtr<int>(0x295C28);
    char* byte_10295C5F = g->getPtr<char>(0x295C2B);
    char* byte_10295C60 = g->getPtr<char>(0x295C2C);
    char* byte_10296CEE = g->getPtr<char>(0x296CBE);
    char* byte_102996E0 = g->getPtr<char>(0x2996B0);
    int16_t* word_10296C63 = g->getPtr<int16_t>(0x296C33);
    char* byte_102990E0 = g->getPtr<char>(0x2990B0);
    int dword_10383CAC = g->getValue<int>(0x383C80);

    auto sub_10056740 = g->getFn<void(__cdecl)(void*)>(0x58C30);
    auto sub_100592C0 = g->getFn<void(__stdcall)(void*, size_t)>(0x5B8D0);
    auto sub_1005C0D0 = g->getFn<void(__cdecl)(char*, char*)>(0x5E710);

    int& randSeed = *g->getPtr<int>(0x295110);
    auto randNext = [&randSeed]() {
        randSeed = 0x41C64E6D * randSeed + 0x3039;
        return HIWORD(randSeed) & 0x7FFF;
        };

    int count = *dword_10299D64;

    char tempBuffer[128];
    memcpy(tempBuffer, &byte_102990E0[128 * dword_10383CAC], sizeof(tempBuffer));

    size_t writeIndex = 2;
    *(uint16_t*)byte_10295C60 = (uint16_t)randNext();
    *dword_10295C58 = 2;

    int16_t* currentWord = word_10296C63;
    for (int i = 0; i < count; ++i, currentWord = currentWord + 73)
    {
        unsigned char flags = *((unsigned char*)currentWord - 3);
        // Condition when ordering unit to move
        if ((flags & 0x20) == 0)
        {
            int j = 0;
            bool skip = false;
            while (!*((unsigned char*)currentWord + j + 11))
            {
                if (++j >= 128)
                {
                    skip = true;
                    break;
                }
            }
            if (skip)
                continue;

            sub_1005C0D0(tempBuffer, (char*)currentWord + 11);

            writeIndex = *dword_10295C58;
            byte_10295C60[writeIndex++] = flags;
            if (flags & 0x40)
            {
                memcpy(&byte_10295C60[writeIndex], currentWord, 2 * sizeof(int16_t));
                writeIndex += 2 * sizeof(int16_t);
            }

            if ((char)flags < 0)
            {
                memcpy(&byte_10295C60[writeIndex], &currentWord[2], sizeof(int16_t));
                writeIndex += sizeof(int16_t);
            }

            count = *dword_10299D64;

            char lastChar = *((unsigned char*)currentWord + 6);
            byte_10295C60[writeIndex++] = lastChar;

            *dword_10295C58 = writeIndex;
        }
        else
        {
            switch (flags)
            {
            case 33:
            {
                char v10 = *((char*)currentWord + 6);
                byte_10295C60[writeIndex++] = 33;
                byte_10295C60[writeIndex++] = v10;
                *dword_10295C58 = writeIndex;

                if (v10 & 0x80)
                    byte_10295C60[writeIndex++] = *((char*)currentWord + 4);

                if (v10 & 0x40)
                {
                    memcpy(&byte_10295C60[writeIndex], currentWord, 2 * sizeof(int16_t));
                    writeIndex += 2 * sizeof(int16_t);
                }

                *dword_10295C58 = writeIndex;

                break;
            }
            case 34:
            {
                byte_10295C60[writeIndex++] = 34;

                byte_10295C60[writeIndex] = *((char*)currentWord + 6);
                *dword_10295C58 = ++writeIndex;
                break;
            }
            case 35:
            {
                // Case when saving game
                int v5 = *currentWord;
                byte_10295C60[writeIndex++] = 35;
                byte_10295C60[writeIndex++] = static_cast<char>(v5);
                *dword_10295C58 = writeIndex;
                if (v5 == 0)
                {
                    byte_10295C60[writeIndex] = *((char*)currentWord + 2);
                }
                else if (v5 == 2)
                {
                    char* src = *(char**)byte_10296CEE;
                    if (src)
                    {
                        for (int k = 0; k < 16; ++k)
                        {
                            byte_10295C5F[++writeIndex] = *src++;
                            *dword_10295C58 = writeIndex;
                        }
                        while (*src)
                        {
                            byte_10295C60[writeIndex++] = *src++;
                            *dword_10295C58 = writeIndex;
                        }

                        byte_10295C60[writeIndex] = *src;
                    }
                }
                *dword_10295C58 = ++writeIndex;
                break;
            }
            default:
                break;
            }
        }
    }

    memset(byte_102996E0, 0xFF, 0x680);
    byte_102996E0[1664] = -1;

    constexpr size_t kBlockSize = 146;
    for (int i = 0; i < count; ++i)
    {
        char* block = byte_10296CEE + i * kBlockSize;
        void* ptr = *reinterpret_cast<void**>(block);
        if (ptr != nullptr)
        {
            sub_10056740(ptr);
            count = *dword_10299D64;
            *reinterpret_cast<void**>(block) = nullptr;
        }
    }

    *dword_100ADF88 = g->getValue<int>(0x2955E8);
    *dword_10299D64 = 0;
    sub_100592C0(byte_10295C60, writeIndex);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1005C170_fr()
{
    auto* const g = globals_;

    int* dword_100ADF88 = g->getPtr<int>(0xB1F88);
    int* dword_10299D64 = g->getPtr<int>(0x29DD54);
    int* dword_10295C58 = g->getPtr<int>(0x299C48);
    char* byte_10295C5F = g->getPtr<char>(0x299C4B);
    char* byte_10295C60 = g->getPtr<char>(0x299C4C);
    char* byte_10296CEE = g->getPtr<char>(0x29ACDE);
    char* byte_102996E0 = g->getPtr<char>(0x29D6D0);
    int16_t* word_10296C63 = g->getPtr<int16_t>(0x29AC53);
    char* byte_102990E0 = g->getPtr<char>(0x29D0D0);
    int dword_10383CAC = g->getValue<int>(0x387CA0);

    auto sub_10056740 = g->getFn<void(__cdecl)(void*)>(0x58BE0);
    auto sub_100592C0 = g->getFn<void(__stdcall)(void*, size_t)>(0x5B880);
    auto sub_1005C0D0 = g->getFn<void(__cdecl)(char*, char*)>(0x5E770);

    int& randSeed = *g->getPtr<int>(0x299130);
    auto randNext = [&randSeed]() {
        randSeed = 0x41C64E6D * randSeed + 0x3039;
        return HIWORD(randSeed) & 0x7FFF;
        };

    int count = *dword_10299D64;

    char tempBuffer[128];
    memcpy(tempBuffer, &byte_102990E0[128 * dword_10383CAC], sizeof(tempBuffer));

    size_t writeIndex = 2;
    *(uint16_t*)byte_10295C60 = (uint16_t)randNext();
    *dword_10295C58 = 2;

    int16_t* currentWord = word_10296C63;
    for (int i = 0; i < count; ++i, currentWord = currentWord + 73)
    {
        unsigned char flags = *((unsigned char*)currentWord - 3);
        // Condition when ordering unit to move
        if ((flags & 0x20) == 0)
        {
            int j = 0;
            bool skip = false;
            while (!*((unsigned char*)currentWord + j + 11))
            {
                if (++j >= 128)
                {
                    skip = true;
                    break;
                }
            }
            if (skip)
                continue;

            sub_1005C0D0(tempBuffer, (char*)currentWord + 11);

            writeIndex = *dword_10295C58;
            byte_10295C60[writeIndex++] = flags;
            if (flags & 0x40)
            {
                memcpy(&byte_10295C60[writeIndex], currentWord, 2 * sizeof(int16_t));
                writeIndex += 2 * sizeof(int16_t);
            }

            if ((char)flags < 0)
            {
                memcpy(&byte_10295C60[writeIndex], &currentWord[2], sizeof(int16_t));
                writeIndex += sizeof(int16_t);
            }

            count = *dword_10299D64;

            char lastChar = *((unsigned char*)currentWord + 6);
            byte_10295C60[writeIndex++] = lastChar;

            *dword_10295C58 = writeIndex;
        }
        else
        {
            switch (flags)
            {
            case 33:
            {
                char v10 = *((char*)currentWord + 6);
                byte_10295C60[writeIndex++] = 33;
                byte_10295C60[writeIndex++] = v10;
                *dword_10295C58 = writeIndex;

                if (v10 & 0x80)
                    byte_10295C60[writeIndex++] = *((char*)currentWord + 4);

                if (v10 & 0x40)
                {
                    memcpy(&byte_10295C60[writeIndex], currentWord, 2 * sizeof(int16_t));
                    writeIndex += 2 * sizeof(int16_t);
                }

                *dword_10295C58 = writeIndex;

                break;
            }
            case 34:
            {
                byte_10295C60[writeIndex++] = 34;

                byte_10295C60[writeIndex] = *((char*)currentWord + 6);
                *dword_10295C58 = ++writeIndex;
                break;
            }
            case 35:
            {
                // Case when saving game
                int v5 = *currentWord;
                byte_10295C60[writeIndex++] = 35;
                byte_10295C60[writeIndex++] = static_cast<char>(v5);
                *dword_10295C58 = writeIndex;
                if (v5 == 0)
                {
                    byte_10295C60[writeIndex] = *((char*)currentWord + 2);
                }
                else if (v5 == 2)
                {
                    char* src = *(char**)byte_10296CEE;
                    if (src)
                    {
                        for (int k = 0; k < 16; ++k)
                        {
                            byte_10295C5F[++writeIndex] = *src++;
                            *dword_10295C58 = writeIndex;
                        }
                        while (*src)
                        {
                            byte_10295C60[writeIndex++] = *src++;
                            *dword_10295C58 = writeIndex;
                        }

                        byte_10295C60[writeIndex] = *src;
                    }
                }
                *dword_10295C58 = ++writeIndex;
                break;
            }
            default:
                break;
            }
        }
    }

    memset(byte_102996E0, 0xFF, 0x680);
    byte_102996E0[1664] = -1;

    constexpr size_t kBlockSize = 146;
    for (int i = 0; i < count; ++i)
    {
        char* block = byte_10296CEE + i * kBlockSize;
        void* ptr = *reinterpret_cast<void**>(block);
        if (ptr != nullptr)
        {
            sub_10056740(ptr);
            count = *dword_10299D64;
            *reinterpret_cast<void**>(block) = nullptr;
        }
    }

    *dword_100ADF88 = g->getValue<int>(0x299608);
    *dword_10299D64 = 0;
    sub_100592C0(byte_10295C60, writeIndex);
}


void GameDllHooks::prepareUiElements(UiElementBase* ui)
{
    // Zooming and edge panning resize the minimap/strategic-map viewport rectangles
    // without scrolling the camera, and the game repaints those only from the
    // camera-scroll notification it sends to every panel (0x97EA0 -> fn12). Replay
    // that notification with a null delta, before the panels repaint below. It also
    // reopens each panel area for the world blit, so close them all again afterwards, like
    // the pass that runs just ahead of this one. Not one by one: the list runs top first, and
    // a scaled panel reopens its logical rect but closes its scaled one, so under the
    // strategic map, closed already, the world showed in the panels' logical shape.
    if (Zoom::GetState().takeViewportChange())
    {
        g_viewportRepaint = true;  // the game marks only the stock rectangle's edges for the screen
        for (UiElementBase* element = ui; element; element = element->prev)
            element->vtable->fn12(element, 0, 0);
        for (UiElementBase* element = ui; element; element = element->prev)
            element->vtable->calculateClosedArea(element);
    }

    bool isolated = false;
    for (; ui; ui = ui->prev)
    {
        const bool isolate = !ui->uiEventArea || ui->uiEventArea->tag != 'FILD';
        if (isolate && !isolated)
        {
            Zoom::GetState().beginWorldIsolation(
                g_rendererState.surfaces.main,
                g_rendererState.surfaces.back,
                static_cast<size_t>(Screen::width_) * (Screen::height_ + 1),
                g_isolationDecorHead ? Screen::width_ : 0);
        }
        else if (!isolate && isolated)
        {
            Zoom::GetState().finishWorldIsolation(
                g_rendererState.surfaces.main,
                g_rendererState.surfaces.back);
        }
        isolated = isolate;
        if (isolate && Zoom::GetState().trackingWorldWrites() && !KnownIsolationUi(ui))
            Zoom::GetState().captureWholeWorld();
        // An element composes the decorations above it into its own buffer, at their logical
        // place. The strategic map is not scaled, so it gets them scaled from
        // composeScaledDecor instead: hide the list while it composes.
        void* const decorHead = g_isolationDecorHead ? *g_isolationDecorHead : nullptr;
        const bool hideDecor = decorHead && UIScale::Active() && isScreenCover(ui, UIScale::Width(), UIScale::Height());
        if (hideDecor)
            *g_isolationDecorHead = nullptr;
        ui->vtable->fn_A1000(ui);
        if (hideDecor)
            *g_isolationDecorHead = decorHead;
    }
    if (isolated)
        Zoom::GetState().finishWorldIsolation(
            g_rendererState.surfaces.main,
            g_rendererState.surfaces.back);
}

namespace
{
    // The game reaches the callbacks that read its mouse globals from inside one
    // another, so only the outermost override may move those coordinates into the
    // zoomed world. A nested one maps an already-mapped coordinate and crops it a
    // second time, which lands the click, the hover or a keyboard command that
    // reads the mouse away from where the player pointed - near the centre of the
    // viewport the second crop moves it barely at all, which is why it only shows
    // up occasionally and towards the screen edges. All of these run on the thread
    // that owns the window and the renderer, so a plain counter is enough.
    int g_mouseMapDepth = 0;

    struct MouseMapGuard
    {
        bool outermost;
        MouseMapGuard() : outermost(g_mouseMapDepth++ == 0) {}
        ~MouseMapGuard() { --g_mouseMapDepth; }
    };
}

void GameDllHooks::withBattlefieldMouseCoordinates(
    int* mouseX,
    int* mouseY,
    UiEventArea* areas,
    void(__cdecl* fn)())
{
    const MouseMapGuard guard;
    const int physicalX = *mouseX;
    const int physicalY = *mouseY;
    const bool map = guard.outermost &&
        (battlefieldAt(areas, physicalX, physicalY) != nullptr ||
            Zoom::GetState().battlefieldDragging());
    const int mappedX = map ? Zoom::GetState().mapX(physicalX) : physicalX;
    const int mappedY = map ? Zoom::GetState().mapY(physicalY) : physicalY;
    if (map)
    {
        *mouseX = mappedX;
        *mouseY = mappedY;
    }

    fn();

    if (map && *mouseX == mappedX && *mouseY == mappedY)
    {
        *mouseX = physicalX;
        *mouseY = physicalY;
    }
}

void GameDllHooks::updateBattlefieldHover(
    int* mouseX,
    int* mouseY,
    UiEventArea* areas,
    int active,
    void(__cdecl* fn)(int))
{
    const MouseMapGuard guard;
    const int physicalX = *mouseX;
    const int physicalY = *mouseY;
    const bool map = guard.outermost &&
        (battlefieldAt(areas, physicalX, physicalY) != nullptr ||
            Zoom::GetState().battlefieldDragging());
    const int mappedX = map ? Zoom::GetState().mapX(physicalX) : physicalX;
    const int mappedY = map ? Zoom::GetState().mapY(physicalY) : physicalY;
    if (map)
    {
        *mouseX = mappedX;
        *mouseY = mappedY;
    }

    fn(active);

    if (map && *mouseX == mappedX && *mouseY == mappedY)
    {
        *mouseX = physicalX;
        *mouseY = physicalY;
    }
}

namespace
{
    void __cdecl skipCursorDraw() {}
}

void GameDllHooks::drawWorldCursor(int rect)
{
    auto* const draw = globals_->getPtr<uintptr_t>(0x106E864);
    const bool skip = Screen::ViewMode() && !Zoom::GetState().native();
    const uintptr_t saved = *draw;
    if (skip)
        *draw = reinterpret_cast<uintptr_t>(&skipCursorDraw);
    globals_->getFn<void(__cdecl)(int)>(0x9F310)(rect);
    if (skip)
        *draw = saved;
}

void GameDllHooks::calculateCursorTypeAtZoom(
    int x,
    int y,
    int* result,
    UiEventArea* areas,
    void(__cdecl* fn)(int, int, int*))
{
    // HS_2 only (the view mode): the cursor pass draws the cursor at 0x1009F200, the cursor-only
    // redraw at 0x1009F506, both on the game's pointer (0x1106E900, 0x1106E8FC).
    if (Screen::ViewMode())
        SetViewCursorDrawSites(reinterpret_cast<uintptr_t>(globals_->getPtr<void>(0x9F206)),
                               reinterpret_cast<uintptr_t>(globals_->getPtr<void>(0x9F50C)),
                               globals_->getPtr<int>(0x106E900), globals_->getPtr<int>(0x106E8FC));
    const MouseMapGuard guard;
    if (guard.outermost && battlefieldAt(areas, x, y))
    {
        x = Zoom::GetState().mapX(x);
        y = Zoom::GetState().mapY(y);
    }
    fn(x, y, result);
}

bool GameDllHooks::prepareZoomPresentation(const DrawDecorUiElementData& data)
{
    Zoom::State& zoom = Zoom::GetState();
    if (zoom.viewMode() && zoom.battlefield().width <= 0)  // no FILD yet (drawDecorUiElements)
        return false;
    const Zoom::Transform transform = zoom.transform();
    const uint32_t indicatorTick = GetTickCount();
    const bool showIndicator = !zoom.engineIndicator() && GetUIFilter().isEnabled() && zoom.indicatorVisible(indicatorTick);
    const int width = data.surfaceWidth;
    const int height = data.surfaceHeight;

    if (zoom.mode() == Zoom::Mode::Off ||
        (!zoom.indicatorPending() && !zoom.zoomed() &&  // pending: the frames after a zoom change repaint the decorations
            zoom.presentedFineScale() == zoom.unzoomedFineScale()) ||
        !g_moduleState || !g_moduleState->surface.renderer ||
        width != Screen::width_ || height != Screen::height_ ||
        (width & 15) != 0 || (height & 7) != 0 ||
        transform.destination.width <= 0 || transform.destination.height <= 0 ||
        transform.destination.x < 0 || transform.destination.y < 0 ||
        transform.destination.x + transform.destination.width > width ||
        transform.destination.y + transform.destination.height > height ||
        // In native mode the game's screen (the strategic map too) is the presented corner of the frame.
        screenCoveredByUi(data.uiElement, zoom.native() ? Screen::presentWidth_ : width,
            zoom.native() ? Screen::presentHeight_ : height))
    {
        return false;
    }

    const size_t pixels = static_cast<size_t>(width) * height;
    if (!zoom.ensureBuffers(pixels, width))
        return false;

    const LONGLONG stats = frameStatsStart();
    LONGLONG mark = stats;
    Pixel* const world = zoom.worldBuffer();

    void* const renderer = g_moduleState->surface.renderer;
    const uint32_t pitch = g_moduleState->pitch;
    g_moduleState->surface.renderer = world;
    g_moduleState->pitch = width * sizeof(Pixel);
    const bool wasSuppressed = g_surfaceRepairSuppressed;
    g_surfaceRepairSuppressed = true;
    // Only the source of the transform reaches the screen. The fog works in 16x8 blocks, so
    // widen the rect to them (the surface size is a multiple of both, checked above).
    const int copyLeft = transform.source.x & ~15;
    const int copyTop = transform.source.y & ~7;
    const int copyRight = std::min(width, (transform.source.x + transform.source.width + 15) & ~15);
    const int copyBottom = std::min(height, (transform.source.y + transform.source.height + 7) & ~7);
    copyMainSurfaceToRendererWithWarFog(copyLeft, copyTop, copyRight - 1, copyBottom - 1);
    frameStatsMark(FRAME_STATS_ZFOG, mark);
    g_surfaceRepairSuppressed = wasSuppressed;
    g_moduleState->surface.renderer = renderer;
    g_moduleState->pitch = pitch;

    mark = frameStatsStart();
    zoom.beginPresentation(
        g_moduleState->surface.renderer,
        g_moduleState->pitch,
        width,
        height);
    frameStatsMark(FRAME_STATS_ZBEGIN, mark);
    mark = frameStatsStart();

    scaleWorldToPresentation(
        world,
        width,
        static_cast<Pixel*>(g_moduleState->surface.renderer),
        static_cast<int>(g_moduleState->pitch / sizeof(Pixel)),
        transform,
        zoom.rowScratch());
    frameStatsMark(FRAME_STATS_ZSCALE, mark);
    mark = frameStatsStart();

    if (showIndicator)
        Zoom::DrawIndicator16(
            zoom.indicatorShape(),
            static_cast<Pixel*>(g_moduleState->surface.renderer),
            g_moduleState->pitch / sizeof(Pixel),
            zoom.native() ? zoom.presentWidth() : width,
            zoom.native() ? zoom.presentHeight() : height,
            zoom.animatedScale(),
            zoom.indicatorAnchor() == Zoom::IndicatorAnchor::Right,
            zoom.indicatorOpacity(indicatorTick),
            zoom.indicatorScaleQuarters(),
            zoom.maxScale(),
            zoom.stepScale());

    // A panel keeps its whole image in its own sprite buffer - that is what the
    // incremental path blits its dirty tiles from - so repaint it from there.
    // Reading the presented frame back instead picks up whatever the game last left
    // on screen, and what it leaves there is its cursor: the save-under erase runs
    // at a moment this hook never sees, so any cursor still on screen at snapshot
    // time lands inside a panel that only ever repaints where it is marked dirty -
    // and is then read back again on every frame after that, which is what pins a
    // stray block of cursor over the panel's hovered-name zone for good.
    //
    // An element with no sprites of its own - the in-game menu's click targets, say
    // - has nothing to repaint from. The decoration behind it is redrawn in full
    // every frame, so let the world stand here and let that repaint over it.
    UiElementBase* lowest = data.uiElement;
    while (lowest && lowest->prev)
        lowest = lowest->prev;

    for (UiElementBase* ui = lowest; ui; ui = ui->next)
    {
        if (GetUIFilter().shouldIgnore(ui->type) ||
            (ui->uiEventArea && ui->uiEventArea->tag == 'FILD') ||
            !ui->sprites || ui->stride < ui->rightX - ui->leftX + 1)
            continue;
        if (uiScaled(ui))
        {
            blitScaledUiElement(ui);
            continue;
        }

        const int left = std::max(0, ui->leftX);
        const int top = std::max(0, ui->topY);
        const int right = std::min(width, ui->rightX + 1);
        const int bottom = std::min(height, ui->bottomY + 1);
        if (right > left && bottom > top)
            copyToRendererSurfaceRect(
                left - ui->leftX, top - ui->topY,
                right - left, bottom - top,
                left, top,
                ui->stride, ui->sprites);
    }

    frameStatsMark(FRAME_STATS_ZUI, mark);
    frameStatsAdd(FRAME_STATS_ZOOM, stats);
    return true;
}

// The strategic map is a UI element that covers the screen and owns every pixel of
// it, and it repaints only where the game marks it dirty. So everything the panels
// beneath it compose lands on top of it and stays there: the world from a rect we
// reopen for a redraw, their own pixels carried over from the previous frame. None
// of it is meant to be visible while the map is up. Test the geometry rather than
// the element - the map paints through dstBuf, not sprites.
// The battlefield element covers the screen too, but it is the world itself.
bool GameDllHooks::screenCoveredByUi(UiElementBase* ui, int width, int height)
{
    for (; ui; ui = ui->prev)
    {
        const UIScale::Rect r = scaledUiRect(ui);
        if ((!ui->uiEventArea || ui->uiEventArea->tag != 'FILD') &&
            r.x <= 0 && r.y <= 0 && r.x + r.width >= width && r.y + r.height >= height)
        {
            return true;
        }
    }

    return false;
}

// The topmost unscaled element that covers the screen: the strategic map. The game shows
// nothing under it (it owns every tile), so the scaled elements under it stay off, whatever
// path the frame takes (live, the game skips this hook on many frames; paused, it calls it on
// every frame). The decorations above it go into its own buffer, scaled (putOverCover).
GameDllHooks::UiElementBase* GameDllHooks::realScreenCover(UiElementBase* ui, int width, int height)
{
    for (; ui; ui = ui->prev)
        if (isScreenCover(ui, width, height))
            return ui;
    return nullptr;
}

bool GameDllHooks::isScreenCover(const UiElementBase* ui, int width, int height)
{
    return !uiScaled(ui) && (!ui->uiEventArea || ui->uiEventArea->tag != 'FILD') &&
        ui->leftX <= 0 && ui->topY <= 0 && ui->rightX >= width - 1 && ui->bottomY >= height - 1;
}

// What is scaled above the strategic map, into its buffer where it is about to blit (screen
// pixels, inclusive): the scaled elements over it (as last blitted), then the scaled
// decorations. Its blit then puts them back on the screen, cursor handled, whenever it repaints
// a tile that is not wholly under a scaled element (those it leaves alone, see drawUiElement).
void GameDllHooks::putOverCover(UiElementBase* cover, int left, int top, int right, int bottom)
{
    constexpr Pixel kKey = 0xF81F;
    const auto put = [&](const Zoom::Rect& box, const Pixel* pixels, int stride, bool keyed)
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

    for (const UiElementBase* ui = cover->next; ui; ui = ui->next)
    {
        const auto it = g_lastBlits.find(ui);
        if (it != g_lastBlits.end() && uiScaled(ui))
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

void GameDllHooks::drawDecorUiElements(const DrawDecorUiElementData& data)
{
    if (Zoom::State& zoom = Zoom::GetState(); zoom.viewMode())
    {
        // The game's view follows the zoom: its FILD area is the battlefield, every frame. At
        // 1x and above the game draws its view at the screen's size (native) and the UI scale
        // maps to the presented screen, below 1x to the frame; a change of UIScale::Active()
        // (UIScale 1: native needs no map) makes invalidateOnUiListChange repaint the whole screen.
        const UiEventArea* field = nullptr;
        for (UiElementBase* ui = data.uiElement; ui && !field; ui = ui->prev)
            if (ui->uiEventArea && ui->uiEventArea->tag == 'FILD')
                field = ui->uiEventArea;
        for (UiElementBase* ui = data.uiElement; ui && !field; ui = ui->next)
            if (ui->uiEventArea && ui->uiEventArea->tag == 'FILD')
                field = ui->uiEventArea;
        if (field && field->width > 0 && field->height > 0)
            zoom.setBattlefield({ field->x, field->y, field->width, field->height });
        // The mouse messages are in the frame's pixels below 1x, the screen's in native mode and
        // the screen's plus the crop offset before the first battlefield frame (the mission
        // objectives): carry the position the game holds over, or it stays where an edge scroll sees it.
        static bool wasNative = false;
        static int lastFieldW = 0, lastFieldH = 0;
        const bool native = zoom.native();
        int cropX = 0, cropY = 0;
        const MouseSpace space = ViewCentreCrop(&cropX, &cropY) ? MouseSpace::Crop
            : native ? MouseSpace::Native : MouseSpace::Frame;
        // The mode or the game's view changes: the game redraws them over the next frames.
        if (native != wasNative || zoom.battlefield().width != lastFieldW || zoom.battlefield().height != lastFieldH)
            HoldViewPresent(2);
        lastFieldW = zoom.battlefield().width;
        lastFieldH = zoom.battlefield().height;
        const MouseSpace lastSpace = g_wndMouseSpace;  // the stored position's, from its last message
        if (space != lastSpace && g_wndMouse)
        {
            const int pw = Screen::presentWidth_, ph = Screen::presentHeight_;
            const int vw = Screen::width_, vh = Screen::height_;
            const int cx = (vw - pw) / 2, cy = (vh - ph) / 2;  // the crop offset (ViewCentreCrop)
            int x = g_wndMouse[0], y = g_wndMouse[1];  // to the presented screen
            if (lastSpace == MouseSpace::Crop) { x -= cx; y -= cy; }
            else if (lastSpace == MouseSpace::Frame) { x = x * pw / vw; y = y * ph / vh; }
            if (space == MouseSpace::Crop) { x += cx; y += cy; }  // to the new space
            else if (space == MouseSpace::Frame) { x = x * vw / pw; y = y * vh / ph; }
            g_wndMouse[0] = x;
            g_wndMouse[1] = y;
        }
        g_wndMouseSpace = space;
        wasNative = native;
        UIScale::Retarget(native ? Screen::presentWidth_ : Screen::width_, native ? Screen::presentHeight_ : Screen::height_);
    }
    const uint32_t tick = GetTickCount();
    Zoom::GetState().updatePan(data.cameraX, data.cameraY, tick);
    UiElementBase* const cover = UIScale::Active()
        ? realScreenCover(data.uiElement, UIScale::Width(), UIScale::Height()) : nullptr;
    const bool uiListChanged = invalidateOnUiListChange(data, cover);
    Zoom::Rect decorGone;
    const LONGLONG decorMark = frameStatsStart();
    const bool decorChanged = composeScaledDecor(data, cover, decorGone);  // marks the world under gone pixels
    frameStatsMark(FRAME_STATS_DECOR, decorMark);
    const bool zoomed = prepareZoomPresentation(data);
    const LONGLONG restMark = frameStatsStart();
    g_uiRepaint = {};
    g_worldUnderCursor = false;
    if (zoomed || uiListChanged)
        g_uiRepaint = { 0, 0, data.surfaceWidth, data.surfaceHeight, true };
    else if (decorChanged)
        g_uiRepaint = { decorGone.x, decorGone.y, decorGone.x + decorGone.width, decorGone.y + decorGone.height, true };

    // The locked surface is on screen while the frame is made: the world, each scaled element
    // whole, then the decorations would show one after another (a confirm box blinks off, the
    // never-painted buffer of a covered panel flashes). Make the frame off screen, as the zoom
    // does; unlockDxSurface copies it once.
    if (!zoomed && UIScale::Active() && g_moduleState && g_moduleState->surface.renderer &&
        data.surfaceWidth == Screen::width_ && data.surfaceHeight == Screen::height_ &&
        Zoom::GetState().ensureBuffers(static_cast<size_t>(Screen::width_) * Screen::height_, Screen::width_))
        Zoom::GetState().beginPresentation(g_moduleState->surface.renderer, g_moduleState->pitch,
            Screen::width_, Screen::height_);

    if (zoomed)
    {
        Zoom::GetState().markPresented();
        Zoom::GetState().finishIndicatorFrame(GetTickCount());
        if (data.cursorRedrawFlag)
            *data.cursorRedrawFlag = 1;

        sub_10055E00(
            data.closedAreaGameDataArray,
            nullptr,
            8,
            0,
            0,
            data.surfaceWidth - 1,
            data.surfaceHeight - 1);
    }

    // Snapshot decorations only, after terrain/camera/world updates. At 1x
    // keep their pixels until the native copy, then restore the clean source.
    const bool preserveWorld = !zoomed && Zoom::GetState().mode() != Zoom::Mode::Off;
    if (preserveWorld)
    {
        Zoom::GetState().beginWorldIsolation(
            g_rendererState.surfaces.main,
            g_rendererState.surfaces.back,
            static_cast<size_t>(Screen::width_) * (Screen::height_ + 1),
            g_isolationFog == reinterpret_cast<uintptr_t>(data.blendMainWithWarFog) &&
            g_isolationFirst == reinterpret_cast<uintptr_t>(data.getFirstDecorUi) &&
            g_isolationNext == reinterpret_cast<uintptr_t>(data.getNextDecorUi) &&
            KnownIsolationCursor() ? Screen::width_ : 0);
    }

    UiElementBase presentation{};
    if (zoomed)
    {
        presentation.sprites = Zoom::GetState().presentationBuffer();
        presentation.stride = data.surfaceWidth;
        presentation.rightX = presentation.clipRight = data.surfaceWidth - 1;
        presentation.bottomY = presentation.clipBottom = data.surfaceHeight - 1;
    }

    for (UIRenderElement* uiObj = data.uiRenderElem; uiObj; uiObj = uiObj->prev)
    {
        if (GetUIFilter().shouldIgnoreDecor(uiObj->type))
            continue;
        if (UIScale::Active())
            continue;  // drawn scaled by drawScaledDecor
        if (zoomed)
        {
            // The +0x20 callback draws the decoration into a UI buffer,
            // including formatted chat. +0x04 fogs/writes the world instead.
            using Fn = void(__thiscall*)(UIRenderElement*, UiElementBase*);
            reinterpret_cast<Fn>(uiObj->vtable[8])(uiObj, &presentation);
        }
        else
        {
            using Fn = void(__thiscall*)(UIRenderElement*);
            if (Zoom::GetState().trackingWorldWrites() && !KnownIsolationDecor(uiObj))
                Zoom::GetState().captureWholeWorld();
            reinterpret_cast<Fn>(uiObj->vtable[1])(uiObj);
        }
    }

    if (zoomed && UIScale::Active())
        drawScaledDecor(data);

    auto sub_1006AEA0 = data.blendMainWithWarFog;
    auto sub_100564F0 = data.getFirstDecorUi;
    auto sub_10056530 = data.getNextDecorUi;

    if (!zoomed)
    {
        sub_1006AEA0();
    }


    GameData2 gd{};
    gd.x = 0;
    gd.y = 0;
    gd.maxX = 0x7FFFFFFF;
    gd.maxY = 0x7FFFFFFF;
    gd.mask = 16;
    gd.maskValue = 32;


    ModuleStateBase* const cadPtr = reinterpret_cast<ModuleStateBase*>(data.cadPtr - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)));
    uintptr_t off1, off2;
    if (cadPtr->pad.bits.isLong)
    {
        off1 = 0xAA3C;
        off2 = 0xAA40;
    }
    else
    {
        off1 = 0xAA38;
        off2 = 0xAA3C;
    }

    auto cad_2B90 = *reinterpret_cast<void(__cdecl**)(int, int, int, int)>(data.cadPtr + off1);
    auto cad_2A90 = *reinterpret_cast<void(__cdecl**)(int, int, int, int)>(data.cadPtr + off2);

    int* div16Ptr = data.closedAreaGameDataArray;
    frameStatsMark(FRAME_STATS_UIREST, restMark);
    const LONGLONG presentStats = frameStatsStart();
    const CursorRect cursorNow = cursorRectOf(
        data.cursorSavedX, data.cursorSavedY, data.cursorSavedWidth, data.cursorSavedHeight);
    if (sub_100564F0(div16Ptr, &gd))
    {
        do
        {
            if (!zoomed)
            {
                g_worldUnderCursor = g_worldUnderCursor ||
                    cursorNow.overlaps({ gd.alignX, gd.alignY, gd.allowX + 1, gd.allowY + 1, true });
                if (gd.cellMask == 16)
                    cad_2B90(gd.alignX, gd.alignY, gd.allowX, gd.allowY);
                else
                    cad_2A90(gd.alignX, gd.alignY, gd.allowX - gd.alignX + 1, gd.allowY - gd.alignY + 1);
            }
        } while (sub_10056530(div16Ptr, &gd));
    }
    frameStatsAdd(FRAME_STATS_PRESENT, presentStats);

    // The present loop copies the world over every tile the UI does not close, partial
    // ones included, so the scaled elements go on last. (Zoomed, prepareZoomPresentation draws them.)
    if (!zoomed && UIScale::Active())
        drawScaledUiElements(data, cover);

    if (preserveWorld)
    {
        Zoom::GetState().finishWorldIsolation(
            g_rendererState.surfaces.main,
            g_rendererState.surfaces.back);
    }

    const int x1 = std::min((data.surfaceWidth - 1) >> 4, *div16Ptr - 1);
    const int y1 = std::min((data.surfaceHeight - 1) >> 3, * (div16Ptr + 1) - 1);

    for (int row = 0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row;
        for (int j = 0; j <= x1; ++j)
        {
            uint8_t val = line[j];
            if (val & 0x40)
                line[j] = (val & 0xBF) | 0x18;
        }
    }

    if (zoomed)
    {
        Zoom::GetState().refreshCursorSave(
            data.surfaceWidth,
            data.surfaceHeight,
            data.cursorSavedX,
            data.cursorSavedY,
            data.cursorSavedWidth,
            data.cursorSavedHeight,
            data.cursorSavedPixels);
    }
}


void __declspec(noinline) __stdcall  GameDllHooks::sub_1006AEA0()
{
    auto* const g = globals_;

    auto sub_10071290 = g->getFn<int(__cdecl)(int*)>(0x71290);
    auto sub_100564F0 = g->getFn<int(__thiscall)(int*, GameData2*)>(0x564F0);
    auto sub_10056530 = g->getFn<int(__thiscall)(int*, GameData2*)>(0x56530);
    auto sub_10071310 = g->getFn<void(__cdecl)(int*)>(0x71310);
    auto sub_10055E00 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55E00);
    auto sub_1006B070 = g->getFn<void(__thiscall)(int*, int*)>(0x6B070);

    int v13[4];

    if (!sub_10071290(v13))
        return;

    int x, y, maxX, maxY;
    x = v13[0] & 0xFFFFFFF0;
    y = v13[1] & 0xFFFFFFF8;
    maxX = (v13[2] & 0xFFFFFFF0) + 15;
    maxY = (v13[3] & 0xFFFFFFF8) + 7;

    bool isNegative = v13[0] < 0;
    v13[0] = x;
    v13[1] = y;
    v13[2] = maxX;
    v13[3] = maxY;

    if (isNegative)
        x = v13[0] = 0;
    if (y < 0)
        y = v13[1] = 0;

    maxX = std::min(maxX, g->getValue<int>(0x34FF10) - 1);
    v13[2] = maxX;
    maxY = std::min(maxY, g->getValue<int>(0x34FF0C) - 1);
    v13[3] = maxY;

    GameData2 gd{};
    gd.x = x >> 4;
    gd.y = y >> 3;
    gd.maxX = (x >> 4) + ((maxX - x + 1) >> 4);
    gd.maxY = (y >> 3) + ((maxY - y + 1) >> 3);
    gd.mask = 16;
    gd.maskValue = 32;

    int* div16Ptr = g->getPtr<int>(0x351728);
    uintptr_t cadObj = g->getValue<uintptr_t>(0x384474);
    auto cad_2FB0 = *reinterpret_cast<void(__cdecl**)(int, int, int, int)>(cadObj + 0xA9E8);

    if (sub_100564F0(div16Ptr, &gd))
    {
        do
        {
            if (gd.cellMask == 16)
                cad_2FB0(gd.alignX, gd.alignY, gd.allowX, gd.allowY);

            sub_10071310(&gd.alignX);
            sub_10055E00(div16Ptr, 128, gd.alignX, gd.alignY, gd.allowX, gd.allowY);
        } while (sub_10056530(div16Ptr, &gd));
    }

    int v14[4];
    sub_1006B070(v14, v13);

    int x0 = v14[0] >> 4;
    int x1 = v14[2] >> 4;
    int y0 = v14[1] >> 3;
    int y1 = v14[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);    // 0x35172C

    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x351730
        for (int j = x0; j <= x1; ++j)
        {
            uint8_t val = line[j];
            if (static_cast<int8_t>(val) < 0)
                line[j] = (val & 0x5D) | 0x22;
        }
    }
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006AEA0_hd()
{
    auto* const g = globals_;

    auto sub_10071290 = g->getFn<int(__cdecl)(int*)>(0x71290);
    auto sub_100564F0 = g->getFn<int(__thiscall)(int*, GameData2*)>(0x564F0);
    auto sub_10056530 = g->getFn<int(__thiscall)(int*, GameData2*)>(0x56530);
    auto sub_10071310 = g->getFn<void(__cdecl)(int*)>(0x71310);
    auto sub_10055E00 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55E00);
    auto sub_1006B070 = g->getFn<void(__thiscall)(int*, int*)>(0x6B070);

    int v13[4];

    if (!sub_10071290(v13))
        return;

    int x, y, maxX, maxY;
    x = v13[0] & 0xFFFFFFF0;
    y = v13[1] & 0xFFFFFFF8;
    maxX = (v13[2] & 0xFFFFFFF0) + 15;
    maxY = (v13[3] & 0xFFFFFFF8) + 7;

    bool isNegative = v13[0] < 0;
    v13[0] = x;
    v13[1] = y;
    v13[2] = maxX;
    v13[3] = maxY;

    if (isNegative)
        x = v13[0] = 0;
    if (y < 0)
        y = v13[1] = 0;

    maxX = std::min(maxX, g->getValue<int>(0x34FF10) - 1);
    v13[2] = maxX;
    maxY = std::min(maxY, g->getValue<int>(0x34FF0C) - 1);
    v13[3] = maxY;

    GameData2 gd{};
    gd.x = x >> 4;
    gd.y = y >> 3;
    gd.maxX = (x >> 4) + ((maxX - x + 1) >> 4);
    gd.maxY = (y >> 3) + ((maxY - y + 1) >> 3);
    gd.mask = 16;
    gd.maskValue = 32;

    int* div16Ptr = g->getPtr<int>(0x3AD000);
    uintptr_t cadObj = g->getValue<uintptr_t>(0x384474);
    auto cad_2FB0 = *reinterpret_cast<void(__cdecl**)(int, int, int, int)>(cadObj + 0xA9E8);

    if (sub_100564F0(div16Ptr, &gd))
    {
        do
        {
            if (gd.cellMask == 16)
                cad_2FB0(gd.alignX, gd.alignY, gd.allowX, gd.allowY);

            sub_10071310(&gd.alignX);
            sub_10055E00(div16Ptr, 128, gd.alignX, gd.alignY, gd.allowX, gd.allowY);
        } while (sub_10056530(div16Ptr, &gd));
    }

    int v14[4];
    sub_1006B070(v14, v13);

    int x0 = v14[0] >> 4;
    int x1 = v14[2] >> 4;
    int y0 = v14[1] >> 3;
    int y1 = v14[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);    // 0x35172C

    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x351730
        for (int j = x0; j <= x1; ++j)
        {
            uint8_t val = line[j];
            if (static_cast<int8_t>(val) < 0)
                line[j] = (val & 0x5D) | 0x22;
        }
    }
}

void __declspec(noinline) __cdecl    GameDllHooks::sub_1006B1C0(char mask, int* a2)
{
    auto* const g = globals_;

    auto sub_10055E00 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55E00);
    auto sub_1006B550 = g->getFn<int* (__cdecl)(int)>(0x6B550);
    auto sub_10055F40 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55F40);
    auto sub_1006B070 = g->getFn<void(__thiscall)(int*, int*)>(0x6B070);

    int* div16Ptr = g->getPtr<int>(0x351728);

    sub_10055E00(div16Ptr, 128, a2[0], a2[1], a2[2], a2[3]);

    int* node = sub_1006B550(g->getValue<int>(0x37E948));
    while (node)
    {
        sub_10055F40(div16Ptr, 128, node[3], node[4], node[5], node[6]);
        node = reinterpret_cast<int*>(node[1]);
    }

    int v11[4];
    sub_1006B070(v11, a2);

    int x0 = v11[0] >> 4;
    int x1 = v11[2] >> 4;
    int y0 = v11[1] >> 3;
    int y1 = v11[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);

    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x351730
        for (int j = x0; j <= x1; ++j)
        {
            uint8_t val = line[j];
            if (static_cast<int8_t>(val) < 0)
                line[j] = (val & 0x7F) | mask;
        }
    }
}

void __declspec(noinline) __cdecl    GameDllHooks::sub_1006B1C0_hd(char mask, int* a2)
{
    auto* const g = globals_;

    auto sub_10055E00 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55E00);
    auto sub_1006B550 = g->getFn<int* (__cdecl)(int)>(0x6B550);
    auto sub_10055F40 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55F40);
    auto sub_1006B070 = g->getFn<void(__thiscall)(int*, int*)>(0x6B070);

    int* div16Ptr = g->getPtr<int>(0x3AD000);

    sub_10055E00(div16Ptr, 128, a2[0], a2[1], a2[2], a2[3]);

    int* node = sub_1006B550(g->getValue<int>(0x37E948));
    while (node)
    {
        sub_10055F40(div16Ptr, 128, node[3], node[4], node[5], node[6]);
        node = reinterpret_cast<int*>(node[1]);
    }

    int v11[4];
    sub_1006B070(v11, a2);

    int x0 = v11[0] >> 4;
    int x1 = v11[2] >> 4;
    int y0 = v11[1] >> 3;
    int y1 = v11[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);

    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x351730
        for (int j = x0; j <= x1; ++j)
        {
            uint8_t val = line[j];
            if (static_cast<int8_t>(val) < 0)
                line[j] = (val & 0x7F) | mask;
        }
    }
}

char __declspec(noinline) __cdecl    GameDllHooks::sub_1006B2C0(char mask, int* a2, int a3)
{
    auto* const g = globals_;

    auto sub_10055E00 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55E00);
    auto sub_1006B550 = g->getFn<int* (__cdecl)(int)>(0x6B550);
    auto sub_10055F40 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55F40);
    auto sub_1006B070 = g->getFn<void(__thiscall)(int*, int*)>(0x6B070);

    int* div16Ptr = g->getPtr<int>(0x34FF20);

    sub_10055E00(div16Ptr, 128, a2[0], a2[1], a2[2], a2[3]);

    int* node = sub_1006B550(a3);
    while (node)
    {
        sub_10055F40(div16Ptr, 128, node[3], node[4], node[5], node[6]);
        node = reinterpret_cast<int*>(node[1]);
    }

    int v12[4];
    sub_1006B070(v12, a2);

    int x0 = v12[0] >> 4;
    int x1 = v12[2] >> 4;
    int y0 = v12[1] >> 3;
    int y1 = v12[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);

    uint8_t val = static_cast<uint8_t>(y1);
    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x34FF28
        for (int j = x0; j <= x1; ++j)
        {
            val = line[j];
            if (static_cast<int8_t>(val) < 0)
            {
                val = (val & 0x7F) | mask;
                line[j] = val;
            }
        }
    }

    return val;
}

char __declspec(noinline) __cdecl    GameDllHooks::sub_1006B2C0_hd(char mask, int* a2, int a3)
{
    auto* const g = globals_;

    auto sub_10055E00 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55E00);
    auto sub_1006B550 = g->getFn<int* (__cdecl)(int)>(0x6B550);
    auto sub_10055F40 = g->getFn<void(__thiscall)(int*, int, int, int, int, int)>(0x55F40);
    auto sub_1006B070 = g->getFn<void(__thiscall)(int*, int*)>(0x6B070);

    int* div16Ptr = g->getPtr<int>(0x3A8000);

    sub_10055E00(div16Ptr, 128, a2[0], a2[1], a2[2], a2[3]);

    int* node = sub_1006B550(a3);
    while (node)
    {
        sub_10055F40(div16Ptr, 128, node[3], node[4], node[5], node[6]);
        node = reinterpret_cast<int*>(node[1]);
    }

    int v12[4];
    sub_1006B070(v12, a2);

    int x0 = v12[0] >> 4;
    int x1 = v12[2] >> 4;
    int y0 = v12[1] >> 3;
    int y1 = v12[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);

    uint8_t val = static_cast<uint8_t>(y1);
    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x34FF28
        for (int j = x0; j <= x1; ++j)
        {
            val = line[j];
            if (static_cast<int8_t>(val) < 0)
            {
                val = (val & 0x7F) | mask;
                line[j] = val;
            }
        }
    }

    return val;
}

void __declspec(noinline) __fastcall GameDllHooks::sub_1006CC60(GameData3* self)
{
    if (!self->param_00)
        return;

    auto* const g = globals_;

    int* g_1037EFE0 = g->getValue<int*>(0x37EFE0);   // get value at 0x37EFE0 as int*
    int16_t* srcRect = reinterpret_cast<int16_t*>(g_1037EFE0[1]);
    if (!srcRect)    // self is always not nullptr
        return;

    Rect dstRect;
    dstRect.x = srcRect[0];
    dstRect.y = srcRect[1];
    dstRect.width = srcRect[2] + srcRect[0] - 1;
    const int y2 = srcRect[3] + srcRect[1] - 1;

    const int verticalOffset = g->getValue<int>(0x34FF0C) - y2 + dstRect.y - 1;
    dstRect.y += verticalOffset;
    dstRect.height = y2 + verticalOffset;

    auto funcArray = reinterpret_cast<void(__thiscall**)(GameData3*, int, Rect*, int, int, uint32_t)>(self->param_00);
    auto func19 = funcArray[19];
    func19(self, 0x50414E4C, &dstRect, 10, -1, 0);

    int* g_10353030 = g->getPtr<int>(0x353030);
    int* g_1037EDE0 = g->getPtr<int>(0x37EDE0);
    int* g_10295434 = g->getValue<int*>(0x295434);

    auto sub_10071850 = g->getFn<void(__thiscall)(GameData3*, int)>(0x71850);
    auto sub_1006BC50 = g->getFn<void(__thiscall)(int*, GameData3*, int, int)>(0x6BC50);
    auto sub_10072980 = g->getFn<void(__thiscall)(GameData3*, int*, int, int, int)>(0x72980);
    auto sub_100718D0 = g->getFn<GameData4 * (__thiscall)(GameData3*, int, int, int, int, int*, int, int*, int*, int)>(0x718D0);
    auto sub_10071FD0 = g->getFn<void(__thiscall)(uint32_t*, uint32_t, uint32_t, uint16_t*, int*)>(0x71FD0);
    auto sub_1006B410 = g->getFn<void(__cdecl)(uint32_t*, int)>(0x6B410);

    sub_10071850(self, *g_1037EFE0);
    sub_1006BC50(g_10353030, self, self->param_60[40], self->param_60[41]);
    sub_10072980(self, g_10353030, 20, 100, 0);
    GameData4* gd4 = sub_100718D0(self, 2, 1, 2, 2, &g_1037EFE0[17], g_1037EFE0[17], g_1037EDE0, g_10295434, 24);
    gd4->param_0D = 10; // if gd4 was not allocated, it will crash in this or another function

    sub_10071FD0(&self->param_64, self->param_0C, self->param_10, reinterpret_cast<uint16_t*>(g_1037EFE0[2]), g_1037EDE0);
    sub_10071FD0(&self->param_94, self->param_0C, self->param_10, reinterpret_cast<uint16_t*>(g_1037EFE0[3]), g_1037EDE0);
    sub_1006B410(&self->param_64, 11);
    sub_1006B410(&self->param_94, 12);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_1006CC60_de(GameData3* self)
{
    if (!self->param_00)
        return;

    auto* const g = globals_;

    int* g_1037EFE0 = g->getValue<int*>(0x37EFA0);   // get value at 0x37EFE0 as int*
    int16_t* srcRect = reinterpret_cast<int16_t*>(g_1037EFE0[1]);
    if (!srcRect)    // self is always not nullptr
        return;

    Rect dstRect;
    dstRect.x = srcRect[0];
    dstRect.y = srcRect[1];
    dstRect.width = srcRect[2] + srcRect[0] - 1;
    const int y2 = srcRect[3] + srcRect[1] - 1;

    const int verticalOffset = g->getValue<int>(0x34FEC4) - y2 + dstRect.y - 1;
    dstRect.y += verticalOffset;
    dstRect.height = y2 + verticalOffset;

    auto funcArray = reinterpret_cast<void(__thiscall**)(GameData3*, int, Rect*, int, int, uint32_t)>(self->param_00);
    auto func19 = funcArray[19];
    func19(self, 0x50414E4C, &dstRect, 10, -1, 0);

    int* g_10353030 = g->getPtr<int>(0x352FE8);
    int* g_1037EDE0 = g->getPtr<int>(0x37EDA0);
    int* g_10295434 = g->getValue<int*>(0x295404);

    auto sub_10071850 = g->getFn<void(__thiscall)(GameData3*, int)>(0x74450);
    auto sub_1006BC50 = g->getFn<void(__thiscall)(int*, GameData3*, int, int)>(0x6E540);
    auto sub_10072980 = g->getFn<void(__thiscall)(GameData3*, int*, int, int, int)>(0x75560);
    auto sub_100718D0 = g->getFn<GameData4 * (__thiscall)(GameData3*, int, int, int, int, int*, int, int*, int*, int)>(0x744D0);
    auto sub_10071FD0 = g->getFn<void(__thiscall)(uint32_t*, uint32_t, uint32_t, uint16_t*, int*)>(0x74BB0);
    auto sub_1006B410 = g->getFn<void(__cdecl)(uint32_t*, int)>(0x6DD10);

    sub_10071850(self, *g_1037EFE0);
    sub_1006BC50(g_10353030, self, self->param_60[40], self->param_60[41]);
    sub_10072980(self, g_10353030, 20, 100, 0);
    GameData4* gd4 = sub_100718D0(self, 2, 1, 2, 2, &g_1037EFE0[17], g_1037EFE0[17], g_1037EDE0, g_10295434, 24);
    gd4->param_0D = 10; // if gd4 was not allocated, it will crash in this or another function

    sub_10071FD0(&self->param_64, self->param_0C, self->param_10, reinterpret_cast<uint16_t*>(g_1037EFE0[2]), g_1037EDE0);
    sub_10071FD0(&self->param_94, self->param_0C, self->param_10, reinterpret_cast<uint16_t*>(g_1037EFE0[3]), g_1037EDE0);
    sub_1006B410(&self->param_64, 11);
    sub_1006B410(&self->param_94, 12);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_1006CC60_fr(GameData3* self)
{
    if (!self->param_00)
        return;

    auto* const g = globals_;

    int* g_1037EFE0 = g->getValue<int*>(0x382FC0);   // get value at 0x37EFE0 as int*
    int16_t* srcRect = reinterpret_cast<int16_t*>(g_1037EFE0[1]);
    if (!srcRect)    // self is always not nullptr
        return;

    Rect dstRect;
    dstRect.x = srcRect[0];
    dstRect.y = srcRect[1];
    dstRect.width = srcRect[2] + srcRect[0] - 1;
    const int y2 = srcRect[3] + srcRect[1] - 1;

    const int verticalOffset = g->getValue<int>(0x353EE4) - y2 + dstRect.y - 1;
    dstRect.y += verticalOffset;
    dstRect.height = y2 + verticalOffset;

    auto funcArray = reinterpret_cast<void(__thiscall**)(GameData3*, int, Rect*, int, int, uint32_t)>(self->param_00);
    auto func19 = funcArray[19];
    func19(self, 0x50414E4C, &dstRect, 10, -1, 0);

    int* g_10353030 = g->getPtr<int>(0x357008);
    int* g_1037EDE0 = g->getPtr<int>(0x382DC0);
    int* g_10295434 = g->getValue<int*>(0x299424);

    auto sub_10071850 = g->getFn<void(__thiscall)(GameData3*, int)>(0x74470);
    auto sub_1006BC50 = g->getFn<void(__thiscall)(int*, GameData3*, int, int)>(0x6E5C0);
    auto sub_10072980 = g->getFn<void(__thiscall)(GameData3*, int*, int, int, int)>(0x755A0);
    auto sub_100718D0 = g->getFn<GameData4 * (__thiscall)(GameData3*, int, int, int, int, int*, int, int*, int*, int)>(0x74500);
    auto sub_10071FD0 = g->getFn<void(__thiscall)(uint32_t*, uint32_t, uint32_t, uint16_t*, int*)>(0x74BE0);
    auto sub_1006B410 = g->getFn<void(__cdecl)(uint32_t*, int)>(0x6DD90);

    sub_10071850(self, *g_1037EFE0);
    sub_1006BC50(g_10353030, self, self->param_60[40], self->param_60[41]);
    sub_10072980(self, g_10353030, 20, 100, 0);
    GameData4* gd4 = sub_100718D0(self, 2, 1, 2, 2, &g_1037EFE0[17], g_1037EFE0[17], g_1037EDE0, g_10295434, 24);
    gd4->param_0D = 10; // if gd4 was not allocated, it will crash in this or another function

    sub_10071FD0(&self->param_64, self->param_0C, self->param_10, reinterpret_cast<uint16_t*>(g_1037EFE0[2]), g_1037EDE0);
    sub_10071FD0(&self->param_94, self->param_0C, self->param_10, reinterpret_cast<uint16_t*>(g_1037EFE0[3]), g_1037EDE0);
    sub_1006B410(&self->param_64, 11);
    sub_1006B410(&self->param_94, 12);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006D940()
{
    auto* const g = globals_;

    auto sub_1006AE80 = g->getFn<void(__thiscall)(int*, int, int, int, int)>(0x6AE80);
    auto sub_100562F0 = g->getFn<int(__thiscall)(int*, GameData*)>(0x562F0);
    auto sub_10056330 = g->getFn<int(__thiscall)(int*, GameData*)>(0x56330);
    auto sub_1006D2E0 = g->getFn<void()>(0x6D2E0);
    auto sub_1006D300 = g->getFn<void()>(0x6D300);
    auto sub_1006D4D0 = g->getFn<void()>(0x6D4D0);
    auto sub_10049EC0 = g->getFn<void(__cdecl)(int, int, int, int, void*)>(0x49EC0);
    auto sub_10049FF0 = g->getFn<void(__cdecl)(int, int, int, int, void*)>(0x49FF0);
    auto sub_1006D810 = g->getFn<int(__cdecl)(int, int, int, int)>(0x6D810);
    auto sub_1006D8D0 = g->getFn<int(__cdecl)(int, int, int, int)>(0x6D8D0);
    auto sub_1004DDC0 = g->getFn<void()>(0x4DDC0);


    ModuleStateLong* const cadPtr = reinterpret_cast<ModuleStateLong*>(g->getValue<uintptr_t>(0x384474) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)));
    auto resetStencilSurface = cadPtr->actionsPostfix.resetStencilSurface;

    uint16_t paletteWord = g->getValue<uint16_t>(0x383EFE);

    uint32_t low = 0;
    low |= (cadPtr->actualRedMask & (static_cast<uint32_t>((paletteWord & 0xF800u) >> cadPtr->redOffset)));
    low |= (cadPtr->actualBlueMask & (static_cast<uint32_t>(((paletteWord & 0x001Fu) << 11) >> static_cast<uint8_t>(cadPtr->blueOffset))));
    low |= (cadPtr->actualGreenMask & (static_cast<uint32_t>(((paletteWord & 0x07E0u) << 5) >> static_cast<uint8_t>(cadPtr->greenOffset))));

    cadPtr->backSurfaceShadePixel = (low & 0xFFFFu) | ((low & 0xFFFFu) << 16);


    int v9[4];
    const int xRight = g->getValue<int>(0x37E91C);
    const int yBottom = g->getValue<int>(0x37E918);
    sub_1006AE80(v9, 0, 0, xRight - 1, yBottom - 1);

    int* const div16Ptr = g->getPtr<int>(0x351728);

    int x0 = v9[0] >> 4;
    int x1 = v9[2] >> 4;
    int y0 = v9[1] >> 3;
    int y1 = v9[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);


    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x351730
        for (int j = x0; j <= x1; ++j)
        {
            // Branchless form of: if (val & 1) val = (val & 0xFB) | 0x1A; (vectorizes)
            const uint8_t val = line[j];
            const uint8_t m = static_cast<uint8_t>(0u - (val & 1u));   // 0x00 or 0xFF
            const uint8_t hit = static_cast<uint8_t>((val & 0xFB) | 0x1A);
            line[j] = static_cast<uint8_t>((val & ~m) | (hit & m));
        }
    }


    GameData gd{};
    gd.x = 0;
    gd.y = 0;
    gd.maxX = 0x7FFFFFFF;
    gd.maxY = 0x7FFFFFFF;
    gd.mask = 1;
    gd.maskValue = static_cast<uint8_t>(-2);

    if (sub_100562F0(div16Ptr, &gd))
    {
        *g->getPtr<int>(0x37B16C) = g->getValue<int>(0x37E924);
        *g->getPtr<int>(0x37B174) = g->getValue<int>(0x37E924) + xRight - 1;
        *g->getPtr<int>(0x37B170) = g->getValue<int>(0x37E920);
        *g->getPtr<int>(0x37B178) = g->getValue<int>(0x37E920) + yBottom - 1;

        sub_1004DDC0();
        sub_1006D2E0();

        do
        {
            cadPtr->windowRect.x = gd.alignX;
            cadPtr->windowRect.y = gd.alignY;
            cadPtr->windowRect.width = gd.allowX;
            cadPtr->windowRect.height = gd.allowY;

            resetStencilSurface();

            sub_10049EC0(
                gd.alignX + g->getValue<int>(0x37E924),
                gd.alignY + g->getValue<int>(0x37E920),
                g->getValue<int>(0x37E924) + gd.allowX,
                g->getValue<int>(0x37E920) + gd.allowY,
                sub_1006D810);

            sub_1006D300();

            sub_10049FF0(
                gd.alignX + g->getValue<int>(0x37E924),
                gd.alignY + g->getValue<int>(0x37E920),
                g->getValue<int>(0x37E924) + gd.allowX,
                g->getValue<int>(0x37E920) + gd.allowY,
                sub_1006D8D0);

            sub_1006D4D0();
        } while (sub_10056330(div16Ptr, &gd));
    }
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006D940_hd()
{
    auto* const g = globals_;

    auto sub_1006AE80 = g->getFn<void(__thiscall)(int*, int, int, int, int)>(0x6AE80);
    auto sub_100562F0 = g->getFn<int(__thiscall)(int*, GameData*)>(0x562F0);
    auto sub_10056330 = g->getFn<int(__thiscall)(int*, GameData*)>(0x56330);
    auto sub_1006D2E0 = g->getFn<void()>(0x6D2E0);
    auto sub_1006D300 = g->getFn<void()>(0x6D300);
    auto sub_1006D4D0 = g->getFn<void()>(0x6D4D0);
    auto sub_10049EC0 = g->getFn<void(__cdecl)(int, int, int, int, void*)>(0x49EC0);
    auto sub_10049FF0 = g->getFn<void(__cdecl)(int, int, int, int, void*)>(0x49FF0);
    auto sub_1006D810 = g->getFn<int(__cdecl)(int, int, int, int)>(0x6D810);
    auto sub_1006D8D0 = g->getFn<int(__cdecl)(int, int, int, int)>(0x6D8D0);
    auto sub_1004DDC0 = g->getFn<void()>(0x4DDC0);


    ModuleStateLong* const cadPtr = reinterpret_cast<ModuleStateLong*>(g->getValue<uintptr_t>(0x384474) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)));
    auto resetStencilSurface = cadPtr->actionsPostfix.resetStencilSurface;

    uint16_t paletteWord = g->getValue<uint16_t>(0x383EFE);

    uint32_t low = 0;
    low |= (cadPtr->actualRedMask & (static_cast<uint32_t>((paletteWord & 0xF800u) >> cadPtr->redOffset)));
    low |= (cadPtr->actualBlueMask & (static_cast<uint32_t>(((paletteWord & 0x001Fu) << 11) >> static_cast<uint8_t>(cadPtr->blueOffset))));
    low |= (cadPtr->actualGreenMask & (static_cast<uint32_t>(((paletteWord & 0x07E0u) << 5) >> static_cast<uint8_t>(cadPtr->greenOffset))));

    cadPtr->backSurfaceShadePixel = (low & 0xFFFFu) | ((low & 0xFFFFu) << 16);


    int v9[4];
    const int xRight = g->getValue<int>(0x37E91C);
    const int yBottom = g->getValue<int>(0x37E918);
    sub_1006AE80(v9, 0, 0, xRight - 1, yBottom - 1);

    int* const div16Ptr = g->getPtr<int>(0x3AD000);

    int x0 = v9[0] >> 4;
    int x1 = v9[2] >> 4;
    int y0 = v9[1] >> 3;
    int y1 = v9[3] >> 3;

    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);

    x1 = std::min(x1, *div16Ptr - 1);
    y1 = std::min(y1, *(div16Ptr + 1) - 1);


    for (int row = y0; row <= y1; ++row)
    {
        uint8_t* line = reinterpret_cast<uint8_t*>(div16Ptr + 2) + kRowStrideByteSize * row; // 0x351730
        for (int j = x0; j <= x1; ++j)
        {
            // Branchless form of: if (val & 1) val = (val & 0xFB) | 0x1A; (vectorizes)
            const uint8_t val = line[j];
            const uint8_t m = static_cast<uint8_t>(0u - (val & 1u));   // 0x00 or 0xFF
            const uint8_t hit = static_cast<uint8_t>((val & 0xFB) | 0x1A);
            line[j] = static_cast<uint8_t>((val & ~m) | (hit & m));
        }
    }


    GameData gd{};
    gd.x = 0;
    gd.y = 0;
    gd.maxX = 0x7FFFFFFF;
    gd.maxY = 0x7FFFFFFF;
    gd.mask = 1;
    gd.maskValue = static_cast<uint8_t>(-2);

    if (sub_100562F0(div16Ptr, &gd))
    {
        *g->getPtr<int>(0x37B16C) = g->getValue<int>(0x37E924);
        *g->getPtr<int>(0x37B174) = g->getValue<int>(0x37E924) + xRight - 1;
        *g->getPtr<int>(0x37B170) = g->getValue<int>(0x37E920);
        *g->getPtr<int>(0x37B178) = g->getValue<int>(0x37E920) + yBottom - 1;

        sub_1004DDC0();
        sub_1006D2E0();

        do
        {
            cadPtr->windowRect.x = gd.alignX;
            cadPtr->windowRect.y = gd.alignY;
            cadPtr->windowRect.width = gd.allowX;
            cadPtr->windowRect.height = gd.allowY;

            resetStencilSurface();

            sub_10049EC0(
                gd.alignX + g->getValue<int>(0x37E924),
                gd.alignY + g->getValue<int>(0x37E920),
                g->getValue<int>(0x37E924) + gd.allowX,
                g->getValue<int>(0x37E920) + gd.allowY,
                sub_1006D810);

            sub_1006D300();

            sub_10049FF0(
                gd.alignX + g->getValue<int>(0x37E924),
                gd.alignY + g->getValue<int>(0x37E920),
                g->getValue<int>(0x37E924) + gd.allowX,
                g->getValue<int>(0x37E920) + gd.allowY,
                sub_1006D8D0);

            sub_1006D4D0();
        } while (sub_10056330(div16Ptr, &gd));
    }
}

void __declspec(noinline) __fastcall GameDllHooks::sub_1006DC40(int* self, void* /*dummy*/, int a2, int a3, int a4, int a5, uint8_t a6, char a7, char a8)
{
    int v8 = a2 >> 4;
    int v9 = a4 >> 4;
    int v10 = a3 >> 3;
    int v11 = a5 >> 3;
    int* v13;

    if (a2 >> 4 < 0)
        v8 = 0;
    if (v10 < 0)
        v10 = 0;
    if (v9 >= self[0])
        v9 = self[0] - 1;
    if (v11 >= self[1])
        v11 = self[1] - 1;
    if (v10 <= v11)
    {
        v13 = &self[(v10 << (kRowStrideShift - 2)) + 2];
        int a2a = v11 - v10 + 1;
        do
        {
            for (int i = v8; i <= v9; ++i)
            {
                const uint8_t v15 = *((uint8_t*)v13 + i);
                if ((v15 & a6) != 0)
                    *((uint8_t*)v13 + i) = a8 | a7 & v15;
            }
            v13 += kRowStrideByteSize / sizeof(v13);
            --a2a;
        } while (a2a);
    }
}


void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1C13FE),
        g->getValue<int>(0xC14EC),
        g->getValue<int>(0xC14F0),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x384474) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x37E920),
        g->getValue<int>(0x37E924),
        g->getValue<int>(0x37E91C),
        g->getValue<int>(0x37E918),

        g->getPtr<int>(0x351728),
        g->getValue<uint8_t>(0x383CB9),
        g->getPtr<uint8_t>(0x37C598)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_de()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1C13C6),
        g->getValue<int>(0xC14B4),
        g->getValue<int>(0xC14B8),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x38446C) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x37E8E0),
        g->getValue<int>(0x37E8E4),
        g->getValue<int>(0x37E8DC),
        g->getValue<int>(0x37E8D8),

        g->getPtr<int>(0x3516E0),
        g->getValue<uint8_t>(0x383C8D),
        g->getPtr<uint8_t>(0x37C554)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_fr()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1C53E6),
        g->getValue<int>(0xC54D4),
        g->getValue<int>(0xC54D8),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x388598) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x382900),
        g->getValue<int>(0x382904),
        g->getValue<int>(0x3828FC),
        g->getValue<int>(0x3828F8),

        g->getPtr<int>(0x355700),
        g->getValue<uint8_t>(0x387CAD),
        g->getPtr<uint8_t>(0x380574)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_hd_v1_2()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1C13FE),
        g->getValue<int>(0xC14EC),
        g->getValue<int>(0xC14F0),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x384474) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x37E920),
        g->getValue<int>(0x37E924),
        g->getValue<int>(0x37E91C),
        g->getValue<int>(0x37E918),

        g->getPtr<int>(0x3AD000),
        g->getValue<uint8_t>(0x383CB9),
        g->getPtr<uint8_t>(0x3B2002)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_v1_0_ru()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1AEF4E),
        g->getValue<int>(0xAF03C),
        g->getValue<int>(0xAF040),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x370EE4) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x36C020),
        g->getValue<int>(0x36C024),
        g->getValue<int>(0x36C01C),
        g->getValue<int>(0x36C018),

        g->getPtr<int>(0x33EE20),
        g->getValue<uint8_t>(0x37099D),
        g->getPtr<uint8_t>(0x369C94)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_v1_2_en()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1C1436),
        g->getValue<int>(0xC1524),
        g->getValue<int>(0xC1528),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x3844FC) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x37E978),
        g->getValue<int>(0x37E97C),
        g->getValue<int>(0x37E974),
        g->getValue<int>(0x37E970),

        g->getPtr<int>(0x351778),
        g->getValue<uint8_t>(0x383D1D),
        g->getPtr<uint8_t>(0x37C5EC)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_hd_v1_1()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x1AEF4E),
        g->getValue<int>(0xAF03C),
        g->getValue<int>(0xAF040),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x370EE4) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x36C020),
        g->getValue<int>(0x36C024),
        g->getValue<int>(0x36C01C),
        g->getValue<int>(0x36C018),

        g->getPtr<int>(0x39A000),
        g->getValue<uint8_t>(0x37099D),
        g->getPtr<uint8_t>(0x39F002)
    };

    drawFogOnWorld(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_v2_2()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x64219C),
        g->getValue<int>(0x142384),
        g->getValue<int>(0x142388),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x106F6E4) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x106A130),
        g->getValue<int>(0x106A134),
        g->getValue<int>(0x106A12C),
        g->getValue<int>(0x106A128),

        g->getPtr<int>(0x103CF10),
        g->getValue<uint8_t>(0x106F069),
        g->getPtr<uint8_t>(0x1067DA4)
    };

    drawFogOnWorld_v2(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_rw()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x6311B4),
        g->getValue<int>(0x13139C),
        g->getValue<int>(0x1313A0),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x10AEABC) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x10A9508),
        g->getValue<int>(0x10A950C),
        g->getValue<int>(0x10A9504),
        g->getValue<int>(0x10A9500),

        g->getPtr<int>(0x107C2E8),
        g->getValue<uint8_t>(0x10AE441),
        g->getPtr<uint8_t>(0x10A717C)
    };

    drawFogOnWorld_v2(data);
}

void __declspec(noinline) __stdcall  GameDllHooks::sub_1006F120_bg()
{
    auto* const g = globals_;

    FogDrawData data
    {
        g->getPtr<uint8_t>(0x631364),
        g->getValue<int>(0x13154C),
        g->getValue<int>(0x131550),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x109EC6C) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),

        g->getValue<int>(0x10996B8),
        g->getValue<int>(0x10996BC),
        g->getValue<int>(0x10996B4),
        g->getValue<int>(0x10996B0),

        g->getPtr<int>(0x106C498),
        g->getValue<uint8_t>(0x109E5F1),
        g->getPtr<uint8_t>(0x109732C)
    };

    drawFogOnWorld_v2(data);
}


void __declspec(noinline) __cdecl GameDllHooks::sub_10099E01(void* mem)
{
    if (!mem)
        return;

    auto* const g = globals_;

    HANDLE hHeap = g->getValue<HANDLE>(0x3A7FD0);

    __try
    {
        const int dword_103A7FD4 = g->getValue<int>(0x3A7FD4);

        const auto _lock = g->getFn<void(__cdecl)(int)>(0x9C8F4);
        const auto _unlock = g->getFn<void(__cdecl)(int)>(0x9C955);
        const auto __sbh_find_block = g->getFn<void* (__cdecl)(void*)>(0x9D9C8);
        const auto __sbh_free_block = g->getFn<void(__cdecl)(void*, void*)>(0x9D9F3);
        const auto small_find = g->getFn<void* (__cdecl)(void*, uint32_t**, uint32_t*)>(0x9E723);
        const auto small_free = g->getFn<void(__cdecl)(uint32_t*, int, void*)>(0x9E77A);

        void* v1;
        uint32_t* a2;
        uint32_t a3;
        if (dword_103A7FD4 == 3)
        {
            _lock(9);
            v1 = __sbh_find_block(mem);
            if (v1)
                __sbh_free_block(v1, mem);
            _unlock(9);

            if (!v1 && is_valid_ptr(mem))
                HeapFree(hHeap, 0, mem);
        }
        else if (dword_103A7FD4 != 2)
        {
            HeapFree(hHeap, 0, mem);
        }
        else
        {
            _lock(9);
            v1 = small_find(mem, &a2, &a3);
            if (v1)
                small_free(a2, a3, v1);
            _unlock(9);

            if (!v1 && is_valid_ptr(mem))
                HeapFree(hHeap, 0, mem);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

void __declspec(noinline) __cdecl GameDllHooks::sub_10099E01_de(void* mem)
{
    if (!mem)
        return;

    auto* const g = globals_;

    HANDLE hHeap = g->getValue<HANDLE>(0x3A7FCC);

    __try
    {
        const auto _lock = g->getFn<void(__cdecl)(int)>(0x9F6C4);
        const auto _unlock = g->getFn<void(__cdecl)(int)>(0x9F725);
        const auto __sbh_find_block = g->getFn<void* (__cdecl)(void*)>(0xA05C5);
        const auto __sbh_free_block = g->getFn<void(__cdecl)(const void*, void*)>(0xA05F0);

        _lock(9);
        const void* v1 = __sbh_find_block(mem);
        if (v1)
        {
            __sbh_free_block(v1, mem);
            _unlock(9);
        }
        else
        {
            _unlock(9);
            if (is_valid_ptr(mem))
                HeapFree(hHeap, 0, mem);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

void __declspec(noinline) __cdecl GameDllHooks::sub_10099E01_fr(void* mem)
{
    if (!mem)
        return;

    auto* const g = globals_;

    HANDLE hHeap = g->getValue<HANDLE>(0x3BB0F0);

    __try
    {
        const int dword_103A7FD4 = g->getValue<int>(0x3BB0F4);

        const auto _lock = g->getFn<void(__cdecl)(int)>(0x9FFC4);
        const auto _unlock = g->getFn<void(__cdecl)(int)>(0xA0025);
        const auto __sbh_find_block = g->getFn<void* (__cdecl)(void*)>(0xA1098);
        const auto __sbh_free_block = g->getFn<void(__cdecl)(void*, void*)>(0xA10C3);
        const auto small_find = g->getFn<void* (__cdecl)(void*, uint32_t**, uint32_t*)>(0xA1DF3);
        const auto small_free = g->getFn<void(__cdecl)(uint32_t*, int, void*)>(0xA1E4A);

        void* v1;
        uint32_t* a2;
        uint32_t a3;
        if (dword_103A7FD4 == 3)
        {
            _lock(9);
            v1 = __sbh_find_block(mem);
            if (v1)
                __sbh_free_block(v1, mem);
            _unlock(9);

            if (!v1 && is_valid_ptr(mem))
                HeapFree(hHeap, 0, mem);
        }
        else if (dword_103A7FD4 != 2)
        {
            HeapFree(hHeap, 0, mem);
        }
        else
        {
            _lock(9);
            v1 = small_find(mem, &a2, &a3);
            if (v1)
                small_free(a2, a3, v1);
            _unlock(9);

            if (!v1 && is_valid_ptr(mem))
                HeapFree(hHeap, 0, mem);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

bool GameDllHooks::is_valid_ptr(void* p)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)))
        return false;

    if (mbi.State != MEM_COMMIT)
        return false;

    if (!(mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)))
        return false;

    return true;
}


void __declspec(noinline) __fastcall GameDllHooks::sub_100AC870(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    ReadStrategicMapData data
    {
        g->getFn<void(__thiscall)(HANDLE*)>(0xCBF50),
        g->getFn<bool(__thiscall)(HANDLE*, const char*, int)>(0xCC010),
        g->getFn<uint32_t(__thiscall)(HANDLE*)>(0xCC240),
        g->getFn<void(__thiscall)(HANDLE*, void*, uint32_t)>(0xCC150),
        g->getFn<void(__thiscall)(HANDLE*)>(0xCC130),
        g->getFn<void(__thiscall)(HANDLE*)>(0xCBF80),
        g->getPtr<char>(0xFC714),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x106F6E4) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),
        g->getPtr<void* (__cdecl)(size_t)>(0xD9409)
    };

    readStrategicMapFromFile(mapData, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A8AF0_v2_3(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    ReadStrategicMapData data
    {
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6320),
        g->getFn<bool(__thiscall)(HANDLE*, const char*, int)>(0xC63E0),
        g->getFn<uint32_t(__thiscall)(HANDLE*)>(0xC6610),
        g->getFn<void(__thiscall)(HANDLE*, void*, uint32_t)>(0xC6520),
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6500),
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6350),
        g->getPtr<char>(0xEC908),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x10AEABC) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),
        g->getPtr<void* (__cdecl)(size_t)>(0xD1829)
    };

    readStrategicMapFromFile(mapData, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A8AF0_v2_4(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    ReadStrategicMapData data
    {
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6330),
        g->getFn<bool(__thiscall)(HANDLE*, const char*, int)>(0xC63F0),
        g->getFn<uint32_t(__thiscall)(HANDLE*)>(0xC6620),
        g->getFn<void(__thiscall)(HANDLE*, void*, uint32_t)>(0xC6530),
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6510),
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6360),
        g->getPtr<char>(0xEC908),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x10AEABC) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),
        g->getPtr<void* (__cdecl)(size_t)>(0xD1839)
    };

    readStrategicMapFromFile(mapData, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A8AF0_bg(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    ReadStrategicMapData data
    {
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6180),
        g->getFn<bool(__thiscall)(HANDLE*, const char*, int)>(0xC6240),
        g->getFn<uint32_t(__thiscall)(HANDLE*)>(0xC6470),
        g->getFn<void(__thiscall)(HANDLE*, void*, uint32_t)>(0xC6380),
        g->getFn<void(__thiscall)(HANDLE*)>(0xC6360),
        g->getFn<void(__thiscall)(HANDLE*)>(0xC61B0),
        g->getPtr<char>(0xECB28),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x109EC6C) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites))),
        g->getPtr<void* (__cdecl)(size_t)>(0xD1689)
    };

    readStrategicMapFromFile(mapData, data);
}


void __declspec(noinline) __fastcall GameDllHooks::sub_100ACDE0(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    FogOnStrategicMap data
    {
        g->getFn<void(__cdecl)(int*, int, int, int, int)>(0x97740),
        g->getFn<void(__thiscall)(UiStrategicMapElement*)>(0xA1110),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xAC790),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xAC800),
        g->getFn<void(__stdcall)(int, int, int)>(0xC3420),
        g->getValue<uintptr_t*>(0x106F69C),
        g->getValue<UnitData*>(0x10F258),
        105,
        g->getValue<int16_t>(0x106F12E),
        g->getValue<int>(0x142384),
        g->getValue<int>(0x142388),
        g->getValue<int>(0x106A130),
        g->getValue<int>(0x106A134),
        g->getValue<uint8_t>(0x106F069),
        g->getPtr<uint8_t>(0x64219C),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x106F6E4) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)))
    };

    drawFogOnStrategicMap(mapData, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A9060_v2_3(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    FogOnStrategicMap data
    {
        g->getFn<void(__cdecl)(int*, int, int, int, int)>(0x94A30),
        g->getFn<void(__thiscall)(UiStrategicMapElement*)>(0x9DBE0),

        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A10),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A80),
        g->getFn<void(__stdcall)(int, int, int)>(0xBE2D0),
        g->getValue<uintptr_t*>(0x10AEA74),

        g->getValue<UnitData*>(0xFCC90),
        113,
        g->getValue<int16_t>(0x10AE506),

        g->getValue<int>(0x13139C),
        g->getValue<int>(0x1313A0),
        g->getValue<int>(0x10A9508),
        g->getValue<int>(0x10A950C),

        g->getValue<uint8_t>(0x10AE441),
        g->getPtr<uint8_t>(0x6311B4),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x10AEABC) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)))
    };

    drawFogOnStrategicMap(mapData, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A9060_v2_4(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    FogOnStrategicMap data
    {
        g->getFn<void(__cdecl)(int*, int, int, int, int)>(0x94A30),
        g->getFn<void(__thiscall)(UiStrategicMapElement*)>(0x9DBE0),

        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A10),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A80),
        g->getFn<void(__stdcall)(int, int, int)>(0xBE2E0),
        g->getValue<uintptr_t*>(0x10AEA74),

        g->getValue<UnitData*>(0xFCC90),
        113,
        g->getValue<int16_t>(0x10AE506),

        g->getValue<int>(0x13139C),
        g->getValue<int>(0x1313A0),
        g->getValue<int>(0x10A9508),
        g->getValue<int>(0x10A950C),

        g->getValue<uint8_t>(0x10AE441),
        g->getPtr<uint8_t>(0x6311B4),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x10AEABC) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)))
    };

    drawFogOnStrategicMap(mapData, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A9060_bg(UiStrategicMapElement* mapData)
{
    auto* const g = globals_;

    FogOnStrategicMap data
    {
        g->getFn<void(__cdecl)(int*, int, int, int, int)>(0x94A00),
        g->getFn<void(__thiscall)(UiStrategicMapElement*)>(0x9DBB0),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA89E0),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A50),
        g->getFn<void(__stdcall)(int, int, int)>(0xBE2B0),
        g->getValue<uintptr_t*>(0x109EC24),
        g->getValue<UnitData*>(0xFCE40),
        113,
        g->getValue<int16_t>(0x109E6B6),
        g->getValue<int>(0x13154C),
        g->getValue<int>(0x131550),
        g->getValue<int>(0x10996B8),
        g->getValue<int>(0x10996BC),
        g->getValue<uint8_t>(0x109E5F1),
        g->getPtr<uint8_t>(0x631364),
        reinterpret_cast<ModuleStateBase*>(g->getValue<uintptr_t>(0x109EC6C) - (offsetof(ModuleStateBase, windowRect) - offsetof(ModuleStateBase, fogSprites)))
    };

    drawFogOnStrategicMap(mapData, data);
}


void __declspec(noinline) __fastcall GameDllHooks::sub_100AD2C0(UiStrategicMapElement* self, void* /*dummy*/, int offsetX, int offsetY)
{
    auto* const g = globals_;

    ScreenRectDrawData data
    {
        g->getFn<void(__thiscall)(UiElementBase*, int, int)>(0xA11E0),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int)>(0x99880),
        g->getValue<int>(0x142384),
        g->getValue<int>(0x106A130),
        g->getValue<int>(0x106A134)
    };

    drawScreenRectOnStrategicMap(self, offsetX, offsetY, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A97C0(UiStrategicMapElement* self, void* /*dummy*/, int offsetX, int offsetY)
{
    auto* const g = globals_;

    ScreenRectDrawData data
    {
        g->getFn<void(__thiscall)(UiElementBase*, int, int)>(0x9DCB0),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int)>(0x96A00),
        g->getValue<int>(0x13139C),
        g->getValue<int>(0x10A9508),
        g->getValue<int>(0x10A950C)
    };

    drawScreenRectOnStrategicMap(self, offsetX, offsetY, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100A97C0_bg(UiStrategicMapElement* self, void* /*dummy*/, int offsetX, int offsetY)
{
    auto* const g = globals_;

    ScreenRectDrawData data
    {
        g->getFn<void(__thiscall)(UiElementBase*, int, int)>(0x9DC80),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int)>(0x969D0),
        g->getValue<int>(0x13154C),
        g->getValue<int>(0x10996B8),
        g->getValue<int>(0x10996BC)
    };

    drawScreenRectOnStrategicMap(self, offsetX, offsetY, data);
}


void __declspec(noinline) __fastcall GameDllHooks::sub_100C3830(PlaneData* self, void* /*dummy*/, int halfScreenWidth, int vertCenterMargin, int scale)
{
    auto* const g = globals_;

    PlaneMapDrawData data
    {
        g->getPtr<UiStrategicMapElement>(0x106EC18),
        g->getPtr<uint16_t>(0x106F0EC),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xAC790),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xAC800),
        halfScreenWidth,
        vertCenterMargin,
        scale
    };

    drawPlaneCrossOnStrategicMap(self, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100BE6F0(PlaneData* self, void* /*dummy*/, int halfScreenWidth, int vertCenterMargin, int scale)
{
    auto* const g = globals_;

    PlaneMapDrawData data
    {
        g->getPtr<UiStrategicMapElement>(0x10ADFF0),
        g->getPtr<uint16_t>(0x10AE4C4),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A10),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A80),
        halfScreenWidth,
        vertCenterMargin,
        scale
    };

    drawPlaneCrossOnStrategicMap(self, data);
}

void __declspec(noinline) __fastcall GameDllHooks::sub_100BE6C0(PlaneData* self, void* /*dummy*/, int halfScreenWidth, int vertCenterMargin, int scale)
{
    auto* const g = globals_;

    PlaneMapDrawData data
    {
        g->getPtr<UiStrategicMapElement>(0x109E1A0),
        g->getPtr<uint16_t>(0x109E674),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA89E0),
        g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int16_t)>(0xA8A50),
        halfScreenWidth,
        vertCenterMargin,
        scale
    };

    drawPlaneCrossOnStrategicMap(self, data);
}

void __declspec(noinline) __fastcall GameDllHooks::drawMinimapViewportRect(
    UiElementBase* self, void* /*dummy*/, int x, int y, int width, int height, int color)
{
    Zoom::State& zoom = Zoom::GetState();
    const int scaledWidth = zoom.viewportExtent(width);
    const int scaledHeight = zoom.viewportExtent(height);
    x += zoom.viewportOffsetX(width);
    y += zoom.viewportOffsetY(height);

    auto* const g = globals_;
    // The game repaints the minimap only around its own (unzoomed) rectangle: put the map back
    // under the lines drawn last time (0x1009A050: left, top, right, bottom, inclusive), or a
    // zoom change leaves them on it. The caller draws the units after this.
    static const UiElementBase* lastSelf = nullptr;
    static int last[4] = {};  // x, y, width, height
    const auto drawMap = g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int)>(0x9A050);
    const int now[4] = { x, y, scaledWidth, scaledHeight };
    if (lastSelf == self && !std::equal(now, now + 4, last))
    {
        // Inside the surface's buffer ([+0x21], buffer pixels, inclusive), as the draw does not
        // clip; not its clip rectangle, which the game narrows to its own rectangle's area.
        const auto* surface = *reinterpret_cast<UiElementBase* const*>(reinterpret_cast<const uint8_t*>(self) + 0x21);
        const int area[4] = { 0, 0, surface->rightX - surface->leftX, surface->bottomY - surface->topY };
        const int l = last[0], t = last[1], r = last[0] + last[2] - 1, b = last[1] + last[3] - 1;
        const auto line = [&](int x0, int y0, int x1, int y1)
        {
            x0 = std::max(x0, area[0]); y0 = std::max(y0, area[1]);
            x1 = std::min(x1, area[2]); y1 = std::min(y1, area[3]);
            if (x0 <= x1 && y0 <= y1)
                drawMap(self, x0, y0, x1, y1);
        };
        line(l, t, r, t);
        line(l, b, r, b);
        line(l, t, l, b);
        line(r, t, r, b);
    }
    lastSelf = self;
    std::copy(now, now + 4, last);

    const auto drawHorizontal = g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int)>(0x995C0);
    const auto drawVertical = g->getFn<void(__thiscall)(UiElementBase*, int, int, int, int)>(0x99640);
    drawHorizontal(self, x, y, scaledWidth, color);
    drawHorizontal(self, x, y + scaledHeight - 1, scaledWidth, color);
    drawVertical(self, x, y, scaledHeight, color);
    drawVertical(self, x + scaledWidth - 1, y, scaledHeight, color);
}

void __declspec(noinline) __cdecl GameDllHooks::writeScreenshotTga(GameFile* file)
{
    if (!file || !file->vtable || !file->vtable->write)
        return;

    auto* const state = g_moduleState;
    const int width = state->surface.width;
    const int height = state->surface.height;

    // Maps a channel value to 0..255. The initial masks describe the surface format,
    // the actual ones could be narrowed by the game
    struct Channel
    {
        uint32_t mask;
        int shift;
        uint8_t levels[256];
    };
    const auto makeChannel = [](const uint32_t mask, Channel& c)
        {
            c.mask = mask;
            c.shift = mask ? std::countr_zero(mask) : 0;
            const uint32_t max = std::min<uint32_t>(mask >> c.shift, 0xFF);
            for (uint32_t v = 0; v <= 0xFF; ++v)
                c.levels[v] = max ? static_cast<uint8_t>((std::min(v, max) * 0xFF + max / 2) / max) : 0;
        };
    const auto level = [](const Channel& c, const uint32_t pixel) -> uint8_t
        {
            return c.levels[std::min<uint32_t>((pixel & c.mask) >> c.shift, 0xFF)];
        };

    Channel red, green, blue;
    makeChannel(state->initialRedMask, red);
    makeChannel(state->initialGreenMask, green);
    makeChannel(state->initialBlueMask, blue);

    const auto write = [file](const void* data, const uint32_t size) -> bool
        {
            return file->vtable->write(file, data, size) == size;
        };

    // Screenshots are requested outside of a frame, so the surface is normally unlocked
    const bool locked = state->surface.renderer == nullptr;
    if (locked && !state->actions.lockDxSurface())
        return;

    const uint8_t* const pixels = static_cast<const uint8_t*>(state->surface.renderer);
    const size_t pitch = state->pitch;

    // Uncompressed true-color, 24 bpp, bottom-up rows: the same format the game wrote
    uint8_t header[18]{};
    header[2] = 2;
    header[12] = static_cast<uint8_t>(width);
    header[13] = static_cast<uint8_t>(width >> 8);
    header[14] = static_cast<uint8_t>(height);
    header[15] = static_cast<uint8_t>(height >> 8);
    header[16] = 24;

    if (pixels && pitch >= static_cast<size_t>(width) * sizeof(Pixel) && write(header, sizeof(header)))
    {
        uint8_t row[Graphics::kMaxWidth * 3];
        const uint32_t rowSize = static_cast<uint32_t>(width) * 3;

        for (int y = height - 1; y >= 0; --y)
        {
            const Pixel* const src = reinterpret_cast<const Pixel*>(pixels + static_cast<size_t>(y) * pitch);

            uint8_t* out = row;
            for (int x = 0; x < width; ++x)
            {
                const uint32_t pixel = src[x];
                *out++ = level(blue, pixel);
                *out++ = level(green, pixel);
                *out++ = level(red, pixel);
            }

            if (!write(row, rowSize))
                break;
        }
    }

    if (locked)
        state->actions.unlockDxSurface();
}


void GameDllHooks::someRandCalc(const SomeRandCalcData& data)
{
    int& randSeed = data.randSeed;

    auto randNext = [&randSeed]() {
        randSeed = 0x41C64E6D * randSeed + 0x3039;
        return HIWORD(randSeed) & 0x7FFF;
        };

    UnkEntry* structPtr = &data.a1[data.a2];
    GameObject* objPtr = structPtr->objPtr;

    if (objPtr == nullptr || structPtr->counter == 0)
        return;

    const int subVal = data.fn_2560(structPtr, 0);

    int tmp = randNext()
        * (objPtr->param_173d + ((subVal * objPtr->param_1741) >> 15));
    if (tmp < 0 || (tmp & 0xFFFF8000) == 0)
    {
        const int index = (data.a4 * randNext()) >> 15;
        const int offset = data.a3[index];

        UnkEntry* targetPtr = &data.a1[offset];
        GameObject* targetObj = targetPtr->objPtr;

        if (targetObj == nullptr)
            return;

        if (targetPtr->param_4 < targetObj->param_B8)
        {
            const int limit = targetObj->param_B8;
            const int computed = targetPtr->param_4
                + objPtr->param_1705
                + ((subVal * objPtr->param_1709) >> 15);

            targetPtr->param_4 = static_cast<uint16_t>(limit >= computed ? computed : limit);

            --structPtr->counter;

            int tmp2 = objPtr->param_1735
                + ((subVal * objPtr->param_1739) >> 15);
            const int v12 = std::min(tmp2 + subVal, 0x8000);

            structPtr->value = static_cast<uint16_t>(v12);
        }
    }
}

void GameDllHooks::drawFogOnWorld(const FogDrawData& data)
{
    uint8_t* const fog0 = data.fogBase;
    uint8_t* const fog1 = fog0 + 0xFF;
    uint8_t* const fog2 = fog0 + 0x100;
    uint8_t* const fog3 = fog0 + 0x101;
    uint8_t* const fog4 = fog0 + 0x200;

    const int offsetPow = 8;
    const int offset = 1 << offsetPow;

    std::memset(data.fogBuf, 0x80, sizeof(((ModuleStateBase*)0)->fogSprites));

    const int v54 = data.mapPosY >> 3;
    const int v59 = data.mapPosX >> 4;

    const int tmp = v54 - 3;
    const int v0 = tmp & 1;
    int v1 = (1 - 2 * (v0 ^ (tmp >> 1)) - (data.mapPosX >> 4)) & 3;

    const int v2 = (data.mapPosX + 16 * (v1 - 3)) >> 1;
    const int v3 = 8 * v0 - 24;

    int v51 = (data.mapPosY + v3 - v2) >> 5;
    int v8 = (data.mapPosY + v3 + v2) >> 5;

    const int len_sar_4 = data.screenWidth >> 4;
    const int v6 = (data.screenWidth >> 4) + 11;

    const int v4 = data.screenHeight >> 3;
    const int v5 = (data.screenHeight >> 3) + 11;

    const int v7 = v0 + 5;

    int v52 = v1;

    // 1. Initialize buffer byte_1037C598
    if (v7 <= v5)
    {
        uint8_t* row = &data.fogBuf[kFogLineByteSize * v7];
        unsigned int count = (v5 - v7 + 2) >> 1;
        int x = v1 + 5;

        do
        {
            int tx = x;
            int ty = v51;
            int mx = v8;
            if (x <= v6)
            {
                int idx = v51 << offsetPow;
                do
                {
                    if (mx >= 4
                        && ty >= 4
                        && mx < data.mapHeight - 4
                        && ty < data.mapWidth - 4
                        && (data.fogMask & fog2[idx + mx]) != 0)
                    {
                        if (row[tx] > 0x40)
                        {
                            if (!(data.fogMask & fog4[idx + mx]) ||
                                !(data.fogMask & fog3[idx + mx]) ||
                                !(data.fogMask & fog0[idx + mx]) ||
                                !(data.fogMask & fog1[idx + mx]))
                            {
                                row[tx] = 0x40;
                            }
                        }
                    }
                    else
                    {
                        row[tx] = 0;
                    }

                    tx += 4;
                    ++mx;
                    --ty;
                    idx -= offset;
                } while (tx <= v6);
            }

            if (v52 < 2)
            {
                x += 2;
                ++v8;
            }
            else
            {
                x -= 2;
                ++v51;
            }
            v52 ^= 2;
            row += kFogDoubleLineByteSize;
        } while (--count);
    }

    // 2. Vertical antialiasing
    int step;
    if (v1 >= 2)
    {
        step = 2;
    }
    else
    {
        v1 += 4;
        step = -2;
    }

    const int xEnd = v6 - 1;
    const int yEnd = v5 - 1;
    if (v0 + 7 < yEnd)
    {
        int x = v1 + 5;

        const int v19 = v0 + 7;
        uint8_t* p = &data.fogBuf[kFogLineByteSize * v19 - 2];
        int cnt = (yEnd - v19 + 1) >> 1;

        do
        {
            for (int xi = x; xi < xEnd;)
            {
                uint8_t a = p[xi - (kFogDoubleLineByteSize - 2)];
                uint8_t b = p[xi + 4];
                xi += 4;
                p[xi - 2] = (p[xi + (kFogDoubleLineByteSize - 2)] + p[xi - 4] + b + a) >> 2;
            }

            x += step;
            step = -step;
            p += kFogDoubleLineByteSize;
        } while (--cnt);
    }

    // 3. Horizontal antialiasing
    const int yMax = yEnd - 2;
    const int xMax = xEnd - 2;
    const int startY = (v54 & 1) + 8;

    if (startY <= yMax)
    {
        uint8_t* p = &data.fogBuf[kFogLineByteSize * startY + 1];
        int cnt = (yMax - startY + 2) >> 1;
        do
        {
            int start_i = ((v59 - 1) & 1) + 8;
            for (int i = start_i; i <= xMax; i += 2)
            {
                p[i - 1] = (p[i] + p[i - 2]) >> 1;
            }

            p += kFogDoubleLineByteSize;
        } while (--cnt);
    }

    // 4. Vertical smoothing
    const int startY2 = ((v54 - 1) & 1) + 8;
    if (startY2 <= yMax)
    {
        uint8_t* p = &data.fogBuf[kFogLineByteSize * (startY2 + 1)];
        int cnt = (yMax - startY2 + 2) >> 1;

        do
        {
            for (int j = 8; j <= xMax; ++j)
            {
                p[j - kFogLineByteSize] = (p[j] + p[j - kFogDoubleLineByteSize]) >> 1;
            }
            p += kFogDoubleLineByteSize;
        } while (--cnt);
    }

    // 5. Update fogSprites. `width` is invariant in the original; skip unchanged
    // 16-cell chunks, per-cell scan only changed ones (same draws, row-major order).
    const int width = len_sar_4 + 9;
    const int rows = v4 + 9;
    if (rows > 0 && width > 0)
    {
        for (int y = 0; y < rows; ++y)
        {
            const uint8_t* src = &data.fogBuf[y * kFogLineByteSize];
            uint8_t* dst = &data.cadPtr->fogSprites[y].unk[0];
            const int screenY = -72 + 8 * y;

            int x = 0;
            for (; x + 16 <= width; x += 16)
            {
                if (std::memcmp(src + x, dst + x, 16) == 0)
                    continue;

                for (int j = x; j < x + 16; ++j)
                {
                    if (src[j] != dst[j])
                    {
                        dst[j] = src[j];
                        const int screenX = -144 + 16 * j;
                        sub_10055E00(data.div16Ptr, nullptr, 24, screenX, screenY, screenX + 31, screenY + 15);
                    }
                }
            }
            for (; x < width; ++x)
            {
                if (src[x] != dst[x])
                {
                    dst[x] = src[x];
                    const int screenX = -144 + 16 * x;
                    sub_10055E00(data.div16Ptr, nullptr, 24, screenX, screenY, screenX + 31, screenY + 15);
                }
            }
        }
    }
}

void GameDllHooks::drawFogOnWorld_v2(const FogDrawData& data)
{
    uint8_t* const fog0 = data.fogBase;
    uint8_t* const fog1 = fog0 + 0x1FF;
    uint8_t* const fog2 = fog0 + 0x200;
    uint8_t* const fog3 = fog0 + 0x201;
    uint8_t* const fog4 = fog0 + 0x400;

    const int offsetPow = 9;
    const int offset = 1 << offsetPow;

    std::memset(data.fogBuf, 0x80, sizeof(((ModuleStateBase*)0)->fogSprites));

    const int v54 = data.mapPosY >> 3;
    const int v59 = data.mapPosX >> 4;

    const int tmp = v54 - 3;
    const int v0 = tmp & 1;
    int v1 = (1 - 2 * (v0 ^ (tmp >> 1)) - (data.mapPosX >> 4)) & 3;

    const int v2 = (data.mapPosX + 16 * (v1 - 3)) >> 1;
    const int v3 = 8 * v0 - 24;

    int v51 = (data.mapPosY + v3 - v2) >> 5;
    int v8 = (data.mapPosY + v3 + v2) >> 5;

    const int len_sar_4 = data.screenWidth >> 4;
    const int v6 = (data.screenWidth >> 4) + 11;

    const int v4 = data.screenHeight >> 3;
    const int v5 = (data.screenHeight >> 3) + 11;

    const int v7 = v0 + 5;

    int v52 = v1;

    // 1. Initialize buffer byte_1037C598
    if (v7 <= v5)
    {
        uint8_t* row = &data.fogBuf[kFogLineByteSize * v7];
        unsigned int count = (v5 - v7 + 2) >> 1;
        int x = v1 + 5;

        do
        {
            int tx = x;
            int ty = v51;
            int mx = v8;
            if (x <= v6)
            {
                int idx = v51 << offsetPow;
                do
                {
                    if (mx >= 4
                        && ty >= 4
                        && mx < data.mapHeight - 4
                        && ty < data.mapWidth - 4
                        && (data.fogMask & fog2[idx + mx]) != 0)
                    {
                        if (row[tx] > 0x40)
                        {
                            if (!(data.fogMask & fog4[idx + mx]) ||
                                !(data.fogMask & fog3[idx + mx]) ||
                                !(data.fogMask & fog0[idx + mx]) ||
                                !(data.fogMask & fog1[idx + mx]))
                            {
                                row[tx] = 0x40;
                            }
                        }
                    }
                    else
                    {
                        row[tx] = 0;
                    }

                    tx += 4;
                    ++mx;
                    --ty;
                    idx -= offset;
                } while (tx <= v6);
            }

            if (v52 < 2)
            {
                x += 2;
                ++v8;
            }
            else
            {
                x -= 2;
                ++v51;
            }
            v52 ^= 2;
            row += kFogDoubleLineByteSize;
        } while (--count);
    }

    // 2. Vertical antialiasing
    int step;
    if (v1 >= 2)
    {
        step = 2;
    }
    else
    {
        v1 += 4;
        step = -2;
    }

    const int xEnd = v6 - 1;
    const int yEnd = v5 - 1;
    if (v0 + 7 < yEnd)
    {
        int x = v1 + 5;

        const int v19 = v0 + 7;
        uint8_t* p = &data.fogBuf[kFogLineByteSize * v19 - 2];
        int cnt = (yEnd - v19 + 1) >> 1;

        do
        {
            for (int xi = x; xi < xEnd;)
            {
                uint8_t a = p[xi - (kFogDoubleLineByteSize - 2)];
                uint8_t b = p[xi + 4];
                xi += 4;
                p[xi - 2] = (p[xi + (kFogDoubleLineByteSize - 2)] + p[xi - 4] + b + a) >> 2;
            }

            x += step;
            step = -step;
            p += kFogDoubleLineByteSize;
        } while (--cnt);
    }

    // 3. Horizontal antialiasing
    const int yMax = yEnd - 2;
    const int xMax = xEnd - 2;
    const int startY = (v54 & 1) + 8;

    if (startY <= yMax)
    {
        uint8_t* p = &data.fogBuf[kFogLineByteSize * startY + 1];
        int cnt = (yMax - startY + 2) >> 1;
        do
        {
            int start_i = ((v59 - 1) & 1) + 8;
            for (int i = start_i; i <= xMax; i += 2)
            {
                p[i - 1] = (p[i] + p[i - 2]) >> 1;
            }

            p += kFogDoubleLineByteSize;
        } while (--cnt);
    }

    // 4. Vertical smoothing
    const int startY2 = ((v54 - 1) & 1) + 8;
    if (startY2 <= yMax)
    {
        uint8_t* p = &data.fogBuf[kFogLineByteSize * (startY2 + 1)];
        int cnt = (yMax - startY2 + 2) >> 1;

        do
        {
            for (int j = 8; j <= xMax; ++j)
            {
                p[j - kFogLineByteSize] = (p[j] + p[j - kFogDoubleLineByteSize]) >> 1;
            }
            p += kFogDoubleLineByteSize;
        } while (--cnt);
    }

    // 5. Update fogSprites. `width` is invariant in the original; skip unchanged
    // 16-cell chunks, per-cell scan only changed ones (same draws, row-major order).
    const int width = len_sar_4 + 9;
    const int rows = v4 + 9;
    if (rows > 0 && width > 0)
    {
        for (int y = 0; y < rows; ++y)
        {
            const uint8_t* src = &data.fogBuf[y * kFogLineByteSize];
            uint8_t* dst = &data.cadPtr->fogSprites[y].unk[0];
            const int screenY = -72 + 8 * y;

            int x = 0;
            for (; x + 16 <= width; x += 16)
            {
                if (std::memcmp(src + x, dst + x, 16) == 0)
                    continue;

                for (int j = x; j < x + 16; ++j)
                {
                    if (src[j] != dst[j])
                    {
                        dst[j] = src[j];
                        const int screenX = -144 + 16 * j;
                        sub_10055E00(data.div16Ptr, nullptr, 24, screenX, screenY, screenX + 31, screenY + 15);
                    }
                }
            }
            for (; x < width; ++x)
            {
                if (src[x] != dst[x])
                {
                    dst[x] = src[x];
                    const int screenX = -144 + 16 * x;
                    sub_10055E00(data.div16Ptr, nullptr, 24, screenX, screenY, screenX + 31, screenY + 15);
                }
            }
        }
    }
}

static int s_strategicMapDrawWidth = 0;

static inline int strategicMapDrawWidth(int screenSurfaceWidth)
{
    return s_strategicMapDrawWidth > 0 ? s_strategicMapDrawWidth : screenSurfaceWidth;
}

// The picture (srcBuf) is built once, on the surface; the mis_mini file's size and the build size.
static int s_strategicPicture[2] = {}, s_strategicBuilt[2] = {};

// The map's layout on the screen it shows on: the picture fitted and centred in width x height.
template<typename Map>  // GameDllHooks::UiStrategicMapElement (private there)
static void layStrategicMap(Map* mapData, int width, int height)
{
    double scale = static_cast<double>(s_strategicPicture[0]) / width;
    int drawWidth = width;
    int drawHeight = static_cast<int>(s_strategicPicture[1] / scale);
    if (drawHeight > height)
    {
        scale = static_cast<double>(s_strategicPicture[1]) / height;
        drawHeight = height;
        drawWidth = static_cast<int>(s_strategicPicture[0] / scale);
    }
    mapData->screenSurfaceWidth = width;
    mapData->screenSurfaceHeight = height;
    mapData->verticalCenterMargin = (height - drawHeight) / 2;
    s_strategicMapDrawWidth = drawWidth;
}

// The view mode: the map (an element as large as the frame) shows its top-left screen-sized
// corner at 1x and above (native), the whole frame reduced below 1x. Lay it out on what shows;
// the click handler (0x100AD200) reads the same fields. True when the layout changed.
template<typename Map>
static bool relayStrategicMap(Map* mapData)
{
    if (s_strategicPicture[0] <= 0 || s_strategicBuilt[0] <= 0)
        return false;
    const bool native = Screen::ViewMode() && Zoom::GetState().native();
    const int width = native ? Screen::presentWidth_ : s_strategicBuilt[0];
    const int height = native ? Screen::presentHeight_ : s_strategicBuilt[1];
    if (mapData->screenSurfaceWidth == width && mapData->screenSurfaceHeight == height)
        return false;
    layStrategicMap(mapData, width, height);
    return true;
}

void GameDllHooks::readStrategicMapFromFile(UiStrategicMapElement* mapData, const ReadStrategicMapData& data)
{
    if (mapData->isMapLoaded)
        return;

    HANDLE miniMapFileHandle[2];
    data.initHandle(miniMapFileHandle);

    int readStatus = 0;

    if (data.createFile(miniMapFileHandle, data.xchngTogameMis, 0) && data.getFileSize(miniMapFileHandle))
    {
        int mapWidth = 0, mapHeight = 0, mapExtraSize = 0;

        data.readFile(miniMapFileHandle, &mapWidth, sizeof(mapWidth));
        data.readFile(miniMapFileHandle, &mapHeight, sizeof(mapHeight));
        data.readFile(miniMapFileHandle, &mapExtraSize, sizeof(mapExtraSize));

        unsigned int mapBufferSize = 3 * mapWidth * mapHeight;  // 3 channels for pixel
        uint8_t* mapBuffer = new uint8_t[mapBufferSize];
        data.readFile(miniMapFileHandle, mapBuffer, mapBufferSize);

        data.closeHandle(miniMapFileHandle);

        const int screenWidth = data.cadPtr->surface.width;
        const int screenHeight = data.cadPtr->surface.height;
        s_strategicPicture[0] = mapWidth;
        s_strategicPicture[1] = mapHeight;
        s_strategicBuilt[0] = screenWidth;
        s_strategicBuilt[1] = screenHeight;
        mapData->screenSurfaceWidth = screenWidth;
        mapData->screenSurfaceHeight = screenHeight;

        double scaleX = static_cast<double>(mapWidth) / screenWidth;

        // Calculate real strategic map height
        int miniMapScreenWidth = screenWidth;
        int miniMapScreenHeight = static_cast<int>(mapHeight / scaleX);
        if (miniMapScreenHeight > screenHeight)
        {
            // If height is too big, calculate it via Y. The picture is then narrower than the
            // screen (ultra-wide displays), so it needs a horizontal margin as well
            scaleX = static_cast<double>(mapHeight) / screenHeight;
            miniMapScreenHeight = screenHeight;
            miniMapScreenWidth = static_cast<int>(mapWidth / scaleX);
        }
        double scaleY = static_cast<double>(mapHeight) / miniMapScreenHeight;

        // Offsets from border
        mapData->verticalCenterMargin = (screenHeight - miniMapScreenHeight) / 2;
        const int horizontalCenterMargin = (screenWidth - miniMapScreenWidth) / 2;

        // The draw hooks derive their projection from it, so it must match the picture
        s_strategicMapDrawWidth = miniMapScreenWidth;

        // Buffer for future usage
        mapData->srcBuf = (uint8_t*)data.fnNew(3 * screenWidth * screenHeight);
        memset(mapData->srcBuf, 0, 3 * screenWidth * screenHeight);

        // Bilinear interpolation
        auto bilinearInterpolate = [&](double mapXScaled, double mapYScaled, uint8_t& rOut, uint8_t& gOut, uint8_t& bOut)
            {
                int mapX = std::min(static_cast<int>(mapXScaled), mapWidth - 2);
                int mapY = std::min(static_cast<int>(mapYScaled), mapHeight - 2);

                double fracX = mapXScaled - mapX;
                double fracY = mapYScaled - mapY;
                double invFracX = 1.0 - fracX;
                double invFracY = 1.0 - fracY;

                int idxTL = 3 * (mapY * mapWidth + mapX);
                int idxTR = idxTL + 3;
                int idxBL = 3 * ((mapY + 1) * mapWidth + mapX);
                int idxBR = idxBL + 3;

                double rTL = mapBuffer[idxTL + 0], gTL = mapBuffer[idxTL + 1], bTL = mapBuffer[idxTL + 2];
                double rTR = mapBuffer[idxTR + 0], gTR = mapBuffer[idxTR + 1], bTR = mapBuffer[idxTR + 2];
                double rBL = mapBuffer[idxBL + 0], gBL = mapBuffer[idxBL + 1], bBL = mapBuffer[idxBL + 2];
                double rBR = mapBuffer[idxBR + 0], gBR = mapBuffer[idxBR + 1], bBR = mapBuffer[idxBR + 2];

                double wTL = invFracX * invFracY;
                double wTR = fracX * invFracY;
                double wBL = invFracX * fracY;
                double wBR = fracX * fracY;

                rOut = static_cast<uint8_t>(rTL * wTL + rTR * wTR + rBL * wBL + rBR * wBR);
                gOut = static_cast<uint8_t>(gTL * wTL + gTR * wTR + gBL * wBL + gBR * wBR);
                bOut = static_cast<uint8_t>(bTL * wTL + bTR * wTR + bBL * wBL + bBR * wBR);
            };

        for (int screenY = 0; screenY < miniMapScreenHeight; ++screenY)
        {
            int targetY = screenY + mapData->verticalCenterMargin;
            for (int screenX = 0; screenX < miniMapScreenWidth; ++screenX)
            {
                double mapXScaled = screenX * scaleX;
                double mapYScaled = screenY * scaleY;

                uint8_t r, g, b;
                bilinearInterpolate(mapXScaled, mapYScaled, r, g, b);

                int screenIndex = screenX + horizontalCenterMargin + targetY * screenWidth;
                mapData->srcBuf[3 * screenIndex + 0] = r;
                mapData->srcBuf[3 * screenIndex + 1] = g;
                mapData->srcBuf[3 * screenIndex + 2] = b;
            }
        }

        delete[] mapBuffer;

        mapData->isMapLoaded = 1;
    }

    readStatus = -1;
    data.deinitHandle(miniMapFileHandle);
}

void GameDllHooks::drawFogOnStrategicMap(UiStrategicMapElement* mapData, const FogOnStrategicMap& data)
{
    const uint8_t* fog0 = data.fogBase;
    const uint8_t* fog1 = fog0 + 0x1FF;
    const uint8_t* fog2 = fog0 + 0x200;
    const uint8_t* fog3 = fog0 + 0x201;
    const uint8_t* fog4 = fog0 + 0x400;

    const bool relaid = relayStrategicMap(mapData);
    data.fnResetUiImage(mapData);

    int clip[4];
    data.fnWriteClipRect(clip, mapData->clipLeft, mapData->clipTop, mapData->clipRight, mapData->clipBottom);
    if (relaid && mapData->dstBuf)
    {
        // A new layout: paint the whole map again, the frame around the diamond black.
        clip[0] = clip[1] = 0;
        clip[2] = std::min(mapData->rightX - mapData->leftX, mapData->screenSurfaceWidth - 1);
        clip[3] = std::min(mapData->bottomY - mapData->topY, mapData->screenSurfaceHeight - 1);
        for (int y = 0; y <= mapData->bottomY - mapData->topY; ++y)
            std::fill_n(mapData->dstBuf + static_cast<size_t>(y) * mapData->stride, mapData->rightX - mapData->leftX + 1, uint16_t{ 0 });
    }

    // clipRight/clipBottom are inclusive and the +16/+8 rounds up to the fog cell grid, so both
    // must be clamped: srcBuf and dstBuf only hold screenSurfaceWidth * screenSurfaceHeight pixels
    clip[0] = std::max(clip[0], 0);
    clip[1] = std::max(clip[1], 0);
    clip[2] = std::min(clip[2] + 16, mapData->screenSurfaceWidth);
    clip[3] = std::min(clip[3] + 8, mapData->screenSurfaceHeight);

    // Calculate fog
    const double scale = 64.0 * data.mapHeight / strategicMapDrawWidth(mapData->screenSurfaceWidth);
    const double scale2 = scale / 32.0;

    const auto getFogCount = [&](int index) -> int {
        int cnt = 0;
        if (fog4[index] & data.fogMask) ++cnt;
        if (fog0[index] & data.fogMask) ++cnt;
        if (fog3[index] & data.fogMask) ++cnt;
        if (fog1[index] & data.fogMask) ++cnt;
        return cnt;
        };

    const int halfScreenW = mapData->screenSurfaceWidth / 2;
    const int screenH = mapData->screenSurfaceHeight;

    for (int y = clip[1]; y < clip[3]; ++y)
    {
        for (int x = clip[0]; x < clip[2]; ++x)
        {
            const int dx = (x - halfScreenW) >> 1;
            const int mapY1 = static_cast<int>((y + dx - mapData->verticalCenterMargin) * scale2);
            const int mapY2 = static_cast<int>((y - dx - mapData->verticalCenterMargin) * scale2);

            if (mapY1 < 1 || mapY2 < 1 || mapY1 >= data.mapHeight - 1 || mapY2 >= data.mapWidth - 1)
                continue;

            // srcBuf holds the picture as built (bottom-up rows); the layout may be smaller (view mode).
            const int sx = static_cast<int>(static_cast<int64_t>(x) * s_strategicBuilt[0] / mapData->screenSurfaceWidth);
            const int sy = static_cast<int>(static_cast<int64_t>(y) * s_strategicBuilt[1] / screenH);
            uint8_t* src = &mapData->srcBuf[3 * (sx + static_cast<size_t>(s_strategicBuilt[0]) * (s_strategicBuilt[1] - sy - 1))];

            int r = src[2];
            int gCol = src[1];
            int b = src[0];

            const int fogIndex = mapY1 + (mapY2 << 9);

            if ((fog2[fogIndex] & data.fogMask) == 0)
            {
                double brightness = (getFogCount(fogIndex) > 1) ? 0.8 : 0.5;
                r = static_cast<int>(r * brightness);
                gCol = static_cast<int>(gCol * brightness);
                b = static_cast<int>(b * brightness);
            }

            const uint16_t gb =
                (data.cadPtr->actualGreenMask & (gCol << 8 >> data.cadPtr->greenOffset)) |
                (data.cadPtr->actualBlueMask & (b << 8 >> data.cadPtr->blueOffset));

            mapData->dstBuf[x + y * mapData->stride] =
                (data.cadPtr->actualRedMask & (r << 8 >> data.cadPtr->redOffset)) | gb;
        }
    }

    // Draw screen rectangle
    const int nativeRectWidth = static_cast<int>(mapData->screenSurfaceWidth / scale);
    const int nativeRectHeight = static_cast<int>(mapData->screenSurfaceHeight / scale);
    const int nativeLeft = static_cast<int>(mapData->screenSurfaceWidth / 2 + data.mapPosX / scale);
    const int nativeBottom = static_cast<int>(mapData->verticalCenterMargin + data.mapPosY / scale);
    Zoom::State& zoom = Zoom::GetState();
    const int rectWidth = zoom.viewportExtent(nativeRectWidth);
    const int rectHeight = zoom.viewportExtent(nativeRectHeight);

    int left = nativeLeft + zoom.viewportOffsetX(nativeRectWidth);
    int right = left + rectWidth - 1;
    int bottom = nativeBottom + zoom.viewportOffsetY(nativeRectHeight);
    int top = bottom + rectHeight - 1;

    const int w = right - left + 1;
    const int h = top - bottom + 1;

    // Below 1x the frame is reduced onto the screen, which skips pixel lines: draw 2 px there so
    // 1 px always shows. The repaint (0x100AD2C0) covers the whole rectangle, the inner line too.
    const int thickness = Screen::ViewMode() && !zoom.native() ? 2 : 1;
    for (int i = 0; i < thickness && w > 2 * i && h > 2 * i; ++i)
    {
        data.drawHorLine(mapData, left + i, bottom + i, w - 2 * i, data.fogBorderColor);
        data.drawHorLine(mapData, left + i, bottom + h - 1 - i, w - 2 * i, data.fogBorderColor);
        data.drawVertLine(mapData, left + i, bottom + i, h - 2 * i, data.fogBorderColor);
        data.drawVertLine(mapData, left + w - 1 - i, bottom + i, h - 2 * i, data.fogBorderColor);
    }

    // This value (1.2f) was found empirically
    data.drawPlaneCrosses(
        mapData->screenSurfaceWidth / 2,
        static_cast<int>(mapData->verticalCenterMargin * 1.2f),
        static_cast<int>(scale)
    );

    const uintptr_t overlayVtable = *data.strategicMapOverlay;
    const uintptr_t drawOverlay = *reinterpret_cast<uintptr_t*>(overlayVtable + 56);
    const uint64_t scaleBits = *reinterpret_cast<const uint64_t*>(&scale2);

    reinterpret_cast<void(__thiscall*)(uintptr_t*, int, int, uint32_t, uint32_t)>(drawOverlay)(
        data.strategicMapOverlay,
        mapData->screenSurfaceWidth / 2,
        mapData->verticalCenterMargin,
        static_cast<uint32_t>(scaleBits),
        static_cast<uint32_t>(scaleBits >> 32)
    );

    // Draw units points
    // It also shows building occupied by enemy as red dot even if we don't know that the building is occupied by them
    for (UnitData* obj = data.units; obj; obj = obj->next)
    {
        const int vx = static_cast<int>(((obj->subX >> 8) + 32.0 * obj->tileX) / scale);
        const int vy = static_cast<int>(((obj->subY >> 8) + 32.0 * obj->tileY) / scale);

        auto fn = reinterpret_cast<void(__thiscall*)(UnitData*, int, int)>(obj->vtable[data.unitVtableOffset]);

        fn(
            obj,
            vx + mapData->screenSurfaceWidth / 2 - vy,
            mapData->verticalCenterMargin + ((vx + vy) >> 1)
        );
    }
}

void GameDllHooks::drawScreenRectOnStrategicMap(UiStrategicMapElement* mapData, int offsetX, int offsetY, const ScreenRectDrawData& data)
{
    data.fn1(mapData, offsetX, offsetY);

    const int width = mapData->screenSurfaceWidth;
    const double scale = 64.0 * data.mapHeight / strategicMapDrawWidth(width);
    const int nativeRectWidth = static_cast<int>(width / scale);
    const int nativeRectHeight = static_cast<int>(mapData->screenSurfaceHeight / scale);
    Zoom::State& zoom = Zoom::GetState();

    auto drawRect = [&](int centerX, int centerY)
        {
            const int rectWidth = zoom.viewportExtent(nativeRectWidth);
            const int rectHeight = zoom.viewportExtent(nativeRectHeight);

            int left = static_cast<int>(width / 2 + centerX / scale) +
                zoom.viewportOffsetX(nativeRectWidth);
            int right = left + rectWidth - 1;
            int top = static_cast<int>(mapData->verticalCenterMargin + centerY / scale) +
                zoom.viewportOffsetY(nativeRectHeight);
            int bottom = top + rectHeight - 1;

            data.fn2(mapData, left, top, right, bottom);
        };

    drawRect(data.mapPosX, data.mapPosY);
    drawRect(data.mapPosX + offsetX, data.mapPosY + offsetY);
}

void GameDllHooks::drawPlaneCrossOnStrategicMap(PlaneData* mapData, const PlaneMapDrawData& data)
{
    const float x = mapData->worldX;
    const float y = mapData->worldY;
    const float h = mapData->height;

    // These float values were found empirically
    float isoX = (x - y) / data.scale / 1.07f;
    float isoY = ((x + y) * 0.5f - h) / data.scale / 1.1f;

    int mapX = data.halfScreenWidth + static_cast<int>(isoX);
    int mapY = data.vertCenterMargin + static_cast<int>(isoY);

    data.drawHorLine(data.mapData, mapX - 2, mapY, 5, data.colors[mapData->teamId]);
    data.drawVertLine(data.mapData, mapX, mapY - 2, 5, data.colors[mapData->teamId]);
}

bool GameDllHooks::uiScaled(const UiElementBase* self)
{
    return UIScale::Active() && self->type != UIFilter::getCustomType() &&
        (!self->uiEventArea || isScalableUiTag(self->uiEventArea->tag));
}

// The game gives a position from the logical left-top; the mouse is on the real screen.
// A point outside the scaled element maps outside the logical one: the callers' bounds
// checks see it, and a forced handler (a capture) still gets it, as in the original.
void GameDllHooks::mapUiPoint(const UiElementBase* self, int& x, int& y)
{
    if (!uiScaled(self))
        return;
    x = UIScale::UnmapX(x + self->leftX, UIScale::Width()) - self->leftX;
    y = UIScale::UnmapY(y + self->topY, UIScale::Height()) - self->topY;
}

UIScale::Rect GameDllHooks::scaledUiRect(const UiElementBase* self)
{
    if (uiScaled(self))
        return UIScale::MapRect(self->leftX, self->topY, self->rightX, self->bottomY, UIScale::Width(), UIScale::Height());
    return { self->leftX, self->topY, self->rightX - self->leftX + 1, self->bottomY - self->topY + 1 };
}

UIScale::Rect GameDllHooks::areaScreenRect(const UiEventArea* area)
{
    // View mode: the game's view (FILD) is presented over the whole frame.
    if (area->tag == 'FILD' && Zoom::GetState().viewMode() && !Zoom::GetState().native())
        return { area->x, area->y, Screen::width_ - area->x, Screen::height_ - area->y };
    if (UIScale::Active() && isScalableUiTag(area->tag) && area->width > 0 && area->height > 0)
        return UIScale::MapRect(
            area->x, area->y, area->x + area->width - 1, area->y + area->height - 1, UIScale::Width(), UIScale::Height());
    return { area->x, area->y, area->width, area->height };
}

// The event position inside the area, in the area's own pixels.
int GameDllHooks::areaLocalX(const UiEventArea* area, int x)
{
    return (UIScale::Active() && isScalableUiTag(area->tag) ? UIScale::UnmapX(x, UIScale::Width()) : x) - area->x;
}

int GameDllHooks::areaLocalY(const UiEventArea* area, int y)
{
    return (UIScale::Active() && isScalableUiTag(area->tag) ? UIScale::UnmapY(y, UIScale::Height()) : y) - area->y;
}

// The element's whole buffer on the surface, nearest pixel. Elements are opaque.
bool GameDllHooks::blitScaledUiElement(const UiElementBase* ui, const DrawDecorUiElementData* data, bool* wroteCursor)
{
    if (wroteCursor)
        *wroteCursor = false;
    const int width = ui->rightX - ui->leftX + 1;
    const int height = ui->bottomY - ui->topY + 1;
    if (!ui->sprites || width <= 0 || height <= 0 || ui->stride < width)
        return false;

    const UIScale::Rect r = scaledUiRect(ui);
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
    const int x1 = std::min(UIScale::Width(), r.x + r.width), y1 = std::min(UIScale::Height(), r.y + r.height);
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
    buildTaps(columns, x0, x1 - x0, UIScale::Width(), UIScale::GetState().logicalWidth, ui->leftX, width);
    buildTaps(rows, y0, y1 - y0, UIScale::Height(), UIScale::GetState().logicalHeight, ui->topY, height);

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
    const CursorRect cursor = data
        ? cursorRectOf(data->cursorSavedX, data->cursorSavedY, data->cursorSavedWidth, data->cursorSavedHeight)
        : CursorRect{};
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
        if (wroteCursor)
            *wroteCursor = true;
    }

    last.x = x0;
    last.y = y0;
    last.width = w;
    last.height = h;
    last.pixels = scaled;
    return true;
}

// After the world is presented. Not marked for the present loop: mask 16 copies the world over the tile.
void GameDllHooks::drawScaledUiElements(const DrawDecorUiElementData& data, UiElementBase* cover)
{
    // Only the elements over the cover, if any (it is not scaled itself).
    UiElementBase* lowest = cover ? cover : data.uiElement;
    while (!cover && lowest && lowest->prev)
        lowest = lowest->prev;

    ++g_uiFrame;
    g_cursorDisturbed = false;
    for (UiElementBase* ui = lowest; ui; ui = ui->next)
    {
        bool wroteCursor = false;
        if (GetUIFilter().shouldIgnore(ui->type) || !uiScaled(ui) || !blitScaledUiElement(ui, &data, &wroteCursor))
            continue;

        // What the game restores under its cursor is older than this write. Only an element's
        // pixels are fresh: the surface elsewhere still has the cursor of the last frame.
        if (wroteCursor)
        {
            const UIScale::Rect r = scaledUiRect(ui);
            Zoom::GetState().refreshCursorSaveRect(
                static_cast<const Pixel*>(g_moduleState->surface.renderer),
                static_cast<int>(g_moduleState->pitch / sizeof(Pixel)), Zoom::Rect{ r.x, r.y, r.width, r.height },
                data.surfaceWidth, data.surfaceHeight,
                data.cursorSavedX, data.cursorSavedY, data.cursorSavedWidth, data.cursorSavedHeight,
                data.cursorSavedPixels);
        }
    }

    // Elements that are gone.
    for (auto it = g_lastBlits.begin(); it != g_lastBlits.end();)
        it = it->second.frame == g_uiFrame ? std::next(it) : g_lastBlits.erase(it);

    // The decorations (in-game menu frame details, chat) go over the elements.
    drawScaledDecor(data);

    // The game redraws its cursor only when told to: tell it when this frame wrote over it.
    if (g_cursorDisturbed && data.cursorRedrawFlag)
        *data.cursorRedrawFlag = 1;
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
bool GameDllHooks::composeScaledDecor(const DrawDecorUiElementData& data, UiElementBase* cover, Zoom::Rect& gone)
{
    gone = {};
    constexpr Pixel kKey = 0xF81F;
    const int lw = UIScale::GetState().logicalWidth, lh = UIScale::GetState().logicalHeight;
    const int width = Screen::width_, height = Screen::height_;  // the buffers (the surface)
    const int tw = UIScale::Width(), th = UIScale::Height();      // where the logical screen maps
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

    UiElementBase target{};
    target.sprites = scratch.data();
    target.stride = lw;
    target.rightX = target.clipRight = lw - 1;
    target.bottomY = target.clipBottom = lh - 1;

    // A fading pixel blends with what is under it: here the key, which turns it pink. It is
    // drawn whole instead, with its level, and blended with the world in drawScaledDecor.
    using Fn = void(__thiscall*)(UIRenderElement*, UiElementBase*);
    g_vanishCapture = { scratch.data(), levels.data(), levels.size(), kKey };
    for (UIRenderElement* uiObj = data.uiRenderElem; uiObj; uiObj = uiObj->prev)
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
        const int x0 = std::max(0, UIScale::MapX(minX, tw) - 2), x1 = std::min(tw, UIScale::MapX(maxX + 1, tw) + 2);
        const int y0 = std::max(0, UIScale::MapY(minY, th) - 2), y1 = std::min(th, UIScale::MapY(maxY + 1, th) + 2);
        static std::vector<Tap> columns, rows;
        buildTaps(columns, x0, x1 - x0, tw, lw, 0, lw);
        buildTaps(rows, y0, y1 - y0, th, lh, 0, lh);
        try
        {
            if (g_decorNow.size() != screenPixels)
            {
                g_decorNow.assign(screenPixels, kKey);
                g_decorNowContent = {};
            }
            else
                fillRect(g_decorNow, g_decorNowContent, kKey, width);
            if (g_decorFade.size() != screenPixels)
            {
                g_decorFade.assign(screenPixels, 0);
                g_decorFadeContent = {};
            }
            else
                fillRect(g_decorFade, g_decorFadeContent, U8{ 0 }, width);
            g_decorNowContent = g_decorFadeContent = { x0, y0, x1 - x0, y1 - y0 };
        }
        catch (...)
        {
            g_decorLastValid = false;
            return false;
        }
        // View mode below 1x: only the first screen pixel of each logical pixel reaches the screen
        // (the renderer's reduction); the others stay the key, which is never presented.
        const bool lattice = Screen::ViewMode() && !Zoom::GetState().native();
        static std::vector<U8> latticeColumns;
        if (lattice)
        {
            latticeColumns.resize(x1 - x0);
            for (int x = x0; x < x1; ++x)
                latticeColumns[x - x0] = UIScale::MapX(columns[x - x0].i0, tw) == x;
        }
        for (int y = y0; y < y1; ++y)
        {
            const Tap& ty = rows[y - y0];
            if (lattice && UIScale::MapY(ty.i0, th) != y)
                continue;
            const Pixel* const row0 = scratch.data() + static_cast<size_t>(ty.i0) * lw;
            const Pixel* const row1 = scratch.data() + static_cast<size_t>(ty.i1) * lw;
            const U8* const fade0 = levels.data() + static_cast<size_t>(ty.i0) * lw;
            const U8* const fade1 = levels.data() + static_cast<size_t>(ty.i1) * lw;
            for (int x = x0; x < x1; ++x)
            {
                if (lattice && !latticeColumns[x - x0])
                    continue;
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
            const Zoom::Rect both = UnionRect(g_coverDecorBox, g_decorBox);
            for (int y = both.y; y < both.y + both.height && !changed; ++y)
            {
                const size_t at = static_cast<size_t>(y) * width + both.x;
                changed = !std::equal(g_decorNow.begin() + at, g_decorNow.begin() + at + both.width, g_coverDecor.begin() + at);
            }
        }
        if (changed)
        {
            g_coverDecor.swap(g_decorNow);
            std::swap(g_coverDecorContent, g_decorNowContent);
            g_coverDecorBox = g_decorBox;
            cover->vtable->fn2(cover);
        }
        g_decorBox = {};  // not drawn over the frame
        return false;
    }

    // The elements drawScaledUiElements blits.
    static std::vector<UIScale::Rect> elements;
    elements.clear();
    for (UiElementBase* ui = data.uiElement; ui; ui = ui->prev)
        if (!GetUIFilter().shouldIgnore(ui->type) && uiScaled(ui))
            elements.push_back(scaledUiRect(ui));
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
        const Zoom::Rect& box = g_decorBox;
        for (int ty = box.y & ~7; ty < box.y + box.height; ty += 8)
            for (int tx = box.x & ~15; tx < box.x + box.width; tx += 16)
            {
                bool overWorld = false;
                for (int y = std::max(ty, box.y); y < std::min(ty + 8, box.y + box.height) && !overWorld; ++y)
                    for (int x = std::max(tx, box.x); x < std::min(tx + 16, box.x + box.width) && !overWorld; ++x)
                        overWorld = g_decorFade[static_cast<size_t>(y) * width + x] != 0 && !underElement(x, y);
                if (overWorld)
                    sub_10055E00(data.closedAreaGameDataArray, nullptr, 16, tx, ty, tx + 15, ty + 7);
            }
    }

    // Both buffers hold the key outside their boxes: compare their union.
    if (!g_decorLastValid || g_decorLastBox.width <= 0)
        return false;
    bool changed = g_decorBox.width <= 0;
    const Zoom::Rect both = UnionRect(g_decorLastBox, g_decorBox);
    for (int y = both.y; y < both.y + both.height && !changed; ++y)
    {
        const size_t at = static_cast<size_t>(y) * width + both.x;
        changed = !std::equal(g_decorNow.begin() + at, g_decorNow.begin() + at + both.width, g_decorLast.begin() + at);
    }
    if (!changed)
        return false;

    // Last frame's pixels, tile by tile (16 x 8): a pixel is gone when this frame draws none there.
    const bool noneNow = g_decorBox.width <= 0;  // g_decorNow is not this frame's then
    const Zoom::Rect& last = g_decorLastBox;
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
                sub_10055E00(data.closedAreaGameDataArray, nullptr, 16, tx, ty, tx + 15, ty + 7);
            if (goneHere)
                gone = UnionRect(gone, { tx, ty, 16, 8 });
        }
    return gone.width > 0;
}

// After the world and the scaled elements: what composeScaledDecor made, on the surface.
void GameDllHooks::drawScaledDecor(const DrawDecorUiElementData& data)
{
    constexpr Pixel kKey = 0xF81F;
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
    const CursorRect cursor = cursorRectOf(
        data.cursorSavedX, data.cursorSavedY, data.cursorSavedWidth, data.cursorSavedHeight);
    for (int y = y0; y < y1; ++y)
    {
        Pixel* const out = reinterpret_cast<Pixel*>(surface + static_cast<size_t>(y) * pitch);
        if (Zoom::GetState().trackingWorldWrites())
            Zoom::GetState().captureWorldWrite(out + x0, (x1 - x0) * sizeof(Pixel));
        for (int x = x0; x < x1; ++x)
        {
            const size_t at = static_cast<size_t>(y) * width + x;
            Pixel mixed = g_decorNow[at];
            if (mixed == kKey)
                continue;
            const bool fading = g_decorFade.size() == g_decorNow.size() && g_decorFade[at] != 0;
            if (fading)
                mixed = Zoom::Blend565(mixed, out[x], g_decorFade[at] >> 1);  // as the vanishing blitter: level / 32 of the world
            if (cursor.hits(x, y))
            {
                // What the game puts back when it erases its cursor must be the decoration,
                // not the world it saved under it (the screen shows that as a hole as soon
                // as the cursor is redrawn in place, and as a trail when it moves).
                Pixel* const saved = Zoom::GetState().cursorSavePixel(width, Screen::height_,
                    data.cursorSavedX, data.cursorSavedY, data.cursorSavedWidth, data.cursorSavedHeight,
                    data.cursorSavedPixels, x, y);
                if (!fading && !g_cursorDisturbed && !g_worldUnderCursor && !g_uiRepaint.hits(x, y) &&
                    g_decorLastValid && g_decorLast[at] == mixed)
                {
                    // Unchanged: the cursor stays on screen, the game redraws it over its
                    // corrected save-under.
                    if (saved && *saved != mixed)
                    {
                        *saved = mixed;
                        g_cursorDisturbed = true;
                    }
                    continue;
                }
                if (saved)
                    *saved = mixed;
                g_cursorDisturbed = true;
            }
            out[x] = mixed;
        }
    }

    g_decorLast.swap(g_decorNow);
    std::swap(g_decorLastContent, g_decorNowContent);
    g_decorLastBox = g_decorBox;
    g_decorLastValid = true;
}

// The game marks the area of an element it adds or removes in its own (logical)
// pixels, which is not where the scaled element was. Redraw the whole screen when
// the list of scaled elements changes. Under the strategic map, the world must not
// come back (this runs after the closed areas, the map re-blits only its marked UI
// tiles, and the world stayed until the map was closed): the map repaints itself
// whole instead, as the game asks every element to on a full UI repaint (+0x04).
bool GameDllHooks::invalidateOnUiListChange(const DrawDecorUiElementData& data, UiElementBase* cover)
{
    static uint64_t last = 0;

    uint64_t hash = 0;
    if (UIScale::Active())
    {
        hash = 1469598103934665603ull;
        const auto mix = [&hash](uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
        for (const UiElementBase* ui = data.uiElement; ui; ui = ui->prev)
        {
            if (GetUIFilter().shouldIgnore(ui->type) || !uiScaled(ui))
                continue;
            mix(reinterpret_cast<uintptr_t>(ui));
            mix(static_cast<uint32_t>(ui->leftX));
            mix(static_cast<uint32_t>(ui->topY));
            mix(static_cast<uint32_t>(ui->rightX));
            mix(static_cast<uint32_t>(ui->bottomY));
        }
    }

    if (hash == last && !g_viewportRepaint)
        return false;
    last = hash;
    g_viewportRepaint = false;
    if (cover)
        cover->vtable->fn2(cover);
    else
        sub_10055E00(data.closedAreaGameDataArray, nullptr, 30, 0, 0, Screen::width_ - 1, Screen::height_ - 1);
    return true;
}

void GameDllHooks::addUiElement(UiElementBase* elem, const AddUiElementData& data)
{
    UiElementBase** pointed = data.pointed;
    UiElementBase** head = pointed + 1;
    UiElementBase** tail = pointed + 2;
    int* dword_1103B6D4 = data.updatedUiFlag;

    // Even with all the added UI filter checks, the crew/passenger UI is still processed elsewhere, which still affects the correct display.
    // There is a bug that the ground isn't copied in place of this disabled UI when selecting a unit. So I simply move it off-screen
    if (GetUIFilter().shouldIgnore(data.type) && GetUIFilter().isCrewUi(data.type))
    {
        elem->leftX += data.screenWidth;
        elem->rightX += data.screenWidth;
        elem->topY += data.screenHeight;
        elem->bottomY += data.screenHeight;
    }

    elem->type = data.type;

    UiElementBase* it;
    for (it = *tail; it; it = it->prev)
    {
        if (it->type <= data.type)
            break;
    }

    elem->prev = it;
    if (it)
    {
        elem->next = it->next;
        it->next = elem;
    }
    else
    {
        elem->next = *head;
        *head = elem;
    }

    if (elem->next)
        elem->next->prev = elem;
    else
        *tail = elem;

    if (elem->var_2C && *pointed)
    {
        (*pointed)->vtable->onLoseFocus(*pointed);
        *pointed = nullptr;
    }

    elem->vtable->onAdd(elem);

    *dword_1103B6D4 = 1;
}

void GameDllHooks::drawUiElement(UiElementBase* self, const DrawUiElementData& data)
{
    if (GetUIFilter().shouldIgnore(self->type))
        return;

    int* const dword_103B708 = data.dword_103B708;
    auto const sub_79900 = data.fn_79900;
    auto const sub_79950 = data.fn_79950;
    auto const sub_98410 = data.fn_98410;

    GameData v6{};

    // Scaled elements are drawn whole on each frame, by drawScaledUiElements. Still take the
    // tiles wholly under them, as the original draw takes its own: the list runs top first, and
    // an unscaled element below (the strategic map) blits any tile left marked, a pending
    // compose (2) included, over the scaled pixels. The partial tiles stay with the map, which
    // puts the scaled pixels into its buffer before it blits them (putOverCover).
    if (uiScaled(self))
    {
        const UIScale::Rect r = scaledUiRect(self);
        v6.mask = 0xFF;
        v6.maskValue = 0xFC;
        v6.x = (r.x + 15) >> 4;
        v6.y = (r.y + 7) >> 3;
        v6.maxX = (r.x + r.width) >> 4;
        v6.maxY = (r.y + r.height) >> 3;
        if (v6.maxX > v6.x && v6.maxY > v6.y && sub_79900(dword_103B708, &v6))
            while (sub_79950(dword_103B708, &v6)) {}
        return;
    }

    v6.mask = 0xFF;
    v6.maskValue = 0xFE;

    int tileX = self->leftX >> 4;
    int tileY = self->topY >> 3;
    int length = self->rightX - self->leftX;
    int height = self->bottomY - self->topY;

    v6.maxX = tileX + ((length + 1) >> 4);
    v6.maxY = tileY + ((height + 1) >> 3);
    v6.x = tileX;
    v6.y = tileY;

    const bool cover = UIScale::Active() && self->sprites && isScreenCover(self, UIScale::Width(), UIScale::Height());
    if (sub_79900(dword_103B708, &v6))
    {
        do
        {
            if (cover)
                putOverCover(self, v6.alignX, v6.alignY, v6.allowX, v6.allowY);
            sub_98410(v6.alignX - self->leftX, v6.alignY - self->topY, v6.allowX - v6.alignX + 1, v6.allowY - v6.alignY + 1, self->leftX, self->topY, &self->sprites);
        } while (sub_79950(dword_103B708, &v6));
    }

}

void GameDllHooks::calculateClosedArea(UiElementBase* self, const CalculateClosedAreaData& data)
{
    if (GetUIFilter().shouldIgnore(self->type))
        return;

    if (uiScaled(self))
    {
        // A scaled element closes nothing. Closing clears the world's marks (restore from the
        // back surface, present, passes) over the tiles, and aircraft are drawn into the main
        // surface every frame, whatever the marks: under a closed tile they were never erased,
        // and the copies came out from under the panel as a trail (the camera scroll moves the
        // main surface). The world is presented under the element (it is blitted whole on
        // each frame, in the off-screen frame), like the unscaled UI did before it closed.
        return;
    }

    data.fn_794B0(data.dword_103CF10, 30, self->leftX, self->topY, self->rightX, self->bottomY);
}

int  __declspec(noinline) __fastcall GameDllHooks::calculateCursorType(UiElementBase* self, void* /*dummy*/, int x, int y, int* a4)
{
    if (GetUIFilter().shouldIgnore(self->type))
        return 0;

    mapUiPoint(self, x, y);

    if (self->forced)
    {
        a4[0] = 0;
        a4[1] = 0;
        a4[2] = 0;

        self->forced->vtable->calculateCursorType(self->forced, x, y, a4);
        return 1;
    }

    if (x < 0 || x >= self->rightX - self->leftX + 1 ||
        y < 0 || y >= self->bottomY - self->topY + 1)
    {
        return 0;
    }

    a4[0] = 0;
    a4[1] = 0;
    a4[2] = 0;

    uint8_t* buffer = self->zoneBuffer;
    ZoneHandler* z = self->zoneList;
    uint8_t zoneId = buffer[y * self->stride + x];

    if (z)
    {
        while (z->zoneId != zoneId)
        {
            z = z->next;
            if (!z)
                return 1;
        }

        z->vtable->calculateCursorType(z, x, y, a4);
    }

    return 1;
}

// The hint of the element under the cursor (slot after the cursor type; it fills the
// text of the bottom bar), as the original, with the position mapped. `out` is
// type byte + 4 bytes of payload: 2 + text pointer, or 3 + callback, tag and index.
int __declspec(noinline) __fastcall GameDllHooks::getUiHint(UiElementBase* self, void* /*dummy*/, int x, int y, char* out)
{
    if (GetUIFilter().shouldIgnore(self->type))
        return 0;
    mapUiPoint(self, x, y);

    using ZoneHint = int(__thiscall*)(ZoneHandler*, int, int, char*);
    const auto hint = [](ZoneHandler* zone, int zx, int zy, char* buffer)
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
        for (ZoneHandler* zone = self->zoneList; zone; zone = zone->next)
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

    auto* const g = globals_;
    if (index > 0)
    {
        out[0] = 2;
        const int text = g->getValue<int*>(0xDD54F0)[index];
        std::memcpy(out + 1, &text, sizeof(text));
        return 1;
    }

    out[0] = 3;
    const int callback = static_cast<int>(reinterpret_cast<uintptr_t>(g->getFn<void(void)>(0xB2920)));
    const int tag = self->uiEventArea->tag;
    const int zero = 0;
    std::memcpy(out + 1, &callback, sizeof(callback));
    std::memcpy(out + 9, &index, sizeof(index));
    std::memcpy(out + 13, &tag, sizeof(tag));
    std::memcpy(out + 17, &zero, sizeof(zero));
    return 1;
}

void GameDllHooks::dispatchMouseButtonEvent(const DispatchMouseButtonEventData& data)
{
    const int mouseX = data.mouseX;
    const int mouseY = data.mouseY;

    UiEventArea* const uiEventAreas = data.uiEventAreas;
    auto const writeEventToRingBuffer = data.writeEventToRingBuffer;

    for (UiEventArea* area = uiEventAreas; area; area = area->next)
    {
        if (area->flags & UI_DISABLED)
            continue;

        if (GetUIFilter().shouldIgnoreByTag(area->tag))
            continue;

        if (!areaOwnsPoint(uiEventAreas, area, mouseX, mouseY, data.eventTag))
            continue;

        if (area->flags & data.eventTag)
        {
            const bool battlefield = area->tag == 'FILD';
            const int eventX = battlefield ? Zoom::GetState().mapX(mouseX) : mouseX;
            const int eventY = battlefield ? Zoom::GetState().mapY(mouseY) : mouseY;
            writeEventToRingBuffer(
                area->tag,
                data.eventTag,
                areaLocalX(area, eventX),
                areaLocalY(area, eventY));

            // Stop propagation
            if (area->flags & UI_STOP_PROPAGATION)
                return;
        }
    }
}

void GameDllHooks::dispatchMouseMoveEvent(const DispatchMouseMoveEventData& data)
{
    UiEventArea* const uiEventAreas = data.uiEventAreas;
    auto const writeEventToRingBuffer = data.writeEventToRingBuffer;

    // MouseLeave
    for (UiEventArea* area = data.uiEventAreas; area; area = area->next)
    {
        if (area->flags & UI_DISABLED)
            continue;

        if (GetUIFilter().shouldIgnoreByTag(area->tag))
            continue;

        const bool wasInside = areaOwnsPoint(
            uiEventAreas, area, data.prevMouseX, data.prevMouseY,
            UI_MOUSE_MOVE | UI_MOUSE_ENTER | UI_MOUSE_LEAVE);
        const bool isInside = areaOwnsPoint(
            uiEventAreas, area, data.mouseX, data.mouseY,
            UI_MOUSE_MOVE | UI_MOUSE_ENTER | UI_MOUSE_LEAVE);

        if (wasInside && !isInside && (area->flags & UI_MOUSE_LEAVE))
        {
            const bool battlefield = area->tag == 'FILD';
            const int eventX = battlefield ? Zoom::GetState().mapX(data.mouseX) : data.mouseX;
            const int eventY = battlefield ? Zoom::GetState().mapY(data.mouseY) : data.mouseY;
            writeEventToRingBuffer(
                area->tag,
                UI_MOUSE_LEAVE,
                areaLocalX(area, eventX),
                areaLocalY(area, eventY));
        }
    }


    // MouseEnter + MouseMove
    bool propagateMove = true;

    for (UiEventArea* area = uiEventAreas; area; area = area->next)
    {
        if (area->flags & UI_DISABLED)
            continue;

        if (GetUIFilter().shouldIgnoreByTag(area->tag))
            continue;

        if (!areaOwnsPoint(
                uiEventAreas, area, data.mouseX, data.mouseY,
                UI_MOUSE_MOVE | UI_MOUSE_ENTER | UI_MOUSE_LEAVE))
            continue;

        const bool wasInside = areaOwnsPoint(
            uiEventAreas, area, data.prevMouseX, data.prevMouseY,
            UI_MOUSE_MOVE | UI_MOUSE_ENTER | UI_MOUSE_LEAVE);

        // MouseEnter
        if (!wasInside && (area->flags & UI_MOUSE_ENTER))
        {
            const bool battlefield = area->tag == 'FILD';
            const int eventX = battlefield ? Zoom::GetState().mapX(data.mouseX) : data.mouseX;
            const int eventY = battlefield ? Zoom::GetState().mapY(data.mouseY) : data.mouseY;
            writeEventToRingBuffer(
                area->tag,
                UI_MOUSE_ENTER,
                areaLocalX(area, eventX),
                areaLocalY(area, eventY));
        }

        // MouseMove / Hover
        if (propagateMove)
        {
            if (area->flags & UI_MOUSE_MOVE)
            {
                const bool battlefield = area->tag == 'FILD';
                const int eventX = battlefield ? Zoom::GetState().mapX(data.mouseX) : data.mouseX;
                const int eventY = battlefield ? Zoom::GetState().mapY(data.mouseY) : data.mouseY;
                writeEventToRingBuffer(
                    area->tag,
                    UI_MOUSE_MOVE,
                    areaLocalX(area, eventX),
                    areaLocalY(area, eventY));
            }

            if (area->flags & UI_STOP_PROPAGATION)
            {
                propagateMove = false;
            }
        }
    }
}

bool GameDllHooks::areaOwnsPoint(UiEventArea* areas, UiEventArea* area, int x, int y, int eventTag)
{
    const UIScale::Rect r = areaScreenRect(area);
    if (x < r.x || y < r.y || x >= r.x + r.width || y >= r.y + r.height)
        return false;

    if (Zoom::GetState().zoomed() && area->tag == 'FILD' &&
        !Zoom::GetState().battlefieldDragging() &&
        battlefieldAt(areas, x, y, eventTag) != area)
        return false;

    return true;
}

GameDllHooks::UiEventArea* GameDllHooks::battlefieldAt(UiEventArea* areas, int x, int y, int eventTag)
{
    UiEventArea* battlefield = nullptr;
    for (UiEventArea* area = areas; area; area = area->next)
    {
        if ((area->flags & UI_DISABLED) || GetUIFilter().shouldIgnoreByTag(area->tag))
            continue;

        const UIScale::Rect r = areaScreenRect(area);
        if (x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height)
        {
            if (area->tag != 'FILD')
            {
                if (eventTag && !(area->flags & eventTag))
                    continue;
                return nullptr;
            }
            battlefield = area;
        }
    }
    return battlefield;
}

// HS2Engine (an [HS2Engine] section in the ini) or its CustomGameDLL release. Their own
// behaviour keys on this; any other game dll stays as upstream.
void ForgetGameMouse() { g_wndMouse = nullptr; }

// The centre crop ends (the first battlefield frame, renderer.cpp): the game's position leaves the
// crop's space at once, before its next edge-scroll test; drawDecorUiElements comes later in the
// frame. A mission starts at 1x: to the screen (native); drawDecorUiElements carries it on if not.
void LeaveViewCentreCrop()
{
    if (!g_wndMouse || g_wndMouseSpace != MouseSpace::Crop)
        return;
    g_wndMouse[0] -= (Screen::width_ - Screen::presentWidth_) / 2;
    g_wndMouse[1] -= (Screen::height_ - Screen::presentHeight_) / 2;
    g_wndMouseSpace = MouseSpace::Native;
}

bool GameDllHooks::hs2EngineGame()
{
    char section[4] = { 0 };
    const std::string ini = GameIni::Path();
    return DllVersionDetector::GetInstance().IsCustomGameDll() ||
           (!ini.empty() && GetPrivateProfileSectionA("HS2Engine", section, sizeof(section), ini.c_str()) > 0);
}

int __declspec(noinline) __cdecl     GameDllHooks::dispatchWndMessage(const DispatchWndMessageData& data)
{
    const int a2 = data.a2;
    const int a3 = data.a3;
    int a4 = data.a4;

    // View mode (HS2Engine zoom out): the client pointer of a mouse message is on the presented frame;
    // the game works in the view (the wheel carries screen coordinates: left alone).
    // Before the first battlefield frame the frame's centre is shown 1:1 (the mission objectives).
    int cropX, cropY;
    const bool mouseMessage = a2 >= WM_MOUSEFIRST && a2 <= WM_MOUSELAST && a2 != WM_MOUSEWHEEL;
    if (mouseMessage && ViewCentreCrop(&cropX, &cropY))
    {
        a4 = static_cast<int>(MAKELONG(static_cast<WORD>(static_cast<short>(LOWORD(a4)) + cropX),
                                       static_cast<WORD>(static_cast<short>(HIWORD(a4)) + cropY)));
        g_wndMouseSpace = MouseSpace::Crop;
    }
    else if (mouseMessage && Screen::ViewMode() && !Zoom::GetState().native())
    {
        g_wndMouseSpace = MouseSpace::Frame;
        const int x = static_cast<short>(LOWORD(a4)) * Screen::width_ / Screen::presentWidth_;
        const int y = static_cast<short>(HIWORD(a4)) * Screen::height_ / Screen::presentHeight_;
        a4 = static_cast<int>(MAKELONG(static_cast<WORD>(x), static_cast<WORD>(y)));
    }
    else if (mouseMessage)
        g_wndMouseSpace = MouseSpace::Native;

    int* const dword_1106F6F0 = data.dword_1106F6F0;
    int* const mouseX = dword_1106F6F0 + 1;
    int* const mouseY = dword_1106F6F0 + 2;
    g_wndMouse = mouseX;
    int* const dword_1106F6FC = dword_1106F6F0 + 3;
    int* const dword_1106F700 = dword_1106F6F0 + 4;
    int* const dword_11070710 = data.wndClickGlobals;
    int* const dword_11070714 = data.wndClickGlobals + 1;
    int* const dword_11070718 = data.wndClickGlobals + 2;
    int* const dword_1107071C = data.wndClickGlobals + 3;
    int* const dword_11070720 = data.wndClickGlobals + 4;
    int* const dword_11070724 = data.wndClickGlobals + 5;
    int* const dword_11070728 = data.wndClickGlobals + 6;

    auto const dispatchMouseButtonEvent = data.dispatchMouseButtonEvent;
    auto const dispatchMouseMoveEvent = data.dispatchMouseMoveEvent;
    auto const writeEventToRingBuffer = data.writeEventToRingBuffer;
    auto const multiByteToWideCharOr = data.multiByteToWideCharOr;

    Zoom::State& zoom = Zoom::GetState();

    const auto setMousePosition = [mouseX, mouseY, a4]()
        {
            *mouseX = (unsigned short)a4;
            *mouseY = HIWORD(a4);
        };

    // HS2Engine (an [HS2Engine] section in the ini) and its CustomGameDLL release steer units
    // with the keypad, whose keys send the arrow codes with NumLock off: only the real arrow
    // keys (extended, lParam bit 24) pan then. Any other game dll, as upstream.
    static const bool hs2Engine = hs2EngineGame();
    const auto setPanKey = [&zoom, a3, a4](bool pressed)
        {
            if (hs2Engine && !(a4 & (1 << 24)))
                return;
            switch (a3)
            {
            case VK_LEFT:  zoom.setPanDirection(Zoom::State::PanLeft, pressed); break;
            case VK_RIGHT: zoom.setPanDirection(Zoom::State::PanRight, pressed); break;
            case VK_UP:    zoom.setPanDirection(Zoom::State::PanUp, pressed); break;
            case VK_DOWN:  zoom.setPanDirection(Zoom::State::PanDown, pressed); break;
            default: break;
            }
        };

    if (a2 == WM_KILLFOCUS || a2 == WM_CANCELMODE || a2 == WM_CAPTURECHANGED)
        zoom.cancelInput();

    DWORD tick;

    // Mouse
    if ((*dword_1106F6F0 & 1) != 0)
    {
        tick = *dword_11070710 ? GetTickCount() : data.a3;

        switch (a2)
        {
        case WM_MOUSEMOVE:
        {
            int prevY = *mouseY;
            int prevX = *mouseX;

            setMousePosition();

            dispatchMouseMoveEvent(prevX, prevY, *mouseX, *mouseY);

            *dword_1106F6FC = a3 & 1;
            *dword_1106F700 = (a3 >> 1) & 1;
            break;
        }

        case WM_LBUTTONDOWN:
        {
            zoom.setDragButton(
                Zoom::State::LeftButton,
                true,
                battlefieldAt(data.uiEventAreas, *mouseX, *mouseY) != nullptr);
            dispatchMouseButtonEvent(8);

            if (*dword_11070710)
            {
                if (tick - *dword_11070714 < GetDoubleClickTime() &&
                    abs(*mouseX - *dword_11070718) < 4 &&
                    abs(*mouseY - *dword_1107071C) < 4)
                {
                    dispatchMouseButtonEvent(128);
                }

                *dword_1107071C = *mouseY;
                *dword_11070714 = tick;
                *dword_11070718 = *mouseX;
                *dword_11070720 = -1000000;
                *dword_11070724 = -1000000;
            }

            *dword_1106F6FC = a3 & 1;
            *dword_1106F700 = (a3 >> 1) & 1;
            break;
        }

        case WM_LBUTTONUP:
            dispatchMouseButtonEvent(16);
            zoom.setDragButton(Zoom::State::LeftButton, false);
            break;

        case WM_LBUTTONDBLCLK:
            dispatchMouseButtonEvent(128);
            break;

        case WM_RBUTTONDOWN:
        {
            zoom.setDragButton(
                Zoom::State::RightButton,
                true,
                battlefieldAt(data.uiEventAreas, *mouseX, *mouseY) != nullptr);
            dispatchMouseButtonEvent(32);

            if (*dword_11070710)
            {
                if (tick - *dword_11070714 < GetDoubleClickTime() &&
                    abs(*mouseX - *dword_11070720) < 4 &&
                    abs(*mouseY - *dword_11070724) < 4)
                {
                    dispatchMouseButtonEvent(256);
                }

                *dword_11070724 = *mouseY;
                *dword_11070714 = tick;
                *dword_11070720 = *mouseX;
                *dword_11070718 = -1000000;
                *dword_1107071C = -1000000;
            }
            break;
        }

        case WM_RBUTTONUP:
            dispatchMouseButtonEvent(64);
            zoom.setDragButton(Zoom::State::RightButton, false);
            break;

        case WM_RBUTTONDBLCLK:
            dispatchMouseButtonEvent(256);
            break;

        case WM_MOUSEWHEEL:
        {
            if (UiEventArea* area = battlefieldAt(data.uiEventAreas, *mouseX, *mouseY))
            {
                zoom.setBattlefield({ area->x, area->y, area->width, area->height });
                if (zoom.mode() != Zoom::Mode::Off && !zoom.dragging())
                {
                    zoom.noteZoomInput(GetTickCount());
                    zoom.addWheelDelta(GET_WHEEL_DELTA_WPARAM(a3));
                }
            }
            break;
        }

        case WM_MBUTTONDOWN:
        {
            if (!zoom.dragging())
            {
                if (UiEventArea* area = battlefieldAt(data.uiEventAreas, *mouseX, *mouseY))
                {
                    zoom.setBattlefield({ area->x, area->y, area->width, area->height });
                    zoom.zoomOutFully();
                    zoom.noteZoomInput(GetTickCount());
                }
            }
            break;
        }

        default:
            break;
        }

        zoom.setPointer(*mouseX, *mouseY);
    }

    // Keyboard
    if ((*dword_1106F6F0 & 2) != 0)
    {
        switch (a2)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        {
            setPanKey(true);

            writeEventToRingBuffer('/KBD', a3 + 256, *mouseX, *mouseY);
            if (data.multiByteToWideCharOr)
                writeEventToRingBuffer('/UTF', a3 + 0x1000000, *mouseX, *mouseY);

            // Alt+Y toggles the UI
            if (altOnly() && a3 == 'Y')
            {
                bool newState = !GetUIFilter().isEnabled();
                GetUIFilter().setEnabled(newState);

                // There is some difference for SS v1.0. Since it doesn't have multiByte function, I use it to disable crew check
                if (!data.multiByteToWideCharOr)
                    GetUIFilter().setCrewCheck(false);

                const int screenHeight = data.screenHeight;
                const int screenWidth = data.screenWidth;

                auto const addUiEventArea = data.addUiEventArea;
                auto const removeUiEventAreaSafe = data.removeUiEventAreaSafe;
                auto const addUiElement = data.addUiElement;
                auto const removeUiElement = data.removeUiElement;

                UiEventArea* area = new UiEventArea();
                area->tag = UIFilter::getCustomTag();
                area->x = 0;
                area->y = 0;
                area->width = screenWidth;
                area->height = screenHeight;
                area->flags = 0x85FF;
                area->flags_2 = 0x8020;
                addUiEventArea(area);

                UiStrategicMapElement* fake = new UiStrategicMapElement();
                memset(fake, 0, sizeof(*fake));
                fake->vtable = data.strategicMapUiVtable;
                fake->rightX = screenWidth - 1;
                fake->bottomY = screenHeight - 1;
                fake->uiEventArea = area;
                fake->var_24 = -1;
                fake->sprites = new uint16_t[screenWidth * screenHeight];
                fake->stride = screenWidth;
                fake->clipRight = screenWidth - 1;
                fake->clipBottom = screenHeight - 1;
                fake->dstBuf = fake->sprites;
                // Need to save pointer into a separate variable since the field will be zeroed before deleting memory
                uint8_t* const zoneBuffer = new uint8_t[screenWidth * screenHeight * 2];
                fake->zoneBuffer = zoneBuffer;
                fake->isMapLoaded = true;
                fake->type = UIFilter::getCustomType();
                addUiElement(fake, fake->type);

                fake->zoneBuffer = nullptr;
                fake->dstBuf = nullptr;
                removeUiEventAreaSafe(area);
                removeUiElement(fake);

                delete[] fake->sprites;
                delete[] zoneBuffer;
                delete area;
                delete fake;
            }

            break;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP:
        {
            setPanKey(false);

            writeEventToRingBuffer('/KBD', a3 + 512, *mouseX, *mouseY);
            if (data.multiByteToWideCharOr)
                writeEventToRingBuffer('/UTF', a3 + 0x2000000, *mouseX, *mouseY);

            break;
        }

        case WM_CHAR:
        case WM_SYSCHAR:
        {
            writeEventToRingBuffer('/KBD', a3, *mouseX, *mouseY);

            if (!data.multiByteToWideCharOr)
                break;

            if (IsDBCSLeadByte((BYTE)a3))
            {
                *dword_11070728 = (unsigned char)a3;
            }
            else
            {
                const int lead = *dword_11070728;
                const int ch = multiByteToWideCharOr(
                    lead ? (((a3 & 0xFF) << 8) | lead) : (a3 & 0xFF));
                writeEventToRingBuffer('/UTF', ch, *mouseX, *mouseY);
                if (lead)
                    *dword_11070728 = 0;
            }
            break;
        }

        default:
            break;
        }
    }

    // Timer
    if ((*dword_1106F6F0 & 4) != 0 && a2 == 275)
        writeEventToRingBuffer('/TIM', a3, *mouseX, *mouseY);

    return 1;
}
