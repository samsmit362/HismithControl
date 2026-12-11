// FredorchSplinePlanner.h
//
// Header-only utility for planning discrete device-position / device-speed
// segments (a "spline") that approximate a continuous funscript trajectory
// on the Fredorch F21S positional actuator.
//
// The actuator supports:
//   - A finite set of discrete device positions (from fredorch_data::positions_data,
//     typically multiples of 10: 10, 20, 30, ..., 150, optionally up to 200 for Pro).
//   - A finite set of discrete speeds (from fredorch_data::speeds_data, indices 0..N-1,
//     mapped to real mm/s values via calibration).
//
// Position mapping (non-linear, through real mm calibration):
//
//   ORIGINAL funscript pos (0..100):
//     pos == 0   -> max extension (fully extended) -> device pos == g_max_device_pos
//     pos == 100 -> home position (fully retracted) -> device pos == 0
//
//   INVERTED .second = 100 - pos (0..100):
//     .second == 0   -> home position (fully retracted) -> device pos == 0
//     .second == 100 -> max extension (fully extended)  -> device pos == g_max_device_pos
//
//   Mapping chain:
//     .second (inverted) <-> mm (real travel, from fd.positions_data)
//                        <-> device_pos (grid value, <= g_max_device_pos)
//
// The DP (Viterbi / Bellman) searches over the discrete grid of device
// positions and speed indices to find the chain of segments that:
//   - minimises shape error (mm deviation from the reference curve)
//   - minimises time error (accumulated segment time vs. target duration)
//   - minimises jerk (delta-v between consecutive segments)
//   - respects a gear-ladder constraint (|delta_speed_index| <= 2)
//   - supports hold (full stop) sections: horizontal segments with
//     dev_speed == DEVICE_STOP_SPEED and duration >= minPlateauMs
//   - uses soft start / end (speed <= 7 on first / last segment for long strokes)
//
// All code, comments, and log text are in ENGLISH per project spec
// (.roo/rules/agents.md).

#pragma once

// Workaround: windows.h (included earlier in main.cpp) defines function-like
// min/max macros that break textual uses of std::min / std::max. Undef them
// while this header's inline functions are parsed, then restore them at the
// very end so the rest of main.cpp (which relies on the bare min/max macros)
// keeps compiling.
#ifdef max
#undef max
#define FSP_PLANNER_RESTORE_MAX 1
#endif
#ifdef min
#undef min
#define FSP_PLANNER_RESTORE_MIN 1
#endif

#include <QPair>
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace FredorchSplinePlanner
{
    // -----------------------------------------------------------------
    // Segment descriptor (output of the DP)
    // -----------------------------------------------------------------
    // Sentinel speed: emulated full stop. A segment with
    // dev_speed == DEVICE_STOP_SPEED is a horizontal section (the device
    // holds its position); its duration is carried in time_ms and is
    // >= minPlateauMs of the planning call that produced it.
    constexpr int DEVICE_STOP_SPEED = -1;

    struct Segment
    {
        int dev_pos   = 0;    // device position (from fd.positions_data grid)
        int dev_speed = 0;    // speed index (0..N-1 into fd.speeds_data), or DEVICE_STOP_SPEED
        double time_ms = 0.0; // computed segment duration (ms)
    };

    // -----------------------------------------------------------------
    // Non-linear mapping helpers
    // -----------------------------------------------------------------
    // positions: fd.positions_data — sorted ascending in device_pos,
    //            each entry is (device_pos, real_mm).
    // speeds:    fd.speeds_data  — sorted ascending in speed index,
    //            each entry is (speed_index, real_mm_per_second).

    // Real mm travel distance for a (possibly non-grid) device position.
    // Linear interpolation between calibration points; linear extrapolation
    // beyond the last calibrated point.
    inline double mmForDevPos(const std::vector<QPair<int, double>>& positions, double devPos)
    {
        if (devPos <= 0.0 || positions.empty()) return 0.0;

        double prevDev = 0.0, prevMm = 0.0;
        for (const auto& pt : positions)
        {
            const double curDev = static_cast<double>(pt.first);
            const double curMm  = pt.second;
            if (devPos <= curDev)
            {
                const double denom = std::max(1e-6, curDev - prevDev);
                const double t = (devPos - prevDev) / denom;
                return prevMm + t * (curMm - prevMm);
            }
            prevDev = curDev;
            prevMm  = curMm;
        }

        // Linear extrapolation above the last calibrated point
        if (positions.size() >= 2)
        {
            const auto& p1 = positions[positions.size() - 2];
            const auto& p2 = positions.back();
            const double slope = (p2.second - p1.second)
                               / std::max(1.0, static_cast<double>(p2.first - p1.first));
            return p2.second + (devPos - p2.first) * slope;
        }
        return prevMm;
    }

    // Total real mm travel distance for the user-configured maximum device
    // position (g_max_device_pos).
    inline double mmTotal(const std::vector<QPair<int, double>>& positions, int maxDev)
    {
        return mmForDevPos(positions, static_cast<double>(maxDev));
    }

    // Inverse: device position (continuous) for a given real mm distance.
    // Linear interpolation between calibration points (in mm space);
    // linear extrapolation beyond the last calibrated point.
    inline double devPosForMmContinuous(const std::vector<QPair<int, double>>& positions, double mm)
    {
        if (mm <= 0.0 || positions.empty()) return 0.0;

        double prevMm = 0.0, prevDev = 0.0;
        for (const auto& pt : positions)
        {
            const double curMm  = pt.second;
            const double curDev = static_cast<double>(pt.first);
            if (mm <= curMm)
            {
                const double denom = std::max(1e-6, curMm - prevMm);
                const double t = (mm - prevMm) / denom;
                return prevDev + t * (curDev - prevDev);
            }
            prevMm  = curMm;
            prevDev = curDev;
        }

        // Linear extrapolation above the last calibrated point
        if (positions.size() >= 2)
        {
            const auto& p1 = positions[positions.size() - 2];
            const auto& p2 = positions.back();
            const double slope = static_cast<double>(p2.first - p1.first)
                               / std::max(1e-6, p2.second - p1.second);
            return p2.first + (mm - p2.second) * slope;
        }
        return prevDev;
    }

    // Inverse: device position (snapped to the discrete grid from
    // fd.positions_data, clamped to [0, maxDev]) for a given real mm.
    inline int devPosForMm(const std::vector<QPair<int, double>>& positions,
                           double mm, int maxDev)
    {
        // Handle boundary cases directly (positions_data grid starts at 10,
        // so 0 is not a grid point and would be incorrectly snapped to 10)
        if (mm <= 0.0) return 0;
        const double mt = mmTotal(positions, maxDev);
        if (mt > 1e-6 && mm >= mt) return maxDev;

        double devContinuous = devPosForMmContinuous(positions, mm);
        devContinuous = std::clamp(devContinuous, 0.0, static_cast<double>(maxDev));

        // Snap to the closest grid point (from positions_data, <= maxDev)
        // Also consider 0 as a valid candidate (not in positions_data)
        int best = 0;
        double bestDist = std::abs(0.0 - devContinuous);
        for (const auto& pt : positions)
        {
            if (pt.first > maxDev) break;
            const double d = std::abs(static_cast<double>(pt.first) - devContinuous);
            if (d < bestDist)
            {
                bestDist = d;
                best = pt.first;
            }
        }
        return std::clamp(best, 0, maxDev);
    }

    // funscript .second (0..100, inverted: 0 = home, 100 = fully extended)
    // for a given device position.
    inline double secondForDevPos(const std::vector<QPair<int, double>>& positions,
                                  double devPos, int maxDev)
    {
        const double mt = mmTotal(positions, maxDev);
        if (mt <= 1e-6) return 0.0;
        return 100.0 * mmForDevPos(positions, devPos) / mt;
    }

    // Device position (snapped to grid, clamped to [0, maxDev]) for a given
    // funscript .second (0..100, inverted).
    inline int devPosForSecond(const std::vector<QPair<int, double>>& positions,
                               double second, int maxDev)
    {
        const double mt = mmTotal(positions, maxDev);
        if (mt <= 1e-6) return 0;
        const double mm = std::clamp(second, 0.0, 100.0) / 100.0 * mt;
        return devPosForMm(positions, mm, maxDev);
    }

    // -----------------------------------------------------------------
    // Segment timing
    // -----------------------------------------------------------------
    // Computed duration (ms) of a move between two device positions at a
    // given speed index, using the real mm calibration.
    inline double calcSegmentTimeMs(const std::vector<QPair<int, double>>& positions,
                                    const std::vector<QPair<int, double>>& speeds,
                                    int fromDev, int toDev, int speedIdx)
    {
        if (fromDev == toDev || speeds.empty()) return 0.0;
        const int s = std::clamp(speedIdx, 0, static_cast<int>(speeds.size()) - 1);
        const double v = speeds[s].second;
        if (v <= 1e-6) return 1e9;
        const double distMm = std::abs(
            mmForDevPos(positions, static_cast<double>(toDev)) -
            mmForDevPos(positions, static_cast<double>(fromDev)));
        return (distMm / v) * 1000.0;
    }

    // -----------------------------------------------------------------
    // Reference-curve sampling
    // -----------------------------------------------------------------
    // Linear interpolation of origin[i].second at video time t.
    inline double sampleOriginSecondAt(const std::vector<QPair<int, double>>& origin, int t)
    {
        if (origin.empty()) return 0.0;
        if (t <= origin.front().first) return origin.front().second;
        if (t >= origin.back().first)  return origin.back().second;

        auto it = std::lower_bound(
            origin.begin(), origin.end(), t,
            [](const QPair<int, double>& a, int t) { return a.first < t; });

        if (it == origin.begin()) return it->second;
        if (it == origin.end())   return std::prev(it)->second;

        const auto& p2 = *it;
        const auto& p1 = *std::prev(it);
        const double dt = static_cast<double>(p2.first - p1.first);
        if (dt <= 1e-6) return p2.second;
        const double alpha = static_cast<double>(t - p1.first) / dt;
        return p1.second + alpha * (p2.second - p1.second);
    }

    // -----------------------------------------------------------------
    // Discrete position grid
    // -----------------------------------------------------------------
    // Build the list of allowed device positions (values from
    // fd.positions_data that are <= maxDev) in the closed interval [a, b].
    // Ensures both endpoints are present.
    inline std::vector<int> gridBetween(const std::vector<QPair<int, double>>& positions,
                                        int a, int b, int maxDev)
    {
        std::vector<int> grid;
        const int lo = std::min(a, b);
        const int hi = std::max(a, b);
        for (const auto& pt : positions)
        {
            if (pt.first > maxDev) break;
            if (pt.first >= lo && pt.first <= hi)
                grid.push_back(pt.first);
        }
        // Ensure 0 is included if it's in range (not in positions_data grid)
        if (lo <= 0 && (grid.empty() || grid.front() != 0))
            grid.insert(grid.begin(), 0);
        if (grid.empty() || grid.front() != lo)
            grid.insert(grid.begin(), lo);
        if (grid.back() != hi)
            grid.push_back(hi);
        std::sort(grid.begin(), grid.end());
        grid.erase(std::unique(grid.begin(), grid.end()), grid.end());
        // For downward strokes (a > b), reverse the grid so that
        // grid[0] == a (start) and grid[P-1] == b (end)
        if (a > b) std::reverse(grid.begin(), grid.end());
        return grid;
    }

    // -----------------------------------------------------------------
    // DP (Viterbi / Bellman) for one half-stroke
    // -----------------------------------------------------------------
    // Plans a sequence of numSegs segments that move the device from
    // posStart to posEnd in the time window [tStart, tEnd], approximating
    // the shape encoded in `origin`.
    //
    // posStart, posEnd: device positions (grid values)
    // tStart, tEnd:     video time (ms) of the stroke's start and end
    // maxDev:           user-configured maximum device position (g_max_device_pos)
    // numSegs:          number of segments (>= 1)
    // minPlateauMs:     minimum duration (ms) of a hold (stop) section.
    //                   Hold variants are stepped in 50 ms increments from
    //                   minPlateauMs up to the full stroke duration.
    //
    // outSegments may contain horizontal "hold" segments with
    // dev_speed == DEVICE_STOP_SPEED (the device stops and holds its
    // position for the segment duration). If the stroke is shorter than
    // minPlateauMs, holds are not possible and the DP behaves exactly as
    // before. A hold as the FINAL segment is penalized when the reference
    // is still moving at the end of the stroke (end speed >= 2/3 of the
    // device's zero speed), so the device does not "park" early at the
    // end position; if the reference is (nearly) stopped, a final hold is
    // allowed without penalty.
    //
    // Returns true if a valid chain was found; outSegments is filled with
    // the optimal sequence.
    inline bool planHalfStrokeDP(
        const std::vector<QPair<int, double>>& positions,
        const std::vector<QPair<int, double>>& speeds,
        const std::vector<QPair<int, double>>& origin,
        int posStart, int posEnd,
        int tStart, int tEnd,
        int maxDev,
        int numSegs,
        int minPlateauMs,
        std::vector<Segment>& outSegments,
        bool allow_hold_zone = true,
        int maxMoveSegsBetweenHolds = 4,
        double minMoveSegMs = 250.0,
        int minSegmentDurationMs = 60,
        double maxOriginSpeedDiff = 1.25)
    {
        outSegments.clear();
        if (numSegs < 1) numSegs = 1;
        if (minPlateauMs < 1) minPlateauMs = 1;
        if (speeds.empty() || positions.empty()) return false;

        const bool directionUp = (posEnd >= posStart);
        const auto grid = gridBetween(positions, posStart, posEnd, maxDev);

        // Degenerate: only one grid point (start == end) — the device does
        // not move, so the whole stroke is a single hold (full stop) section.
        if (grid.size() < 2)
        {
            outSegments.push_back({posEnd, DEVICE_STOP_SPEED, static_cast<double>(tEnd - tStart)});
            return true;
        }

        const int P = static_cast<int>(grid.size());
        const int S = static_cast<int>(speeds.size());
        const int numSteps = numSegs;

        // Hold (stop) variants: horizontal sections with discrete durations
        // [minPlateauMs .. strokeDuration] stepped by kHoldDurStepMs:
        //   minPlateauMs, minPlateauMs + kHoldDurStepMs, ..., <= strokeDuration
        // Each variant is an extra state column in the DP (indices S .. S+H-1).
        // If the stroke is shorter than minPlateauMs, holds are impossible
        // (H = 0) and the DP behaves exactly as before.
        // A smaller step gives the DP finer control over hold duration, so it
        // can trim the trailing hold to free exactly the time a slow final move
        // needs (instead of being stuck on a 50 ms grid).
        constexpr int kHoldDurStepMs = 25;
        const int strokeDurMs = (tEnd > tStart) ? (tEnd - tStart) : 0;
        const int H = (allow_hold_zone && strokeDurMs >= minPlateauMs)
            ? (static_cast<int>((strokeDurMs - minPlateauMs) / kHoldDurStepMs) + 1)
            : 0;
        const int ST = S + H; // total speed state count (real + hold variants)
        std::vector<double> holdDur(H);
        for (int h = 0; h < H; h++)
            holdDur[h] = static_cast<double>(minPlateauMs + h * kHoldDurStepMs);

        // mm at each grid point
        std::vector<double> gridMm(P);
        for (int i = 0; i < P; i++)
            gridMm[i] = mmForDevPos(positions, static_cast<double>(grid[i]));

        const double mt = mmTotal(positions, maxDev);

        const double mmLo = std::min(gridMm[0], gridMm[P - 1]);
        const double mmHi = std::max(gridMm[0], gridMm[P - 1]);

        // Precompute reference mm at each step using UNIFORM time intervals.
        // Using actual accumulated time (newAccum) creates a self-reinforcing
        // feedback loop: slow speed → small newAccum → target near start →
        // small shape error → DP stays slow. Uniform time gives the DP a
        // fixed target to chase, while the time penalty (wTime) pulls
        // accumulated time toward the target.
        std::vector<double> refMmAtStep(numSteps + 1);
        refMmAtStep[0]       = gridMm[0];       // mm at posStart
        refMmAtStep[numSteps] = gridMm[P - 1];  // mm at posEnd
        for (int k = 1; k < numSteps; k++)
        {
            const int tk = tStart + static_cast<int>(
                std::round(static_cast<double>(tEnd - tStart) * k / numSteps));
            const double sRef = sampleOriginSecondAt(origin, tk);
            double mmRef = std::clamp(sRef, 0.0, 100.0) / 100.0 * mt;
            mmRef = std::clamp(mmRef, mmLo, mmHi);
            refMmAtStep[k] = mmRef;
        }

        // Precompute reference SPEED at each step from the origin trajectory.
        // This encodes the S-curve profile: slow start, fast middle, slow end.
        // The DP will naturally pick low speeds at edges and high in the middle.
        std::vector<double> refSpeedAtStep(numSteps + 1);
        refSpeedAtStep[0] = 0.0;
        for (int k = 1; k <= numSteps; k++)
        {
            const int tK  = tStart + static_cast<int>(
                std::round(static_cast<double>(tEnd - tStart) * k / numSteps));
            const int tKm = tStart + static_cast<int>(
                std::round(static_cast<double>(tEnd - tStart) * (k - 1) / numSteps));
            const double mmK  = std::clamp(sampleOriginSecondAt(origin, tK), 0.0, 100.0) / 100.0 * mt;
            const double mmKm = std::clamp(sampleOriginSecondAt(origin, tKm), 0.0, 100.0) / 100.0 * mt;
            const double dtMs = static_cast<double>(tK - tKm);
            refSpeedAtStep[k] = (dtMs > 0.0) ? std::abs(mmK - mmKm) / (dtMs / 1000.0) : 0.0;
        }

        // Precompute NON-UNIFORM time targets: for each grid position, find
        // when the original trajectory reaches that mm value. This encodes the
        // actual timing profile (slow parts take more time, fast parts less).
        std::vector<double> targetTimeAtGridPos(P);
        {
            const double totalDur = static_cast<double>(tEnd - tStart);
            targetTimeAtGridPos[0] = 0.0;
            int gridIdx = 0;
            double prevMm = std::clamp(sampleOriginSecondAt(origin, tStart), 0.0, 100.0) / 100.0 * mt;
            for (int t = tStart + 33; t <= tEnd; t += 33)
            {
                double curMm = std::clamp(sampleOriginSecondAt(origin, t), 0.0, 100.0) / 100.0 * mt;
                while (gridIdx + 1 < P)
                {
                    double nextGridMm = gridMm[gridIdx + 1];
                    bool crossed = directionUp
                        ? (prevMm < nextGridMm && curMm >= nextGridMm)
                        : (prevMm > nextGridMm && curMm <= nextGridMm);
                    if (!crossed) break;
                    double range = curMm - prevMm;
                    double frac = (std::abs(range) > 1e-9) ? (nextGridMm - prevMm) / range : 0.0;
                    int crossTime = (t - 33) + static_cast<int>(std::round(33.0 * frac));
                    targetTimeAtGridPos[gridIdx + 1] = static_cast<double>(crossTime - tStart);
                    gridIdx++;
                }
                prevMm = curMm;
            }
            // Fill any remaining grid positions not crossed during scan
            while (gridIdx + 1 < P)
            {
                targetTimeAtGridPos[gridIdx + 1] = totalDur;
                gridIdx++;
            }
            // Ensure strictly increasing time targets
            for (int i = 1; i < P; i++)
            {
                if (targetTimeAtGridPos[i] <= targetTimeAtGridPos[i - 1])
                    targetTimeAtGridPos[i] = targetTimeAtGridPos[i - 1] + 1.0;
            }
            targetTimeAtGridPos[P - 1] = totalDur;
        }

        // Compute the maximum origin speed (mm/s) over [tStart, tEnd]
        // to cap the planner's speed and prevent unrealistic velocity spikes
        double maxOriginSpeedMmSec = 0.0;
        {
            double prevMm = std::clamp(sampleOriginSecondAt(origin, tStart), 0.0, 100.0) / 100.0 * mt;
            // Sample at fine granularity (10ms steps) to catch speed peaks
            for (int ts = tStart + 10; ts < tEnd; ts += 10)
            {
                double curMm = std::clamp(sampleOriginSecondAt(origin, ts), 0.0, 100.0) / 100.0 * mt;
                double segMs = static_cast<double>(ts - (ts - 10));
                double v = std::abs(curMm - prevMm) / (segMs / 1000.0);
                if (v > maxOriginSpeedMmSec) maxOriginSpeedMmSec = v;
                prevMm = curMm;
            }
            // Final interval
            double lastMm = std::clamp(sampleOriginSecondAt(origin, tEnd), 0.0, 100.0) / 100.0 * mt;
            double lastSegMs = static_cast<double>(tEnd - (tEnd - 10));
            double lastV = std::abs(lastMm - prevMm) / (lastSegMs / 1000.0);
            if (lastV > maxOriginSpeedMmSec) maxOriginSpeedMmSec = lastV;
        }

        // Speeds in mm/s (indexed by speed index)
        std::vector<double> vOfSpeed(S);
        for (int s = 0; s < S; s++)
            vOfSpeed[s] = speeds[s].second;

        // Pre-compute whether the reference is (nearly) stopped by the end
        // of the stroke, to decide if a hold as the FINAL segment is
        // acceptable. Probe point: the last origin point if it lies >= 50 ms
        // before tEnd; otherwise the second-to-last point; fallback: the
        // very last point.
        bool penalizeFinalHold = false;
        {
            const double zeroSpeed = vOfSpeed.front();
            const double mmEnd = std::clamp(
                sampleOriginSecondAt(origin, tEnd), 0.0, 100.0) / 100.0 * mt;
            const int nOrigin = static_cast<int>(origin.size());
            const QPair<int, double>* probe = NULL;
            for (int i = origin.size() - 2; i >= 0; i--)
            {
                if ((tEnd - origin[i].first) >= 50)
                {
                    probe = &origin[i];
                    break;
                }
            }
            if (!probe)
            {
                if (nOrigin >= 3)
                {
                    probe = &origin[nOrigin - 3];
                }
                else if (nOrigin >= 2)
                {
                    probe = &origin[nOrigin - 2];
                }
            }

            if (probe)
            {
                const int dtProbe = tEnd - probe->first;
                if (dtProbe > 0 && zeroSpeed > 0.0)
                {
                    const double mmProbe = std::clamp(
                        sampleOriginSecondAt(origin, probe->first), 0.0, 100.0) / 100.0 * mt;
                    const double endSpeed =
                        std::abs(mmEnd - mmProbe) / (static_cast<double>(dtProbe) / 1000.0);
                    // A final hold is only acceptable when the reference moves
                    // slower than 2/3 of the device's zero (slowest) speed.
                    penalizeFinalHold = (endSpeed >= (2.0 / 3.0) * zeroSpeed);
                }
            }
        }

        // Limit max speed for very short amplitudes (anti-bounce protection)
        int maxSafeSpeed = S - 1;
        const double amplitudeMm = std::abs(gridMm[P - 1] - gridMm[0]);
        if (amplitudeMm <= 15.0)
            maxSafeSpeed = std::min(maxSafeSpeed, 8);

        // Cap speed by origin's max speed with 25% margin to prevent
        // the DP from using speeds the original trajectory never reaches
        if (maxOriginSpeedMmSec > 0.0)
        {
            const double originSpeedCap = std::max(vOfSpeed.front(), maxOriginSpeedMmSec * maxOriginSpeedDiff);
            for (int s = S - 1; s > 0; s--)
            {
                if (vOfSpeed[s] > originSpeedCap)
                    maxSafeSpeed = std::min(maxSafeSpeed, s - 1);
                else
                    break;
            }
        }

        // -----------------------------------------------------------------
        // Consecutive-move-segment limit (applied only when H > 0).
        // Between any two holds (or stroke boundaries) the DP may use at
        // most maxMoveSegsBetweenHolds move segments in a row.
        // -----------------------------------------------------------------
        const int maxConsecLimit = (H > 0 && maxMoveSegsBetweenHolds > 0)
            ? std::min(numSteps, maxMoveSegsBetweenHolds)
            : numSteps;

        // -----------------------------------------------------------------
        // DP tables: dp[step][posIdx][speed][consecMoves]
        // -----------------------------------------------------------------
        struct DpNode
        {
            double cost = std::numeric_limits<double>::infinity();
            double accumTime = 0.0;
            int prevPosIdx = -1;
            int prevSpeed = -1;
            int prevConsec = -1;
        };

        std::vector<std::vector<std::vector<std::vector<DpNode>>>> dp(
            numSteps + 1,
            std::vector<std::vector<std::vector<DpNode>>>(
                P,
                std::vector<std::vector<DpNode>>(
                    ST,
                    std::vector<DpNode>(maxConsecLimit + 1))));

        // Init: step 0, posIdx 0 (grid[0] == posStart), any speed, consecMoves = 0
        for (int s = 0; s <= maxSafeSpeed; s++)
        {
            dp[0][0][s][0].cost = 0.0;
            dp[0][0][s][0].accumTime = 0.0;
            dp[0][0][s][0].prevPosIdx = -1;
            dp[0][0][s][0].prevSpeed = -1;
            dp[0][0][s][0].prevConsec = -1;
        }

        // Weights of the objective function.
        // TIME is the primary criterion: the device must finish its stroke at
        // the original peak time (you cannot stretch the result afterwards, the
        // device physically covers each segment in a fixed real time). The shape
        // is already encoded in targetTimeAtGridPos / refMmAtStep, so the
        // speed-profile term is kept near-zero to avoid pulling the accumulated
        // time away from the target.
        constexpr double wShape = 1.0;   // shape fidelity (mm error squared)
        constexpr double wTime  = 8.0;   // time fidelity (ms error squared) — DOMINANT
        constexpr double wJerk  = 0.002; // smoothness (delta-v squared)

        const double totalMs = static_cast<double>(tEnd - tStart);
        const double idealStepMs = totalMs / numSteps;

        // Minimum duration of a single move segment (ms), applied only when
        // hold zones are available (H > 0). Clamped to totalMs so that
        // ultra-short strokes don't make the DP infeasible.
        const double effectiveMinMoveMs = (H > 0 && minMoveSegMs > 0.0)
            ? std::min(minMoveSegMs, totalMs)
            : 0.0;

        // Minimum duration of ANY move segment (unconditional, not tied to H > 0).
        // Prevents the DP from producing ultra-short "micro" segments that the
        // physical actuator cannot execute reliably. Clamped to totalMs.
        const double minSegMs = (minSegmentDurationMs > 0)
            ? std::min(static_cast<double>(minSegmentDurationMs), totalMs)
            : 0.0;

        // -----------------------------------------------------------------
        // Peak smoothness detection
        // -----------------------------------------------------------------
        // If the original trajectory decelerates significantly in the last
        // 100ms before the peak, mark it as a "smooth peak" and cap the
        // speed on the final two segments to encourage gradual
        // deceleration into the direction change.
        bool isSmoothPeak = false;
        int maxEndSpeed = maxSafeSpeed;
        {
            const int checkMs = 66; // ~2 video frames
            if (totalMs > static_cast<double>(checkMs) * 2.0 && maxOriginSpeedMmSec > 1.0)
            {
                const double mmAtEnd      = std::clamp(sampleOriginSecondAt(origin, tEnd), 0.0, 100.0) / 100.0 * mt;
                const double mmAtEndMinus = std::clamp(sampleOriginSecondAt(origin, tEnd - checkMs), 0.0, 100.0) / 100.0 * mt;
                const double lastSegMm    = std::abs(mmAtEnd - mmAtEndMinus);
                const double lastSegSpeed = lastSegMm / (static_cast<double>(checkMs) / 1000.0);
                const double peakDecelFactor = std::min(1.0, lastSegSpeed / maxOriginSpeedMmSec);
                if (peakDecelFactor < 0.6)
                {
                    isSmoothPeak = true;
                    const double endSpeedCap = std::max(vOfSpeed.front(), maxOriginSpeedMmSec * peakDecelFactor * 1.5);
                    for (int s = S - 1; s > 0; s--)
                    {
                        if (vOfSpeed[s] > endSpeedCap)
                            maxEndSpeed = std::min(maxEndSpeed, s - 1);
                        else
                            break;
                    }
                }
            }
        }

        // Gear ladder: limit speed index jumps between consecutive real
        // speed states. Not applied to hold (stop) states: the actuator may
        // stop from and resume at any speed.
        constexpr int maxDeltaS = 3;

        for (int k = 1; k <= numSteps; k++)
        {
            // On the last step, must land exactly on P-1 (grid[P-1] == posEnd)
            const int pNextBegin = (k == numSteps) ? (P - 1) : 0;
            const int pNextEnd   = P;

            for (int pPrev = 0; pPrev < P; pPrev++)
            {
                for (int sPrev = 0; sPrev < ST; sPrev++)
                {
                    for (int curConsec = 0; curConsec <= maxConsecLimit; curConsec++)
                    {
                        const DpNode& cur = dp[k - 1][pPrev][sPrev][curConsec];
                        if (!std::isfinite(cur.cost)) continue;

                        const bool prevIsHold = (sPrev >= S);

                        // Apply a transition candidate: compute the step cost and
                        // relax the target node. Hold states (sNext >= S) carry no
                        // speed-profile / smooth-peak penalty; dv is zero at stop
                        // boundaries (arrive / leave a hold at any speed).
                        auto relax = [&](int pNext, int sNext, double segMs, double dv, int nextConsec)
                        {
                            const double newAccum = cur.accumTime + segMs;

                            // Shape error: evaluate reference at the ACTUAL accumulated
                            // time, not the uniform step grid. This is critical when
                            // hold segments are present: the uniform grid (tk) would
                            // advance by 1 step regardless of whether the device moved
                            // or held, producing a wrong target position.
                            const int tActual = std::clamp(
                                tStart + static_cast<int>(std::round(newAccum)), tStart, tEnd);
                            const double sRefActual = sampleOriginSecondAt(origin, tActual);
                            const double refMmActual = std::clamp(
                                std::clamp(sRefActual, 0.0, 100.0) / 100.0 * mt, mmLo, mmHi);
                            const double shapeErr = gridMm[pNext] - refMmActual;

                            // Time error: only check on the FINAL step. Intermediate
                            // steps (including hold segments where pNext == pPrev)
                            // would get a spurious penalty because targetTimeAtGridPos
                            // is unchanged while newAccum grows. This forced the DP
                            // to avoid intermediate holds and pack time error into the
                            // final step.
                            double timeCost = 0.0;
                            if (k == numSteps)
                            {
                                const double timeErr = newAccum - totalMs;
                                timeCost = wTime * 5.0 * (timeErr * timeErr);
                            }

                            // Speed-profile penalty: kept near-zero. The S-curve
                            // shape is already encoded in targetTimeAtGridPos
                            // (non-uniform time targets per grid position), so a
                            // strong speed penalty only fights the time term and
                            // inflates the accumulated duration.
                            double speedProfileCost = 0.0;
                            double smoothPeakCost = 0.0;
                            double finalHoldCost = 0.0;
                            if (sNext >= S && k == numSteps && penalizeFinalHold)
                            {
                                // A hold as the final segment is a "free lunch"
                                // (near-zero shape/time error under the x5 final-step
                                // weight), so the DP tends to park at the end position.
                                // Penalize it when the reference is still moving at
                                // the end of the stroke. The penalty is calibrated to
                                // the 70 ms end-deviation acceptance threshold: the
                                // DP takes the final hold only when the no-hold final
                                // time error would exceed ~70 ms. Scaling it by the
                                // whole step duration instead (idealStepMs) made the
                                // penalty dominate even legitimate >70 ms corrections
                                // on long slow strokes and blocked the end hold.
                                finalHoldCost = wTime * 5.0 * 70.0 * 70.0;
                            }
                            if (sNext < S)
                            {
                                // Speed-profile penalty: compare the device speed against
                                // the ACTUAL local reference speed over this segment's real
                                // time interval [tPrev, tActual]. This matters most in a
                                // move/hold "staircase": the DP used to over-hold (a longer
                                // pause lowers the instantaneous shape error) and then jump
                                // to a high speed to catch up the time. The local reference
                                // speed stays low (~the original slope), so a large speed
                                // jump is now strongly penalized, while a slow-but-steady
                                // speed 0 segment stays cheap.
                                // The cost is integrated over the segment duration
                                // (w * speedErr^2 * duration) so that one long move and
                                // several short moves cost the same; otherwise the DP
                                // would merge steps to collect fewer per-segment charges.
                                const int tPrev = std::clamp(
                                    tStart + static_cast<int>(std::round(cur.accumTime)), tStart, tEnd);
                                const double sRefPrev = sampleOriginSecondAt(origin, tPrev);
                                const double refMmPrev = std::clamp(
                                    std::clamp(sRefPrev, 0.0, 100.0) / 100.0 * mt, mmLo, mmHi);
                                const double localOriginSpeed = (segMs > 1.0)
                                    ? std::abs(refMmActual - refMmPrev) / (segMs / 1000.0)
                                    : 0.0;

                                const double speedErr = vOfSpeed[sNext] - localOriginSpeed;
                                speedProfileCost =
                                    1.5 * (speedErr * speedErr) * (segMs / 1000.0);

                                // Smooth peak: additional penalty above maxEndSpeed
                                // on the last 2 segments to force gradual decel.
                                if (isSmoothPeak && (k == numSteps || k == numSteps - 1))
                                {
                                    if (sNext > maxEndSpeed)
                                        smoothPeakCost = 10.0 * (sNext - maxEndSpeed) * (sNext - maxEndSpeed);
                                }
                            }

                            const double stepCost =
                                wShape * (shapeErr * shapeErr) +
                                timeCost +
                                wJerk * (dv * dv) +
                                speedProfileCost +
                                smoothPeakCost +
                                finalHoldCost;

                            DpNode& nxt = dp[k][pNext][sNext][nextConsec];
                            if (cur.cost + stepCost < nxt.cost)
                            {
                                nxt.cost = cur.cost + stepCost;
                                nxt.accumTime = newAccum;
                                nxt.prevPosIdx = pPrev;
                                nxt.prevSpeed = sPrev;
                                nxt.prevConsec = curConsec;
                            }
                        };

                        if (prevIsHold)
                        {
                            // Leaving a hold: any real speed is allowed (no gear
                            // ladder), no jerk penalty on the stop boundary.
                            for (int pNext = pNextBegin; pNext < pNextEnd; pNext++)
                            {
                                if (pNext == pPrev) continue; // hold -> hold below
                                // Strict monotonicity for move segments
                                if (directionUp && grid[pNext] <= grid[pPrev]) continue;
                                if (!directionUp && grid[pNext] >= grid[pPrev]) continue;

                                for (int sNext = 0; sNext <= maxSafeSpeed; sNext++)
                                {
                                    const double segMs = calcSegmentTimeMs(
                                        positions, speeds, grid[pPrev], grid[pNext], sNext);
                                    // Consecutive-move constraint (H > 0 only)
                                    if (effectiveMinMoveMs > 0.0 && segMs < effectiveMinMoveMs)
                                        continue;
                                    // Absolute minimum segment duration (unconditional)
                                    if (minSegMs > 0.0 && segMs < minSegMs)
                                        continue;
                                    const int nextConsec = curConsec + 1;
                                    if (nextConsec > maxConsecLimit)
                                        continue;
                                    relax(pNext, sNext, segMs, 0.0, nextConsec);
                                }
                            }
                            // hold -> hold (extend the pause with any variant)
                            if (H > 0 && pPrev >= pNextBegin)
                            {
                                for (int h = 0; h < H; h++)
                                    relax(pPrev, S + h, holdDur[h], 0.0, 0);
                            }
                        }
                        else
                        {
                            // Gear ladder between real speed states
                            const int sMin = std::max(0, sPrev - maxDeltaS);
                            const int sMax = std::min(maxSafeSpeed, sPrev + maxDeltaS);

                            for (int pNext = pNextBegin; pNext < pNextEnd; pNext++)
                            {
                                if (pNext == pPrev)
                                {
                                    // move -> hold (start a pause)
                                    if (H > 0)
                                    {
                                        for (int h = 0; h < H; h++)
                                            relax(pPrev, S + h, holdDur[h], 0.0, 0);
                                    }
                                    continue;
                                }

                                // Strict monotonicity: every move segment must advance
                                // the device position (pNext != pPrev).
                                if (directionUp && grid[pNext] <= grid[pPrev]) continue;
                                if (!directionUp && grid[pNext] >= grid[pPrev]) continue;

                                for (int sNext = sMin; sNext <= sMax; sNext++)
                                {
                                    const double segMs = calcSegmentTimeMs(
                                        positions, speeds, grid[pPrev], grid[pNext], sNext);
                                    // Consecutive-move constraint (H > 0 only)
                                    if (effectiveMinMoveMs > 0.0 && segMs < effectiveMinMoveMs)
                                        continue;
                                    // Absolute minimum segment duration (unconditional)
                                    if (minSegMs > 0.0 && segMs < minSegMs)
                                        continue;
                                    const int nextConsec = curConsec + 1;
                                    if (nextConsec > maxConsecLimit)
                                        continue;
                                    const double dv = (k == 1)
                                        ? 0.0
                                        : (vOfSpeed[sNext] - vOfSpeed[sPrev]);
                                    relax(pNext, sNext, segMs, dv, nextConsec);
                                }
                            }
                        }
                    }
                }
            }
        }

        // Select the best final node at posIdx = P-1 (scan all speed and
        // consecutive-move states)
        int bestFinalSpeed = -1;
        int bestFinalConsec = 0;
        double bestFinalCost = std::numeric_limits<double>::infinity();
        for (int s = 0; s < ST; s++)
        {
            for (int c = 0; c <= maxConsecLimit; c++)
            {
                if (dp[numSteps][P - 1][s][c].cost < bestFinalCost)
                {
                    bestFinalCost = dp[numSteps][P - 1][s][c].cost;
                    bestFinalSpeed = s;
                    bestFinalConsec = c;
                }
            }
        }
        if (bestFinalSpeed < 0) return false;

        // Backtrack to recover the optimal chain
        std::vector<Segment> segs(numSteps);
        int curP = P - 1;
        int curS = bestFinalSpeed;
        int curConsec = bestFinalConsec;
        for (int k = numSteps; k >= 1; k--)
        {
            const DpNode& node = dp[k][curP][curS][curConsec];
            const int prevP = node.prevPosIdx;
            const int prevS = node.prevSpeed;

            segs[k - 1].dev_pos   = grid[curP];
            segs[k - 1].dev_speed = (curS >= S) ? DEVICE_STOP_SPEED : curS;
            segs[k - 1].time_ms = (prevP >= 0)
                ? ((curS >= S)
                    ? holdDur[curS - S]
                    : calcSegmentTimeMs(positions, speeds, grid[prevP], grid[curP], curS))
                : 0.0;

            curP = prevP;
            curS = prevS;
            curConsec = node.prevConsec;
        }

        outSegments = std::move(segs);
        return true;
    }
} // namespace FredorchSplinePlanner

// Restore the windows.h min/max macros that were undef'd above, so that
// code after this include can use bare min()/max() calls again.
#ifdef FSP_PLANNER_RESTORE_MAX
#define max(a,b) (((a) > (b)) ? (a) : (b))
#undef FSP_PLANNER_RESTORE_MAX
#endif
#ifdef FSP_PLANNER_RESTORE_MIN
#define min(a,b) (((a) < (b)) ? (a) : (b))
#undef FSP_PLANNER_RESTORE_MIN
#endif
