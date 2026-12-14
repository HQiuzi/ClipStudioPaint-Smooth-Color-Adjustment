#pragma once

class ScriptAction_ApplyEffectLayers
{
public:
    enum class Result
    {
        Success,
        Unavailable,
        InvalidSelection,
        NoTargetLayers,
        ProgressUnavailable,
        ScratchFailed,
        ReturnFailed,
        PasteUnverified,
        RenameUnverified,
        RemoveUnverified,
        Cancelled,
        OperationFailed
    };

    static bool Available();
    static Result Run(bool protectTimelapse = true);
    static bool HasTransfer();
};
