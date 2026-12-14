#include "EffectLayerProgress.h"
#include <cmath>
#include <ctime>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

EffectLayerProgress::~EffectLayerProgress()
{
    // A modeless shell progress window activates its owner when it closes.
    // The owner must already be enabled or Windows can activate another app.
    if (restoreOwner_ && IsWindow(owner_))
        EnableWindow(owner_, TRUE);
    if (dialog_)
    {
        dialog_->StopProgressDialog();
        dialog_->Release();
    }
    if (SUCCEEDED(comInit_))
        CoUninitialize();
}

bool EffectLayerProgress::Start(HWND owner, bool canRollback, Lookup label)
{
    if (!IsWindow(owner))
        return false;
    owner_ = owner;
    label_ = label;
    comInit_ = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(comInit_) && comInit_ != RPC_E_CHANGED_MODE)
        return false;
    if (FAILED(CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog_))))
        return false;

    canCancel_ = canRollback;
    estimating_ = label_(L"STRID_EFFECT_ESTIMATING");
    remaining_ = label_(L"STRID_EFFECT_REMAINING");
    seconds_ = label_(L"STRID_EFFECT_SECONDS");
    dialog_->SetTitle(label_(L"STRID_APPLYEFFECTLAYERS_TITLE").c_str());
    dialog_->SetCancelMsg(label_(L"STRID_EFFECT_STOPPING").c_str(), nullptr);
    const DWORD flags = PROGDLG_NOMINIMIZE | PROGDLG_NOTIME |
                        (canCancel_ ? 0 : PROGDLG_NOCANCEL);
    if (FAILED(dialog_->StartProgressDialog(owner, nullptr, flags, nullptr)))
        return false;
    restoreOwner_ = IsWindowEnabled(owner) != FALSE;
    if (restoreOwner_)
        EnableWindow(owner, FALSE);
    Phase(L"STRID_EFFECT_PREPARING");
    return true;
}

void EffectLayerProgress::Phase(const wchar_t* textId)
{
    phase_ = label_(textId);
    dialog_->SetLine(1, phase_.c_str(), FALSE, nullptr);
    dialog_->SetLine(2, L"", FALSE, nullptr);
}

namespace
{
thread_local std::array<double, 3> lastReplayRatios{1, 1, 1};

const wchar_t* HistoryLabel(HistoryPhase phase)
{
    switch (phase)
    {
    case HistoryPhase::Rewind: return L"STRID_HISTORY_REWIND";
    case HistoryPhase::Collect: return L"STRID_HISTORY_COLLECT";
    case HistoryPhase::Replay: return L"STRID_HISTORY_REPLAY";
    case HistoryPhase::SyncUndo: return L"STRID_HISTORY_UNDO";
    case HistoryPhase::SyncRedo: return L"STRID_HISTORY_REDO";
    default: return L"STRID_HISTORY_FINISHED";
    }
}
}

void EffectLayerProgress::Finalizing(unsigned long long commands, double forwardMs)
{
    Phase(L"STRID_EFFECT_COMMITTING");
    dialog_->SetCancelMsg(phase_.c_str(), nullptr);
    history_.commands = commands;
    history_.forwardMs = forwardMs;
    history_.phaseStartMs = static_cast<double>(GetTickCount64());
    history_.ratios = lastReplayRatios;
    historyRemaining_ = label_(L"STRID_HISTORY_REMAINING");
    expectedFinish_ = label_(L"STRID_HISTORY_FINISH_TIME");
    lastUpdate_ = 0;
}

void EffectLayerProgress::HistoryUpdate(HistoryPhase phase, ULONGLONG done, ULONGLONG total)
{
    const ULONGLONG tick = GetTickCount64();
    const double now = static_cast<double>(tick);
    const bool transition = phase != history_.phase;
    if (transition)
        history_.Enter(phase, now);
    if (done && done != total && !transition && tick - lastUpdate_ < 200)
        return;
    lastUpdate_ = tick;

    if (phase == HistoryPhase::Finished)
    {
        lastReplayRatios = history_.ratios;
        Phase(HistoryLabel(phase));
        return;
    }
    // Count equal stages for the bar. Time estimates are weighted separately.
    constexpr ULONGLONG span = 1000;
    const ULONGLONG denominator = total ? total : history_.commands;
    const ULONGLONG within = denominator ? (std::min)(span - 1, done * span / denominator) : 0;
    dialog_->SetProgress64(span * static_cast<unsigned>(phase) + within, 5 * span);
    std::wstring status = label_(HistoryLabel(phase));
    if (phase == HistoryPhase::Rewind || phase == HistoryPhase::Collect)
    {
        status += L"  " + std::to_wstring(done);
        if (total)
            status += L" / " + std::to_wstring(total);
    }
    dialog_->SetLine(1, status.c_str(), FALSE, nullptr);

    const auto seconds = static_cast<long long>(std::ceil(history_.RemainingMs(now, done, total) / 1000));
    const std::time_t finish = std::time(nullptr) + seconds;
    std::tm local{};
    wchar_t clock[16]{};
    std::wstring eta = historyRemaining_ + L" " + std::to_wstring((std::max)(1LL, seconds)) + L" " + seconds_;
    if (localtime_s(&local, &finish) == 0 && std::wcsftime(clock, 16, L"%H:%M:%S", &local))
        eta += L"  ·  " + expectedFinish_ + L" " + clock;
    dialog_->SetLine(2, eta.c_str(), FALSE, nullptr);
    dialog_->SetCancelMsg((status + L"  " + eta).c_str(), nullptr);
}

void EffectLayerProgress::Complete()
{
    dialog_->SetProgress64(total_ + 1, total_ + 1);
}

void EffectLayerProgress::BeginSteps(const wchar_t* textId, ULONGLONG count)
{
    Phase(textId);
    total_ = count;
    done_ = 0;
    started_ = GetTickCount64();
    dialog_->SetLine(1, (phase_ + L"  0 / " + std::to_wstring(total_)).c_str(), FALSE, nullptr);
    dialog_->SetLine(2, estimating_.c_str(), FALSE, nullptr);
    // Reserve the final unit for result verification and history commit.
    dialog_->SetProgress64(0, total_ + 1);
}

void EffectLayerProgress::StepCompleted()
{
    ++done_;
    const ULONGLONG now = GetTickCount64();
    if (done_ > 1 && done_ < total_ && now - lastUpdate_ < 150)
        return;
    lastUpdate_ = now;
    dialog_->SetProgress64(done_, total_ + 1);
    dialog_->SetLine(1, (phase_ + L"  " + std::to_wstring(done_) + L" / " +
                         std::to_wstring(total_)).c_str(), FALSE, nullptr);
    if (done_ < total_)
    {
        const double sec = (now - started_) / 1000.0 / done_ * (total_ - done_);
        dialog_->SetLine(2, (remaining_ + L" " + std::to_wstring(
            static_cast<ULONGLONG>(std::ceil(sec))) + L" " + seconds_).c_str(), FALSE, nullptr);
    }
    else
        dialog_->SetLine(2, L"", FALSE, nullptr);
}

bool EffectLayerProgress::CancelRequested()
{
    // Service pending paint at a consistent layer boundary. Leave editing,
    // autosave timers and undo commands queued until the transaction closes.
    MSG msg{};
    if (PeekMessageW(&msg, owner_, WM_PAINT, WM_PAINT, PM_REMOVE))
    {
        if (msg.message == WM_QUIT)
            PostQuitMessage(static_cast<int>(msg.wParam));
        else
            DispatchMessageW(&msg);
    }
    return canCancel_ && dialog_->HasUserCancelled();
}
