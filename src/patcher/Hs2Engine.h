#pragma once

#include <string>
#include <string_view>

#include "DllVersionDetector.h"
#include "GameIni.h"

// HS2Engine (an [HS2Engine] section in the ini) or its CustomGameDLL release. What the fork
// adds or leaves out for them keys on this; any other game dll stays as upstream.
namespace Hs2Engine
{
    inline bool& State()
    {
        static bool game = false;
        return game;
    }

    // Once the game dll is identified: as the display starts, and at each load.
    inline bool Detect()
    {
        char section[4] = { 0 };
        const std::string ini = GameIni::Path();
        State() = DllVersionDetector::GetInstance().IsCustomGameDll() ||
                  (!ini.empty() && GetPrivateProfileSectionA("HS2Engine", section, sizeof(section), ini.c_str()) > 0);
        return State();
    }

    inline bool IsGame() { return State(); }

    // Features (FeatureSpecs.h) it has its own version of, in the same game code.
    inline bool Replaces(const std::string_view feature)
    {
        return IsGame() && (feature == "autosave" || feature == "save when a player drops" || feature == "scroll pacing");
    }
}
