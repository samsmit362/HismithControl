// FredorchF21sController.h
//
// Isolated controller for the Fredorch F21S / T8 positional belt actuator,
// driven in Program Mode over BLE via the WinRtBleManager WinRT transport.
//
// Protocol reference: github.com/buttplugio/stpihkal/issues/131
//   GATT layout (base 0000xxxx-0000-1000-8000-00805f9b34fb):
//     Service  : 0xFFB0
//     TX char  : 0xFFB1 (Write / WriteWithoutResponse) — Modbus RTU frames
//     Rx char  : 0xFFB2 (Notify) — telemetry / ACKs
//   Frame = Modbus RTU, unit id 0x01, CRC-16/MODBUS (poly 0xA001, init
//   0xFFFF), CRC appended little-endian (Lo, Hi).
//
// Program Mode registers:
//   0x0064 = mode select: 0=pattern, 1=program, 2=free
//   0x0069 = play/record: 1=play, 0=record/stop
//   0x006A = loop:        1=loop on, 0=loop off
//   0x006B = step block start (5 registers via fn 0x10, or packed single
//            register via fn 0x06)
//
// One-step "trick": write one step (position + speed) then 0x0069=1 to play;
// with loop off the actuator runs exactly that step and stops on its own.
//
// Threading model:
//   - A dedicated worker thread owns all frame emission (so WinRT GATT
//     writes happen off the UI thread, and the ~90ms throttle is enforced
//     by wall-clock time rather than by waiting for GATT Completed
//     delegates).
//   - moveTo() / stop() are thread-safe and non-blocking: they update a
//     last-command-wins CommandSlot (generation counter + pendingStop +
//     pendingMove) under a single mutex and wake the worker.
//   - stop() is high priority: it increments the generation (invalidating
//     any in-flight two-stage moveTo), erases pendingMove, and sets
//     pendingStop. The worker, between the two frames of a moveTo, re-checks
//     the generation so a mid-flight stop() suppresses the play frame and
//     emits a stop frame instead. No self-restart is possible.
//
// All code, logs, comments are in ENGLISH per project spec
// (.roo/rules/agents.md).

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <optional>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <functional>

#include <QString>

#include "WinRtBleManager.h"

class FredorchF21sController
{
public:
    // -----------------------------------------------------------------
    // Move-step descriptor (batch / spline API)
    // -----------------------------------------------------------------
    // One program slot with ALL FIVE movement parameters, named after the
    // F21S register write order (stpihkal #131):
    //   [speed1 -> speedOut] [speed2 -> speedIn]
    //   [pos1   -> posIn]    [pos2   -> posOut]
    //   [repeat               ]
    //
    // All five fields are always sent to the registers as-is (zero is a
    // valid value, it is never replaced by another field).
    // repeat = 1 (default): execute the slot once.
    // repeat = 0: firmware STOP MARKER (slot not executed, program halts).
    struct FredorchMoveSteps
    {
        int pos1   = 0;   // -> positionIn  register
        int speed1 = 0;   // -> speedOut    register
        int pos2   = 0;   // -> positionOut register
        int speed2 = 0;   // -> speedIn     register
        int repeat = 1;   // -> repeat      register (0 = stop marker)

        bool operator==(const FredorchMoveSteps& o) const
        {
            return pos1 == o.pos1 && speed1 == o.speed1
                && pos2 == o.pos2 && speed2 == o.speed2
                && repeat == o.repeat;
        }
    };

    /// Sentinel: marks a slot as "erase / no-op" — all zeros including
    /// repeat=0 (firmware stop marker).
    static constexpr FredorchMoveSteps FREDORCH_EMPTY_SLOT = {0, 0, 0, 0, 0};

    // -----------------------------------------------------------------
    // Configuration
    // -----------------------------------------------------------------
    struct Config
    {
        uint64_t deviceAddress = 0;       // BLE MAC address (for connect)
        std::string deviceName = "F21S";  // human-readable name (diagnostics)
        int throttleMs = 90;              // min gap between move commands (ms)
        // true  = 5-register step block (fn 0x10, 19 bytes) — the only step
        //         encoding documented in stpihkal #131; default.
        // false = packed single-register step (fn 0x06, 8 bytes) — undocumented,
        //         NOT recommended (only register 0x6B is written, so the
        //         position registers 0x6D/0x6E are left stale).
        bool useStepBlock = true;
        // Timeout (ms) for the blocking per-frame GATT completion wait.
        // Every frame is sent via WriteWithoutResponse and we wait for the
        // completion delegate, so a following frame (step -> play) is never
        // canceled mid-flight by LATEST-WINS coalescing.
        int frameTimeoutMs = 300;
        int connectTimeoutMs = 8000;      // GATT handshake budget (ms)
        // Motor-settle window (ms) inserted after the Play OFF frame before
        // the batch 0x10 write lands. Gives the MCU firmware time to fully
        // halt the rocker arm and unlock the program-memory window.
        // Bumped 50 -> 150 ms (2026-11-26): the F21S MCU can still be
        // decelerating when the next Play ON lands and will silently ignore
        // it (observed: device stops and does not resume until the next
        // button press even with travel remaining). 150 ms covers the
        // physical stop from high speeds.
        int stopSettleMs = 150;
    };

    explicit FredorchF21sController(WinRtBleManager* bleManager,
                                    Config config = Config{});
    ~FredorchF21sController();

    // Non-copyable, non-movable (owns a worker thread).
    FredorchF21sController(const FredorchF21sController&) = delete;
    FredorchF21sController& operator=(const FredorchF21sController&) = delete;
    FredorchF21sController(FredorchF21sController&&) = delete;
    FredorchF21sController& operator=(FredorchF21sController&&) = delete;

    // -----------------------------------------------------------------
    // Lifecycle
    // -----------------------------------------------------------------
    // Connect: GATT handshake (FFB0 -> FFB1) + Program Mode init sequence
    //   (0x0064=1, 0x006A=0, 0x0069=0). Starts the worker thread.
    //   Uses the deviceAddress from the constructor Config.
    //   Returns true on success.
    bool connect();

    // Connect to a specific BLE MAC address (overrides the Config address
    // for this session only). Same behavior as connect() but lets the
    // caller address the device at call time.
    bool connectWithAddress(uint64_t deviceAddress);

    // Disconnect: send a stop frame, flush the worker, tear down the GATT
    //   link (releasing the radio for Intiface Central).
    void disconnect();

    bool isConnected() const { return m_connected.load(std::memory_order_acquire); }

    // Diagnostic detail from the last failed operation (thread-safe).
    QString lastError() const;

    // -----------------------------------------------------------------
    // BLE link-loss watchdog (driven by the worker keep-alive pings).
    // True once the worker observes consecutive failed keep-alive pings
    // while a program is looping AND playing — the physical BLE radio has
    // dropped even though the explicit disconnect() path was never taken
    // (m_connected is only cleared by an explicit disconnect, never by a
    // raw radio loss). Read by the run loop to trigger error + reconnect.
    // -----------------------------------------------------------------
    bool isLinkLost() const { return m_linkLost.load(std::memory_order_acquire); }
    // Clear the watchdog (call after a successful (re)connect).
    void clearLinkLost()
    {
        m_linkLost.store(false, std::memory_order_release);
        m_linkLostStreak.store(0, std::memory_order_release);
    }

    // -----------------------------------------------------------------
    // Batch retry-failure flag (driven by the worker echo verification).
    // True once a batch slot's single retransmit also failed to get its
    // echo (critical BLE delivery failure). moveTo() rejects with false
    // while this is set, so the caller fires error_msg. Cleared on
    // (re)connect so a fresh session starts clean.
    // -----------------------------------------------------------------
    bool isBatchRetryFailed() const { return m_batchRetryFailed.load(std::memory_order_acquire); }
    void clearBatchRetryFailed() { m_batchRetryFailed.store(false, std::memory_order_release); }

    // -----------------------------------------------------------------
    // Per-type command echo-confirmation status (thread-safe read).
    // Set by the worker thread after processing a LOOP or PLAY command.
    // gen == 0 means "no command of this type has been processed yet".
    // -----------------------------------------------------------------
    struct CmdResult
    {
        uint64_t gen = 0;       // generation of the command that produced this result
        bool confirmed = true;  // true = echo received (or fast path), false = echo lost
    };

    CmdResult lastLoopCmdResult() const;
    CmdResult lastPlayCmdResult() const;

    // -----------------------------------------------------------------
    // Control API (thread-safe, non-blocking)
    // -----------------------------------------------------------------
    // Permute the actuator to targetPos at the given speed (single-step form).
    //   targetPos: 0..150 (quantized to the 16-value grid 0,10,...,150)
    //   speed:     0..14  (clamped; 0 = slowest)
    //   Delegates to moveTo({{targetPos, speed, targetPos, speed}},
    //   /*slotOffset=*/0, /*loop=*/false).
    //   Latest-wins: if called faster than the throttle, only the freshest
    //   command is sent. Returns true if the command was queued.
    bool moveTo(int targetPos, int speed);

    // Permute the actuator along a sequence of FredorchMoveSteps slots —
    // the "spline" / batch form. Slot i of the batch is written to program
    // slot (slotOffset + i) at register 0x006B + (slotOffset + i) * 6 with
    // [speed1->speedOut] [speed2->speedIn] [pos1->posIn] [pos2->posOut]
    // [repeat].
    //
    // This function writes ONLY the slot registers (0x10 frames). It NEVER
    // touches the Play (0x0069) or Loop (0x006A) registers — use play() /
    // pause() / loopOn() / loopOff() for explicit state transitions:
    //   startProgramMode();
    //   moveTo(0, first10Steps);   // slots only
    //   loopOn();                  // Loop register ON
    //   play();                    // Play register ON
    //   moveTo(0, next2Steps);     // live-rewrite while looping
    //   stop();
    //
    // The firmware cannot accept slot writes while the device is playing
    // with Loop OFF (program memory is locked). In that single case the
    // worker sends a Play OFF + settle before the slot frames and leaves
    // the device paused (Play OFF). Every other case (Loop ON + playing,
    // or simply not playing) writes the slots directly with no side
    // effects on the Play / Loop state.
    //   steps:      any number >= 1; slotOffset + steps.size() <= 10.
    //   slotOffset: 0..9 — first slot index to program (0 = full (re)start).
    //   repeat:     per-slot repeat count (set on each FredorchMoveSteps).
    //               Default 1 = execute once. 0 = firmware STOP MARKER
    //               (slot not executed, program halts there).
    //   Latest-wins: a newer call overwrites any pending batch.
    bool moveTo(const std::vector<FredorchMoveSteps>& steps);
    bool moveTo(const std::vector<FredorchMoveSteps>& steps, int slotOffset);

    // Stop motion (high priority, bypasses throttling).
    //   Emits a zero step + 0x0069=0, then 0x0064=0 to return control to
    //   the RF remote (Pattern mode). Invalidates any pending / in-flight
    //   moveTo. Returns true if the stop was queued.
    bool stop();

    // Play: send a single Play ON frame (0x0069=1) to start the programmed
    // sequence. After moveTo() has written the slots, call loopOn() and/or
    // play() explicitly to start the motion.
    // Thread-safe, non-blocking (queued on the worker thread).
    // Returns true if the command was queued.
    bool play();

    // Pause a running program with a single Play OFF write (0x0069=0).
    // Meant to be called while Play + Loop are ON: stops the motion and
    // leaves the device in record/stop state WITHOUT returning it to
    // Pattern mode and without invalidating the programmed slots
    // (unlike stop(), which also sends a zero step + mode switch).
    // Thread-safe, non-blocking (queued on the worker thread).
    bool pause();

    // Set the Loop register ON (0x006A=1) with a single write, without
    // touching the Play register or the step slots.
    // Thread-safe, non-blocking (queued on the worker thread).
    bool loopOn();

    // Set the Loop register OFF (0x006A=0) with a single write, without
    // touching the Play register or the step slots.
    // Thread-safe, non-blocking (queued on the worker thread).
    bool loopOff();

    // Start looping between two positions at the given speed (Intiface-style).
    //   posA: start position 0..150 (quantized)
    //   posB: end position 0..150 (quantized)
    //   speed: 0..14 (clamped; 0 = slowest)
    // Sends: Loop ON (0x6A=1), step block (posA->posB), Play (0x69=1).
    // The device then continuously oscillates A<->B.
    // Thread-safe, non-blocking (queued on the worker thread).
    bool startLoopRange(int posA, int posB, int speed);

    // Explicitly re-enter Program Mode (single frame: 0x0064 = 1).
    // stop() and disconnect() return the device to Pattern mode
    // (0x0064 = 0, RF-remote control), so call this before the next
    // moveTo() batch when the device is in Pattern mode:
    //   startProgramMode();
    //   moveTo(steps);
    //   loopOn();
    //   play();
    //   moveTo(nextSteps);   // live rewrite
    //   stop();
    // Thread-safe, non-blocking (queued on the worker thread).
    bool startProgramMode();

    // -----------------------------------------------------------------
    // Free Mode (direct real-time position control, no speed control)
    //
    // Protocol (stpihkal #131):
    //   Free mode init : 01 06 00 64 00 02 [CRC]   (0x0064 = 2)
    //   Move to pos    : 01 06 00 A7 XX YY [CRC]   (XX YY = position,
    //                 big-endian 16-bit; valid 0..150, sent as-is)
    //
    // Unlike Program Mode, Free Mode has NO per-move speed register: the
    // actuator moves to each requested position at its own firmware-fixed
    // speed. This is the only way to change position in real time at a
    // high rate (~30 positions/sec at low machine speed) without having to
    // know the previous position to derive the speed.
    // -----------------------------------------------------------------
    // Explicitly enter Free Mode (single frame: 0x0064 = 2). Call this
    // before moveToInFreeMode() when the device is in Pattern / Program
    // mode. Thread-safe, non-blocking (queued on the worker thread).
    bool startFreeMode();

    // Send a sequence of absolute positions in Free Mode, one 8-byte
    // Modbus "Write Single Register" frame per position (register 0x00A7):
    //   01 06 00 A7 [posHi] [posLo] [CRCLo] [CRCHi]
    // The whole sequence is queued on the worker thread and emitted
    // sequentially, pausing `pauseMs` between consecutive position frames
    // (default 50 ms). On top of that, every frame is followed by the
    // 30 ms inter-packet settle inside sendFrameInternal() so no packet is
    // lost before the radio flushes. Positions are sent as-is (0..150).
    //
    // Note: a newer moveToInFreeMode() / startFreeMode() / stop() call
    // cancels the still-pending tail of a previous sequence (latest-wins).
    // Thread-safe, non-blocking. Returns true if the sequence was queued.
    bool moveToInFreeMode(const std::vector<int>& positions, int pauseMs = 50);

    // Raw frame send (for tests / advanced use). Bypasses the worker and
    // throttle; dispatches directly to the BLE transport.
    bool sendFrame(const std::vector<uint8_t>& frame);

    // -----------------------------------------------------------------
    // Read the Play/Stop state register (0x0069) — Modbus fn 0x03.
    //
    // Request : 01 03 00 69 00 01 [CRC_LO] [CRC_HI]  (8 bytes)
    // Response (via FFB2 notify): 01 03 02 [ValHi] [ValLo] [CRC_LO] [CRC_HI]
    //   ValHi == 0x00 && ValLo == 0x01  -> Play ON (motor is playing)
    //   ValHi == 0x00 && ValLo == 0x00  -> Play OFF (motor stopped)
    //
    // This is a BLOCKING call: it sends the read request, then waits up to
    // `timeoutMs` for the 7-byte Modbus response to arrive via the FFB2
    // notify callback. Returns true if a valid response was received.
    // `stateOut` receives the decoded register value (1 = Play, 0 = Stop).
    // Thread-safe. Also used from the worker thread as a BLE keep-alive
    // while a looping program plays (blocks for at most `timeoutMs`).
    //
    // Intended use: manual verification / test that the YXLinksSPP BLE
    // bridge is out of power-save and the link is alive.
    // -----------------------------------------------------------------
    bool readPlayState(uint16_t* stateOut, int timeoutMs = 500);

    // -----------------------------------------------------------------
    // readRegister — generic blocking Modbus fn 0x03 read of a single
    // holding register.
    //
    // Same mechanism as readPlayState() but parameterised by register
    // address. Used for functional verification after init (e.g. read
    // back 0x0064 to confirm the device entered Program mode).
    // Returns true if a valid CRC-checked response was received;
    // *valueOut receives the register value.
    // -----------------------------------------------------------------
    bool readRegister(uint16_t regAddr, uint16_t* valueOut, int timeoutMs = 500);

    // -----------------------------------------------------------------
    // waitForBleNotifications — multi-read STABILITY probe that ensures the
    // FFB2 notification pipeline is STABLY active before proceeding with
    // move / play commands.
    //
    // Root cause: after a BLE warm-reconnect (disconnect → reconnect), the
    // YXlinksSPP bridge's notification delivery pipeline enters a REPEATING
    // silence/burst cycle lasting ~18 s total (two consecutive silent windows
    // of ~10 s and ~7 s, separated by a short burst of accumulated
    // notifications). A single probe read can "succeed" by matching a stale
    // notification from a burst, yet the pipeline immediately re-enters its
    // next silent window.
    //
    // Fix: send multiple Modbus fn 0x03 probe reads of register 0x0069 (Play
    // State) at 1 s intervals. Each probe must respond in < 500 ms. Only when
    // 3 CONSECUTIVE probes all respond quickly do we declare the pipeline
    // stable.
    //
    // Blocking call: waits up to `timeoutMs` (default 25 s, covers the ~18 s
    // unstable period with margin). Returns true if the pipeline is stable.
    // Thread-safe.
    // -----------------------------------------------------------------
    bool waitForBleNotifications(int timeoutMs = 25000);

    // -----------------------------------------------------------------
    // waitForPendingEchoes — blocking wait until all dispatched write
    // frames have received their echo (m_unconfirmed becomes empty).
    //
    // The worker thread processes echoes on every wake (Phase A of
    // unifiedSendAndConfirm with an empty frame list). This function
    // polls from the CALLING thread (UI / funscript) with a 5 ms tick,
    // so it does NOT block the worker.
    //
    // Returns:
    //   true  — all frames confirmed (m_unconfirmed empty)
    //   false — timeout, OR a critical failure occurred (m_batchRetryFailed),
    //           OR the worker is shutting down (m_shutdown).
    //
    // Default timeout 5000 ms is sufficient: each frame has a 2000 ms
    // global deadline; a 14-frame batch worst-case ~40*13+2000 = 2520 ms.
    // -----------------------------------------------------------------
    bool waitForPendingEchoes(int timeoutMs = 5000);

    // -----------------------------------------------------------------
    // readRegisters — blocking Modbus fn 0x03 read of `count` consecutive
    // holding registers starting at `regAddr`.
    //
    // Request : 01 03 [RegHi] [RegLo] [CntHi] [CntLo] [CRC_LO] [CRC_HI]
    // Response: 01 03 [2*count] [2*count bytes of register data] [CRC_LO] [CRC_HI]
    //
    // IMPORTANT (BLE MTU safety): keep `count` <= 8. A response for 16
    // registers is 37 bytes, which the YXLinksSPP bridge may split into
    // two FFB2 notify packets (or truncate at the ATT MTU). 8 registers
    // yields a 21-byte response that fits a single notify.
    //
    // Returns true if a valid CRC-checked response was received;
    // `valuesOut` is resized to `count` and filled. Blocking (pumps the
    // Qt event loop while waiting, same mechanism as readRegister).
    // -----------------------------------------------------------------
    bool readRegisters(uint16_t regAddr, uint16_t count,
                       std::vector<uint16_t>* valuesOut, int timeoutMs = 500);

    // -----------------------------------------------------------------
    // readSlot — read back the raw contents of one program-memory slot.
    //
    // Program slot `slotIndex` (0..9) lives at register 0x006B + slotIndex*6
    // and holds 5 consecutive registers in write order:
    //   [0] speedOut, [1] speedIn, [2] posIn, [3] posOut, [4] repeat
    //
    // This is a blocking fn 0x03 read of 5 registers (15-byte response,
    // fits a single FFB2 notify). It exposes exactly what the firmware
    // currently holds for that slot, so the caller can inspect why an
    // EMPTY_SLOT write produced an unexpected move (a stale, non-empty
    // value that was never actually overwritten).
    //
    // Returns true if a valid CRC-checked response was received; on
    // success `valuesOut` is resized to 5 and filled. Blocking (pumps the
    // Qt event loop while waiting, same mechanism as readRegisters).
    // -----------------------------------------------------------------
    bool readSlot(int slotIndex, std::vector<uint16_t>* valuesOut, int timeoutMs = 500);

    // -----------------------------------------------------------------
    // diagnoseStepIndexRegisters — diagnostic register scan (SAFE MODE).
    //
    // History: a multi-register (x8) read of 0x0000 made the F21S Modbus
    // stack hang and require a power cycle, so this scan now follows four
    // hard safety rules:
    //   1. Single-register reads only (count = 1) via readRegister().
    //   2. Only the narrow, already-proven safe address list inside the
    //      working area 0x0064..0x00A6: 0x0065, 0x0066, 0x0067, 0x0068,
    //      0x0070. Nothing below 0x0064 or above 0x0070 is touched.
    //   3. Immediate abort on the first error/timeout — the remaining
    //      requests are NOT sent once one register misbehaves.
    //   4. 35 ms pause between requests so the UART never saturates.
    //
    // Logs one compact snapshot line:
    //   [DIAG] snapshot (X ms): 0x0065=... 0x0066=... ...
    // To identify the live step index, run the scan a few times while the
    // program loops: the register whose value tracks 0->1->2...->9 in step
    // with the slot transitions is the currentStepIndex.
    //
    // Blocking (5 requests, ~0.5-1 s worst case). Intended to be called
    // from the UI thread via the "Get Registers Data" button.
    // -----------------------------------------------------------------
    void diagnoseStepIndexRegisters();

    // -----------------------------------------------------------------
    // Static Modbus helpers
    // -----------------------------------------------------------------
    // CRC-16/MODBUS (poly 0xA001, init 0xFFFF, reflected).
    static uint16_t modbusCrc16(const uint8_t* data, size_t len);

    // Build a Modbus RTU "Write Single Register" (fn 0x06) frame:
    //   01 06 [RegHi] [RegLo] [ValHi] [ValLo] [CRCLo] [CRCHi]  (8 bytes)
    static std::vector<uint8_t> buildWriteSingleRegister(uint16_t regAddr,
                                                         uint16_t value);

    // Build a Modbus RTU "Write Multiple Registers" (fn 0x10) step block:
    //   01 10 [regHi] [regLo] 00 05 0A [speedOut] [speedIn] [posIn] [posOut]
    //   [repeat] [CRCLo] [CRCHi]  (19 bytes)
    // startReg defaults to 0x006B (the first program slot); multi-step
    // batches address slot i at 0x006B + i * 6.
    static std::vector<uint8_t> buildStepBlock(uint8_t speedOut,
                                               uint8_t speedIn,
                                               uint16_t posIn,
                                               uint16_t posOut,
                                               uint16_t repeat,
                                               uint16_t startReg = 0x006B);

    // Build the sequence of fn 0x10 (Write Multiple Registers) frames that
    // program a multi-step spline into the F21S program-memory slots:
    //   step i is written to program slot (slotOffset + i) at register
    //   0x006B + (slotOffset + i) * 6.
    // Each frame carries all four slot parameters in register write order:
    //   [speed1->speedOut] [speed2->speedIn] [pos1->posIn] [pos2->posOut]
    // (repeat is taken from each step's own `repeat` field).
    // Play/Loop are NOT part of these frames; the worker sends them as
    // separate 0x06 frames (or skips them in live-rewrite mode).
    static std::vector<std::vector<uint8_t>> buildBatchStepTableFrame(
        const std::vector<FredorchMoveSteps>& steps, int slotOffset = 0);

    // -----------------------------------------------------------------
    // Quantization helpers (public for testing)
    // -----------------------------------------------------------------
    // Snap a position to the 16-value grid (0, 10, 20, ..., 150), clamped
    // to [0, 150].
    static int quantizePosition(int pos);

    // Clamp a speed to [0, 14] (0 = slowest move, NOT zero speed).
    static int clampSpeed(int speed);

private:
    // Thread-safe command slot. Guarded by m_mtx.
    // pendingCommands is a FIFO queue of pipeline commands: the worker drains
    // it in the exact order the API calls were made, so frames reach the
    // device in the order requested by the caller (e.g. moveTo -> loopOff
    // -> play sends the slot writes BEFORE the loop/play registers).
    struct CommandSlot
    {
        // One queued pipeline command (FIFO order, drained in user call order).
        enum class PipelineCmd : uint8_t
        {
            Batch,   // moveTo(): write slot registers (uses steps + slotOffset)
            Play,    // play():   Play ON  (0x0069=1)
            Pause,   // pause():  Play OFF (0x0069=0)
            Loop,    // loopOn()/loopOff(): Loop register (uses value 0/1)
        };

        struct PendingCommand
        {
            PipelineCmd type;
            // Batch only:
            std::vector<FredorchMoveSteps> steps;
            int  slotOffset = 0;
            // Loop only:
            int  value = 0;
        };

        std::mutex mtx;
        std::condition_variable cv;
        uint64_t generation = 0;                  // bumped on every enqueue and stop()
        bool pendingStop = false;                 // high-priority stop request
        bool pendingDisconnectStop = false;       // full stop sequence for disconnect()
        bool pendingInit = false;                 // send the Program Mode init sequence
        bool pendingProgramMode = false;          // explicit 0x0064=1 (re-enter Program Mode)
        std::deque<PendingCommand> pendingCommands;  // FIFO pipeline queue (user order)
        bool pendingLoopRange = false;            // startLoopRange is queued
        int loopPosA = 0;                         // start position for loop range
        int loopPosB = 0;                         // end position for loop range
        int loopSpeed = 5;                        // speed for loop range
        bool pendingFreeMode = false;             // explicit 0x0064=2 (enter Free Mode)
        std::optional<std::vector<int>> pendingFreePositions;  // Free Mode position queue
        int freePauseMs = 50;                     // inter-position pause for the queue
        uint64_t freeSeqGen = 0;                  // per-sequence generation (latest-wins)
    };

    WinRtBleManager* m_bleManager = nullptr;
    Config m_config;
    // FFB2 notify response capture (used by readPlayState()).
    // The raw-notify callback registered in connect() stores every payload
    // in m_lastNotifyBytes and bumps m_notifySeq. readPlayState() then
    // polls for a new valid Modbus read reply.
    std::vector<uint8_t> m_lastNotifyBytes;   // guarded by m_playStateMtx
    std::atomic<uint64_t> m_notifySeq { 0 };
    // Ring buffer of recent FFB2 notify payloads for batch echo matching.
    // Each entry stores the seq number and raw data. Capped at 64 entries.
    // Guarded by m_playStateMtx.
    struct NotifyEntry { uint64_t seq; std::vector<uint8_t> data; };
    std::deque<NotifyEntry> m_notifyHistory;
    static constexpr size_t kNotifyHistoryCap = 64;
    // Diagnostic: total FFB2 notifications received this session (all function codes).
    // Used to distinguish "FFB2 never fires" from "FFB2 fires only for reads".
    std::atomic<uint64_t> m_notifyTotal { 0 };
    // Diagnostic: count of notifications with fn 0x03 (read responses) observed.
    std::atomic<uint64_t> m_notifyReadCount { 0 };

    // Adaptive echo verification (session-scoped, worker + notify thread):
    // the F21S YXLinksSPP bridge does NOT mirror accepted writes on the FFB2
    // notify channel (observed: zero echoes on every session), so the
    // blocking echo wait in sendFrameInternal would add ~320ms per frame for
    // no information. It is DISABLED by default and armed for the session
    // only if a genuine Modbus write echo (fn 0x06 / 0x10) is observed on
    // FFB2 — at that point the wait becomes a real delivery check.
    std::atomic<bool> m_echoVerifyEnabled { false };

    std::atomic<bool> m_connected { false };
    std::atomic<bool> m_shutdown { false };

    // BLE link-loss watchdog counters (worker thread only). m_linkLostStreak
    // counts consecutive failed keep-alive pings while in Program Mode; once
    // it reaches the threshold the worker flips m_linkLost (and clears
    // m_connected). Cleared by clearLinkLost() on a successful (re)connect.
    std::atomic<bool> m_linkLost { false };
    std::atomic<int>  m_linkLostStreak { 0 };

    // Play/loop state tracking (worker thread only) — drives the
    // ping-pong live-rewrite optimization: when both are true, a new
    // moveTo() rewrites slots on the fly without Play OFF / Play ON.
    std::atomic<bool> m_playing { false };
    std::atomic<bool> m_lastLoopOn { false };
    // Monotonic ms (steady_clock) of the last frame that left the radio,
    // shared between the worker thread AND the UI thread. Drives the BLE
    // keep-alive: while a looping program plays the device emits no traffic,
    // and the BLE bridge drops into power-save after ~1s of silence.
    // noteTx() is fired centrally from logFrame(), so EVERY frame — worker
    // writes, keep-alive pings and UI-thread reads (readPlayState /
    // readRegister / readRegisters) — refreshes the idle timer in exactly
    // one place. The ping can therefore only fire after 1 s of true silence.
    mutable std::atomic<int64_t> m_lastTxMs { 0 };

    // Steady-clock now, in milliseconds (monotonic, overflow-safe for
    // practical runtimes).
    static int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // Record that a frame just left the radio. const + mutable: called from
    // the const logFrame() hook. Safe from any thread.
    void noteTx() const { m_lastTxMs.store(nowMs(), std::memory_order_release); }
    // Milliseconds elapsed since the last TX (0 if never sent).
    int64_t idleMsSinceTx() const
    {
        const int64_t last = m_lastTxMs.load(std::memory_order_acquire);
        return (last == 0) ? 0 : (nowMs() - last);
    }

    mutable std::mutex m_lastErrorMtx;
    std::string m_lastError;

    mutable std::mutex m_playStateMtx;

    CommandSlot m_slot;
    std::thread m_workerThread;
    std::mutex m_threadMtx;   // guards start/stop of m_workerThread

    // Per-frame echo-confirmation state (worker thread only, guarded by
    // m_slot.mtx). Each entry represents a frame that was sent but whose
    // echo has not yet been received. The worker's confirm phase scans
    // m_notifyHistory on each adaptive wake to detect echoes or timeouts.
    struct UnconfirmedFrame
    {
        std::vector<uint8_t> frame;         // frame bytes (used for retransmit)
        std::vector<uint8_t> expectedEcho;  // expected echo bytes (empty = no echo)
        uint16_t regAddress;                // target register (ledger key, 0 = none)
        int64_t  sentAtMs;                  // nowMs() of the LAST send attempt
        int64_t  firstSentAtMs;             // nowMs() of the FIRST send (global deadline)
        int      retryCount;                // 0=initial, 1=first retry, 2=second retry
    };
    std::deque<UnconfirmedFrame> m_unconfirmed;

    // Set by the worker when a batch slot's single retransmit also fails to
    // receive its echo (critical BLE delivery failure). moveTo() checks this
    // at entry and returns false so the caller fires error_msg via the
    // existing if (!fredorch_moveTo) path. Cleared on (re)connect.
    std::atomic<bool>     m_batchRetryFailed       { false };

    // Per-type command echo-confirmation status (worker thread writes,
    // any thread reads). Set after the worker processes a LOOP or PLAY
    // command via sendFrameInternal. gen==0 means "never processed".
    std::atomic<uint64_t> m_lastLoopCmdGen         { 0 };
    std::atomic<bool>     m_lastLoopCmdConfirmed   { true };
    std::atomic<uint64_t> m_lastPlayCmdGen         { 0 };
    std::atomic<bool>     m_lastPlayCmdConfirmed   { true };

    // -----------------------------------------------------------------
    // Cross-batch per-register write-ack ledger.
    // Key:   Modbus register address of the last write frame
    //        (step slot 0x10 start register, e.g. 0x006B + slot*stride,
    //        or a single-register 0x06 address).
    // Value: expected echo bytes of that (still unconfirmed) write.
    //
    // The ping-pong pattern rewrites the SAME slot offsets round after
    // round (0, 5, 0, 5...), so a new batch can legitimately target the
    // very registers of a previous batch. A NON-retry write to a register
    // that still has an entry here is a critical error: it means the
    // previous batch's confirmation (initial attempt OR its retransmit)
    // has objectively not been received — the batch sets
    // m_batchRetryFailed, stops the device and returns false so the
    // caller fires error_msg.
    //
    // A matching echo removes the entry. Echoes of the initial attempt
    // and of the retransmit are byte-identical (same frame -> same
    // echo), so ANY match counts as confirmation.
    //
    // Touched only by the worker thread (unifiedSendAndConfirm); the
    // notify callback never sees it, so no lock is required beyond the
    // single-writer invariant. Reset on
    // (re)connect.
    std::map<uint16_t, std::vector<uint8_t>> m_slotAckLedger;

    // Monotonic completion token for the Program Mode init sequence.
    // Bumped by the worker thread after sendInitSequence() returns.
    // connectWithAddress() snapshots it before queueing pendingInit and
    // waits until it advances — this guarantees the init frames have been
    // dispatched (and their GATT completion reported) BEFORE the queued
    // write failure count is evaluated. Without this, the in-flight
    // counter can read 0 while the worker has not even picked up the
    // pendingInit flag yet (false "verified" on a cold connect).
    std::atomic<uint64_t> m_initSeqDone { 0 };

    // Monotonic completion token for the disconnect stop sequence.
    // Bumped by the worker thread after the full stop (play-off + loop-off
    // + zero slots + mode-off) is echo-confirmed. disconnect() snapshots
    // this before enqueuing pendingDisconnectStop and waits until it
    // advances, guaranteeing all stop frames are confirmed before the
    // worker thread is joined and the BLE link is torn down.
    std::atomic<uint64_t> m_disconnectStopDone { 0 };

    void startWorker();
    void stopWorker();
    void workerLoop();

    void sendInitSequence();
    std::vector<uint8_t> buildStopFrame() const;
    std::vector<uint8_t> buildPlayFrame() const;
    std::vector<uint8_t> buildStepFrame(int pos, int speed) const;

    bool sendFrameInternal(const std::vector<uint8_t>& frame);
    // Blocking frame dispatch with Modbus echo verification (UI thread safe):
    // sendRawFrameAndWait pumps Qt events so the FFB2 notify callback can
    // fire during the wait, then we poll m_notifySeq for the verbatim echo.
    // Retries up to maxAttempts times; returns true only on echo match.
    bool sendFrameBlockingWithEcho(const std::vector<uint8_t>& frame,
                                   int maxAttempts = 3);
    // Queued frame dispatch with Modbus echo verification (UI-thread safe).
    // Uses sendRawFrameQueued (WriteValueWithoutResponse — no COM apartment
    // dependency for completion) + Qt event pump to deliver FFB2 notify
    // callbacks + polls m_notifySeq for the verbatim echo. Retries until
    // echo confirmed or globalTimeoutMs is exhausted.
    bool sendFrameQueuedWithEcho(const std::vector<uint8_t>& frame,
                                 int globalTimeoutMs = 10000);
    // Unified send + async-confirm phase (worker thread only, called with
    // m_slot.mtx UNLOCKED — it takes m_playStateMtx itself when scanning
    // m_notifyHistory).
    //
    // Drives TWO queues in a single loop so that retransmissions are never
    // deferred to the end of a batch:
    //   * `frames`          — the NEW frames for this iteration (normal queue)
    //   * a priority queue   — frames pulled from m_unconfirmed whose echo
    //     window (ECHO_LOSS_TIMEOUT_MS) has expired and which still have
    //     retries left (retransmits).
    //
    // Each iteration first re-scans m_notifyHistory for echoes of every
    // unconfirmed frame and moves timed-out frames into the priority queue.
    // It then transmits at most one frame per pass — a PRIORITY retransmit if
    // one is pending, otherwise the next new frame — always spaced by
    // INTER_FRAME_GAP_MS from the last actual radio write (m_lastTxMs). The
    // loop runs until both the new and priority queues are empty; at that
    // point any frames still inside their echo window are left in
    // m_unconfirmed and confirmed on a LATER worker wake (the worker loop
    // sleeps via unconfirmedWaitTimeout() exactly until the earliest
    // unconfirmed echo expires, and its cv predicate wakes it immediately on
    // any new command). This keeps the method from ever blocking the worker
    // (e.g. masking a STOP / INIT / new batch).
    //
    // Returns true on success; returns false if a critical delivery failure
    // occurred (a hard BLE write failure, a 2000 ms global deadline exceeded,
    // or all retransmits exhausted) — in that case the method has already set
    // m_batchRetryFailed and called stop().
    bool unifiedSendAndConfirm(std::vector<std::vector<uint8_t>> frames);
    // Adaptive sleep timeout for the worker's cv.wait_for: 200 ms idle default,
    // or the time until the oldest unconfirmed frame's echo window expires.
    std::chrono::milliseconds unconfirmedWaitTimeout() const;
    // Consume (find-and-erase) the NEWEST entry in m_notifyHistory that
    // matches `expected` (prefix match). Caller MUST hold m_playStateMtx.
    // Returns true if a match was found and erased.
    bool consumeEcho(const std::vector<uint8_t>& expected);
    // Remove ALL entries in m_notifyHistory whose Modbus register address
    // (bytes[2..3]) equals `reg`. Caller MUST hold m_playStateMtx.
    // Called before dispatching a new write to that register to eliminate
    // stale echoes from prior retransmits.
    void purgeEchoesForReg(uint16_t reg);
    static std::string describeFrame(const std::vector<uint8_t>& frame);
    void logFrame(const std::vector<uint8_t>& frame) const;
    void setLastError(const std::string& s);
};
