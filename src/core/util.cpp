#include "pch.h"
#include "util.h"
#include "Log.h"
#include <thread>

static void LogError(const std::string& message)
{
    Log::Write("error: %s", message.c_str());
}

static void ShowError(const std::string& message, bool isCritical)
{
    MessageBoxA(NULL, message.c_str(), "MultiCAD error", MB_OK | MB_ICONERROR);
    if (isCritical)
        ExitProcess(EXIT_FAILURE);
}

void ShowErrorNow(const std::string& message, bool isCritical)
{
    LogError(message);
    ShowError(message, isCritical);
}

void ShowErrorAsync(std::string message, bool isCritical)
{
    LogError(message);
    // The thread outlives the caller, so it has to own the text.
    std::thread([message = std::move(message), isCritical]() {
        ShowError(message, isCritical);
        }).detach();
}
