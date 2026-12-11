#pragma once

#include <Windows.h>
#include <shlobj.h>
#include <string>
#include "HistoryProgress.h"

// Owned by the thread performing the action. The shell paints its dialog on
// a separate thread even while a synchronous host rendering command is busy.
class EffectLayerProgress
{
public:
    EffectLayerProgress() = default;
    ~EffectLayerProgress();
    EffectLayerProgress(const EffectLayerProgress&) = delete;
    EffectLayerProgress& operator=(const EffectLayerProgress&) = delete;

    using Lookup = std::wstring (*)(const wchar_t*);
    bool Start(HWND owner, bool canRollback, Lookup label);
    void Phase(const wchar_t* textId);
    void Finalizing(unsigned long long commands, double forwardMs);
    void HistoryUpdate(HistoryPhase phase, ULONGLONG done, ULONGLONG total);
    void Complete();
    void BeginSteps(const wchar_t* textId, ULONGLONG count);
    void StepCompleted();
    bool CancelRequested();

private:
    IProgressDialog* dialog_ = nullptr;
    HWND owner_ = nullptr;
    Lookup label_ = nullptr;
    HRESULT comInit_ = E_FAIL;
    bool canCancel_ = false;
    bool restoreOwner_ = false;
    ULONGLONG total_ = 0, done_ = 0, started_ = 0, lastUpdate_ = 0;
    std::wstring phase_, estimating_, remaining_, seconds_;
    HistoryTiming history_;
    std::wstring historyRemaining_, expectedFinish_;
};
