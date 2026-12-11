#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

enum class HistoryPhase { Rewind, Collect, Replay, SyncUndo, SyncRedo, Finished };

// The temporary stack only reveals its exact size once Rewind finishes.
// Until then use the structural commands measured during this same action.
struct HistoryTiming
{
    unsigned long long commands = 0;
    double forwardMs = 0;
    double rewindMs = 0;
    double phaseStartMs = 0;
    HistoryPhase phase = HistoryPhase::Rewind;
    // Replay and redo scale with the forward work; sync-undo with rewind.
    std::array<double, 3> ratios{1, 1, 1};

    void Enter(HistoryPhase next, double now)
    {
        const double elapsed = now - phaseStartMs;
        if (phase == HistoryPhase::Rewind)
            rewindMs = elapsed;
        else if (phase >= HistoryPhase::Replay && phase <= HistoryPhase::SyncRedo)
        {
            const double basis = phase == HistoryPhase::SyncUndo ? rewindMs : forwardMs;
            if (basis >= 100)
                ratios[static_cast<unsigned>(phase) - 2] = std::clamp(elapsed / basis, 0.01, 100.0);
        }
        phase = next;
        phaseStartMs = now;
    }

    double RemainingMs(double now, unsigned long long done, unsigned long long total) const
    {
        const double elapsed = now - phaseStartMs;
        double left = 0;
        double rewind = rewindMs;
        if (phase == HistoryPhase::Rewind)
        {
            const auto target = (std::max)(commands, done);
            // Smooth the first samples with the measured forward rate.
            const double rate = (elapsed + 4 * forwardMs / (std::max)(1ULL, commands)) / (done + 4);
            left = rate * (target - done);
            rewind = elapsed + left;
        }
        if (phase == HistoryPhase::Collect && done && total >= done)
            left = elapsed / done * (total - done);
        for (unsigned i = 0; i < ratios.size(); ++i)
        {
            const auto step = static_cast<HistoryPhase>(i + 2);
            if (step >= phase)
            {
                const double cost = ratios[i] * (step == HistoryPhase::SyncUndo ? rewind : forwardMs);
                left += (std::max)(0.0, cost - (step == phase ? elapsed : 0.0));
            }
        }
        return left;
    }
};
