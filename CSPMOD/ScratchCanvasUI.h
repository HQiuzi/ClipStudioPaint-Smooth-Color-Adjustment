#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <filesystem>
#include <functional>
#include <string>

// Run on PAINT's UI thread. Pump the host loop while waiting for dialogs and
// document changes. A command is issued once and each transition is observed.
namespace ScratchCanvasUI
{
enum class Command
{
    SelectAll,
    Deselect,
    Copy,
    Paste,
    DeleteLayers
};
bool Invoke(HWND owner, Command command, const std::function<bool()> &stillActive);
bool RenameLayer(HWND owner, const std::wstring &name, const std::function<bool()> &stillSelected);
bool SaveCopy(HWND owner, const std::filesystem::path &file, const std::function<bool()> &stillActive);
bool CloseScratch(HWND owner, const std::wstring &stem, const std::function<bool()> &stillActive);
bool Wait(const std::function<bool()> &ready, DWORD timeoutMs);
HWND OwnedDialog(HWND owner);
bool Open(HWND owner, const std::filesystem::path &file, const std::function<bool()> &stillActive);
bool ShowsDocument(HWND owner, const std::wstring &stem);
bool CanEdit(HWND owner);
} // namespace ScratchCanvasUI
