// FredorchF21sController.cpp
//
// Implementation of the Fredorch F21S / T8 Program Mode controller.
//
// All code, logs, comments are in ENGLISH per project spec
// (.roo/rules/agents.md).

// Must be defined BEFORE any header that pulls in <windows.h>
// (ThreadAffinity.h and possibly Qt): otherwise min/max become macros
// and std::max / std::min usage in this file fails to compile.
#define NOMINMAX

#include "FredorchF21sController.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <map>
#include <sstream>

#include <QDebug>
#include <QString>
#include <QCoreApplication>

#include "ThreadAffinity.h"

// ---------------------------------------------------------------------------
// Modbus RTU register constants (Program Mode)
// ---------------------------------------------------------------------------
namespace
{
    constexpr uint16_t REG_MODE_SELECT  = 0x0064;  // 0=pattern, 1=program, 2=free
    constexpr uint16_t REG_PLAY_RECORD  = 0x0069;  // 1=play, 0=record/stop
    constexpr uint16_t REG_LOOP         = 0x006A;  // 1=loop on, 0=loop off
    constexpr uint16_t REG_STEP_BLOCK   = 0x006B;  // step block start (5 regs)
    constexpr uint16_t REG_SPEED        = 0x0066;  // speed adjust (Pattern mode)
    constexpr uint16_t REG_RANGE        = 0x0067;  // range adjust (Pattern mode)
    constexpr uint16_t REG_PATTERN      = 0x0068;  // pattern select (Pattern mode)
    // Free Mode absolute-position move register (stpihkal #131):
    //   01 06 00 A7 XX YY [CRC]  (XX YY = position, 0..225, no speed control)
    constexpr uint16_t REG_FREE_MOVE    = 0x00A7;  // move to position (Free mode)
    // Register stride between consecutive multi-step program slots.
    // Probe log:
    //   stride +5  (0x006B, 0x0070, ...) — FAILED on HW: 0x0070 is a
    //              service/state register; overwriting it caused wild fast
    //              out-and-back repeats.
    //   stride +6  (0x006B, 0x0071, ...) — CONFIRMED ON HW (2026-11-23):
    //              2-step and 10-step splines run cleanly; 0x0070 stays
    //              untouched as the service separator register.
    constexpr int STEP_SLOT_STRIDE      = 6;
    // All-zero terminator slot (repeat = 0) after the last step.
    // Still DISABLED: with Loop ON the firmware cycles slots forever,
    // so the ping-pong scheme needs no terminator at all.
    constexpr bool STEP_TERMINATOR_ON   = false;
    // Maximum number of program slots reachable over BLE (HW-verified:
    // up to 10 slots at a time). slotOffset must satisfy
    // slotOffset + steps.size() <= MAX_STEP_SLOTS.
    constexpr int  MAX_STEP_SLOTS       = 10;

    // Minimum spacing between pipelined batch frames to match the ~30 ms BLE connection interval
    // and prevent UART RX buffer overrun / Modbus RTU frame merging (19 bytes @ 9600 baud + t3.5 ≈ 24 ms).
    constexpr int INTER_FRAME_GAP_MS    = 40;

    // How long after a frame leaves the queue before its missing echo is
    // declared a loss (triggers priority retransmit). Echoes arrive ~50 ms
    // after the frame; 120 ms tolerates link jitter while still firing
    // during the send of the next 2-3 frames.
    constexpr int ECHO_LOSS_TIMEOUT_MS  = 120;

    // BLE link-loss watchdog: how many CONSECUTIVE failed keep-alive pings
    // (while a program is looping AND playing) before the worker declares the
    // physical radio lost. Each ping cycle runs once per second (the keep-
    // alive only fires after >= 1000 ms of channel silence), so N=3 means the
    // link has been dead for ~3 s — enough to rule out a single dropped
    // connection interval, short enough to keep the re-detection prompt.
    constexpr int LINK_LOST_PING_THRESHOLD    = 3;
    // Settle window after dispatching the ping before polling the queued-write
    // hard-failure counter (gives the WinRT Completed callback time to run on
    // the idle UI event loop).
    constexpr int LINK_LOST_SETTLE_MS         = 250;
}

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------
FredorchF21sController::FredorchF21sController(WinRtBleManager* bleManager,
                                                Config config)
    : m_bleManager(bleManager)
    , m_config(config)
{
}

FredorchF21sController::~FredorchF21sController()
{
    disconnect();
}

// ---------------------------------------------------------------------------
// describeFrame — human-readable one-line description of a Modbus RTU frame
// ---------------------------------------------------------------------------
namespace
{
    std::string regHex(uint16_t v)
    {
        std::ostringstream o;
        o << "0x" << std::uppercase << std::hex
          << std::setw(4) << std::setfill('0') << v;
        return o.str();
    }
}

std::string FredorchF21sController::describeFrame(const std::vector<uint8_t>& frame)
{
    if (frame.size() < 2)
    {
        return "UNKNOWN frame";
    }
    const uint8_t fn = frame[1];

    if (fn == 0x06 && frame.size() >= 6)
    {
        const uint16_t reg = (static_cast<uint16_t>(frame[2]) << 8) | frame[3];
        const uint16_t val = (static_cast<uint16_t>(frame[4]) << 8) | frame[5];
        switch (reg)
        {
            case 0x0064:
                return "Write reg @0x0064 = " + std::to_string(val)
                     + (val == 1 ? " (PROGRAM)"
                         : val == 2 ? " (FREE)" : " (PATTERN/RF-remote)");
            case 0x0069:
                return "Write reg @0x0069 = " + std::to_string(val)
                     + (val ? " (PLAY ON)" : " (STOP)");
            case 0x006A:
                return "Write reg @0x006A = " + std::to_string(val) + (val ? " (Loop ON)" : " (Loop OFF)");
            case 0x00A7:
                return "Write reg @0x00A7 = " + std::to_string(val) + " (Free Mode: Move to position)";
            default:
                return "Write reg " + regHex(reg) + " = " + std::to_string(val);
        }
    }

    if (fn == 0x10 && frame.size() >= 19)
    {
        const uint16_t reg = (static_cast<uint16_t>(frame[2]) << 8) | frame[3];
        const uint16_t qty = (static_cast<uint16_t>(frame[4]) << 8) | frame[5];
        std::ostringstream d;
        d << "Write " << qty << " regs @" << regHex(reg);
        if (reg >= 0x006B && ((reg - 0x006B) % STEP_SLOT_STRIDE == 0))
        {
            const int slot = (reg - 0x006B) / STEP_SLOT_STRIDE;
            const uint16_t spdOut = (static_cast<uint16_t>(frame[7]) << 8)  | frame[8];
            const uint16_t spdIn  = (static_cast<uint16_t>(frame[9]) << 8)  | frame[10];
            const uint16_t posIn  = (static_cast<uint16_t>(frame[11]) << 8) | frame[12];
            const uint16_t posOut = (static_cast<uint16_t>(frame[13]) << 8) | frame[14];
            const uint16_t rep    = (static_cast<uint16_t>(frame[15]) << 8) | frame[16];
            d << " — step slot " << slot
              << ": speed1=" << spdOut << ", pos1=" << posIn
              << ", speed2=" << spdIn << ", pos2=" << posOut
              << ", repeat=" << rep
              << (rep == 0 ? " (STOP MARKER)" : "");
        }
        return d.str();
    }

    if (fn == 0x03 && frame.size() >= 6)
    {
        // fn 0x03 is a Modbus READ REQUEST — sent to the device over a
        // BLE TX write, hence the log line reads:
        //   [BLE WRITE] ... SEND read request (fn 0x03): ...
        const uint16_t reg = (static_cast<uint16_t>(frame[2]) << 8) | frame[3];
        if (reg == 0x0069)
        {
            return "SEND read request (fn 0x03): Play/Record state (0x0069)";
        }
        return "SEND read request (fn 0x03): reg " + regHex(reg);
    }

    return "fn " + regHex(fn);
}

// ---------------------------------------------------------------------------
// logFrame — log one frame: "[BLE WRITE] Fredorch: <description> (hex=...)"
// ---------------------------------------------------------------------------
void FredorchF21sController::logFrame(const std::vector<uint8_t>& frame) const
{
    // Single choke point for TX accounting: logFrame() is called immediately
    // after every successful sendRawFrameQueued() in this class (worker
    // writes, keep-alive pings, UI-thread register reads, batch pipelines).
    // Marking the frame here keeps the BLE keep-alive idle timer in sync for
    // ALL traffic, and stamps the inter-TX gap clock at the real write
    // completion instant.
    noteTx();
    std::ostringstream hex;
    for (size_t i = 0; i < frame.size(); ++i)
    {
        if (i > 0) hex << ' ';
        hex.width(2);
        hex.fill('0');
        hex << std::uppercase << std::hex << static_cast<int>(frame[i]);
    }
    qDebug().noquote() << "[BLE WRITE] Fredorch:"
                       << describeFrame(frame)
                       << "(hex=" << hex.str() << ")";
}

// ---------------------------------------------------------------------------
// lastError
// ---------------------------------------------------------------------------
QString FredorchF21sController::lastError() const
{
    std::lock_guard l(m_lastErrorMtx);
    return QString::fromStdString(m_lastError);
}

void FredorchF21sController::setLastError(const std::string& s)
{
    std::lock_guard l(m_lastErrorMtx);
    m_lastError = s;
}

// ---------------------------------------------------------------------------
// connect
// ---------------------------------------------------------------------------
bool FredorchF21sController::connect()
{
    return connectWithAddress(m_config.deviceAddress);
}

bool FredorchF21sController::connectWithAddress(uint64_t deviceAddress)
{
    if (!m_bleManager)
    {
        setLastError("bleManager is null");
        return false;
    }
    if (deviceAddress == 0)
    {
        setLastError("deviceAddress is 0");
        return false;
    }

    // Idempotent: disconnect first if already connected.
    if (m_connected.load())
    {
        disconnect();
    }

    // Step 1: GATT handshake (binds FFB1 TX, subscribes FFB2 notify).
    bool ok = m_bleManager->connectToFredorch(deviceAddress,
                                              m_config.connectTimeoutMs);
    if (!ok)
    {
        std::string msg = "connectToFredorch failed: "
            + m_bleManager->lastHandshakeError().toStdString();
        setLastError(msg);
        qWarning().noquote() << "FredorchF21sController::connect:" << msg;
        return false;
    }

    m_connected.store(true, std::memory_order_release);
    // Clear any stale critical-failure flag from a previous session so a fresh
    // connect starts clean and moveTo() accepts new batches.
    m_batchRetryFailed.store(false, std::memory_order_release);

    // Reset per-session diagnostic counters.
    m_notifyTotal.store(0, std::memory_order_relaxed);
    m_notifyReadCount.store(0, std::memory_order_relaxed);
    m_notifySeq.store(0, std::memory_order_relaxed);
    m_echoVerifyEnabled.store(false, std::memory_order_relaxed);
    {
        std::lock_guard l(m_playStateMtx);
        m_lastNotifyBytes.clear();
        m_notifyHistory.clear();
        // Fresh session: no unconfirmed writes from a previous link.
        m_slotAckLedger.clear();
    }

    // Step 1b: Register the raw-notify callback so readPlayState() can
    // capture Modbus responses from the FFB2 notify characteristic.
    m_bleManager->setRawNotifyCallback(
        [this](const uint8_t* data, size_t len) {
            const uint64_t seq = m_notifySeq.load(std::memory_order_relaxed) + 1;
            {
                std::lock_guard l(m_playStateMtx);
                m_lastNotifyBytes.assign(data, data + len);
                m_notifyHistory.push_back({seq, std::vector<uint8_t>(data, data + len)});
                while (m_notifyHistory.size() > kNotifyHistoryCap)
                    m_notifyHistory.pop_front();
            }
            m_notifySeq.store(seq, std::memory_order_release);
            m_notifyTotal.fetch_add(1, std::memory_order_relaxed);
            // Diagnostic: count read responses (fn 0x03) separately
            if (len >= 2 && data[0] == 0x01 && data[1] == 0x03)
            {
                m_notifyReadCount.fetch_add(1, std::memory_order_relaxed);
            }
            // Adaptive echo detection: if the firmware/bridge mirrors an
            // accepted write on FFB2 (fn 0x06 -> full 8-byte echo,
            // fn 0x10 -> 6-byte header echo), arm the blocking echo
            // verification for the whole session. On the current
            // YXLinksSPP firmware no echoes arrive at all, so this stays
            // disabled and sendFrameInternal stays fire-and-forget (fast).
            if (!m_echoVerifyEnabled.load(std::memory_order_acquire)
                && len >= 8
                && data[0] == 0x01
                && (data[1] == 0x06 || data[1] == 0x10))
            {
                m_echoVerifyEnabled.store(true, std::memory_order_release);
                qDebug() << "Fredorch FFB2: write echo detected — "
                             "enabling echo verification for this session";
            }
        });

    // Step 2: Start the worker thread, then run the Program Mode init
    //   sequence with DELIVERY VERIFICATION. A HARD write failure
    //   (AsyncStatus == Error, or Completed with GattStatus != Success)
    //   means the frame was not delivered, so the init sequence is
    //   re-run (up to 3 attempts).
    //   NOTE: AsyncStatus == Canceled alone is NOT treated as a real
    //   failure. The WinRT driver frequently reports Canceled for
    //   WriteValueWithoutResponse ops right after a cold GATT connect
    //   even when the payload already reached the radio (observed in
    //   execution.log: the device responds to frames reported as
    //   Canceled, and all 4 init frames of a session may be reported
    //   Canceled while the device works fine). Such sessions were
    //   previously "almost always connected", so Canceled-only
    //   outcomes degrade to a warning and the connection is accepted.
    //   A lost mode=Program frame leaves the F21S in Pattern mode
    //   while m_connected is true, and every subsequent moveTo() is
    //   silently ignored — the "connect succeeded but Move To Forward
    //   is dead" bug — which is what the hard-failure retry protects
    //   against.

    // Bridge wake-up: the YXlinksSPP BLE->UART bridge chip enters
    // power-save after the link drops. On a fresh GATT connect it takes
    // ~2-5 seconds before it starts forwarding UART data to the MCU.
    // Instead of a static sleep (which wastes time on fresh boots and
    // is too short for reconnects), we send an active "ping" read of
    // register 0x0064. This frame traverses the BLE->UART path and
    // wakes the bridge. If the bridge is already awake (fresh boot),
    // the response arrives in ~50 ms. If it's sleeping, the read will
    // time out after 5 s but by then the bridge has woken up and the
    // subsequent init sequence will succeed on the first attempt.
    {
        // Small settle for the GATT connection to fully stabilize.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        uint16_t warmupVal = 0xFFFF;
        const bool warmupOk = readRegister(REG_MODE_SELECT, &warmupVal, 5000);
        if (warmupOk)
        {
            qDebug().noquote() << "FredorchF21sController::connect: bridge warm-up "
                                  "read OK — mode=" << warmupVal
                                  << "(bridge was already awake or woke quickly)";
        }
        else
        {
            qWarning().noquote() << "FredorchF21sController::connect: bridge warm-up "
                                    "read timed out (5000 ms) — bridge was in power-save, "
                                    "should be awake now for the init sequence";
        }
    }
    startWorker();

    const int maxInitAttempts = 3;
    bool initVerified = false;
    for (int attempt = 1; attempt <= maxInitAttempts && !initVerified; ++attempt)
    {
        m_bleManager->resetQueuedWriteFailureCount();
        const uint64_t initDoneBefore = m_initSeqDone.load(std::memory_order_acquire);
        {
            std::lock_guard l(m_slot.mtx);
            m_slot.pendingInit = true;
        }
        m_slot.cv.notify_one();

        // 1. Wait until the worker has FINISHED dispatching this init pass
        //    (m_initSeqDone advanced past the snapshot). Without this, the
        //    in-flight counter below can read 0 while the worker has not
        //    even picked up the pendingInit flag yet — a false "verified".
        const auto doneDeadline = std::chrono::steady_clock::now()
                                 + std::chrono::milliseconds(2000);
        while (m_initSeqDone.load(std::memory_order_acquire) <= initDoneBefore
               && std::chrono::steady_clock::now() < doneDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // 2. Wait until all queued writes of this attempt have reported
        //    their GATT completion (in-flight counter back to 0). The
        //    Completed delegates update the failure counter BEFORE the
        //    in-flight counter is decremented, so once the counter reads
        //    0 the failure count is final for this attempt.
        const auto flushDeadline = std::chrono::steady_clock::now()
                                  + std::chrono::milliseconds(1000);
        while (m_bleManager->inFlightWriteCount() > 0
               && std::chrono::steady_clock::now() < flushDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        const int failures = m_bleManager->queuedWriteFailureCount();
        const int hardFailures = m_bleManager->queuedWriteHardFailureCount();

        // 3. Functional verification: read back register 0x0064 (mode select)
        //    to confirm the device actually entered Program mode. This catches
        //    the case where a Canceled write report corresponds to a genuinely
        //    lost frame (the device stays in Pattern mode and ignores moveTo).
        //    A readback timeout is also treated as "unconfirmed" -> re-run init.
        uint16_t modeVal = 0xFFFF;
        const bool readbackOk = readRegister(REG_MODE_SELECT, &modeVal, 3000);

        if (readbackOk && modeVal == 1)
        {
            initVerified = true;
            if (hardFailures > 0)
            {
                qWarning().noquote() << "FredorchF21sController::connect: init "
                                        "attempt" << attempt << "/" << maxInitAttempts
                                        << "— " << hardFailures
                                        << " hard failure(s) but readback confirms "
                                           "Program mode — accepting connection";
            }
            else if (failures > 0)
            {
                qWarning().noquote() << "FredorchF21sController::connect: init "
                                        "attempt" << attempt << "/" << maxInitAttempts
                                        << "— " << failures
                                        << " Canceled write report(s), readback "
                                           "confirms Program mode — accepting";
            }
            else if (attempt > 1)
            {
                qDebug().noquote() << "FredorchF21sController::connect: init "
                                      "sequence verified on attempt" << attempt
                                      << "/" << maxInitAttempts
                                      << "(readback mode=1)";
            }
        }
        else if (readbackOk)
        {
            // Readback succeeded but mode != 1: the mode=Program frame
            // was genuinely lost. Re-run the init sequence.
            qWarning().noquote() << "FredorchF21sController::connect: init "
                                    "attempt" << attempt << "/" << maxInitAttempts
                                    << "— readback shows mode=" << modeVal
                                    << "(expected 1) — init frame lost,"
                                    << (attempt < maxInitAttempts
                                           ? QString("re-running init")
                                           : QString("giving up"));
        }
        else
        {
            // Readback timed out: cannot confirm the device state.
            // Be conservative: re-run the init (writing 0x0064=1 again is
            // idempotent, so no harm if the mode was already correct).
            qWarning().noquote() << "FredorchF21sController::connect: init "
                                    "attempt" << attempt << "/" << maxInitAttempts
                                    << "— readback timeout (mode unknown),"
                                    << (attempt < maxInitAttempts
                                           ? QString("re-running init for safety")
                                           : QString("accepting (last resort)"));
            // On the LAST attempt, accept with a warning rather than
            // failing the connection entirely (the mode MAY be correct;
            // the read just didn't come back).
            if (attempt >= maxInitAttempts)
            {
                initVerified = true;
            }
        }
    }

    if (!initVerified)
    {
        // Do not report a half-working link: the device mode is unknown,
        // so treat this as a connection failure and tear everything down.
        // Snapshot the counters BEFORE disconnect() (which resets them).
        const int failures = m_bleManager->queuedWriteFailureCount();
        const int hardFailures = m_bleManager->queuedWriteHardFailureCount();
        m_connected.store(false, std::memory_order_release);
        disconnect();
        setLastError("Program Mode init not verified after "
                     + std::to_string(maxInitAttempts)
                     + " attempts (hard write failures: "
                     + std::to_string(hardFailures)
                     + ", total non-OK: " + std::to_string(failures)
                     + ") — the BLE link may be unstable");
        qWarning().noquote() << "FredorchF21sController::connect: FAILED —"
                             << lastError().toStdString();
        return false;
    }

    // Step 3: Fixed post-init settle. Covers the internal UART transfer
    //   of the 4 init frames + MCU Modbus parsing + firmware state
    //   machine entering Program Mode. Empirically required for the
    //   first moveTo to be accepted on a cold connect.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    const bool echoOn = m_echoVerifyEnabled.load(std::memory_order_acquire);
    // A fresh, verified link — reset the loss watchdog so a previous
    // loss (or a prior session's streak) does not immediately re-trigger.
    clearLinkLost();
    qDebug().noquote() << "FredorchF21sController::connect: SUCCESS"
                        << "(device:" << QString::fromStdString(m_config.deviceName)
                        << ", address: 0x" << QString::number(deviceAddress, 16)
                        << "| FFB2 diag: total="
                        << m_notifyTotal.load(std::memory_order_relaxed)
                        << "read(0x03)="
                        << m_notifyReadCount.load(std::memory_order_relaxed)
                        << "echoVerify=" << (echoOn ? "ON" : "OFF");
    return true;
}

// ---------------------------------------------------------------------------
// disconnect
// ---------------------------------------------------------------------------
void FredorchF21sController::disconnect()
{
    // Snapshot the loop state BEFORE anything else: if the device was
    // actively looping+playing, the stop frames MUST reach it, otherwise
    // the motor keeps running after the link teardown.
    const bool loopPlay =
        m_playing.load(std::memory_order_acquire)
        && m_lastLoopOn.load(std::memory_order_acquire);

    // -----------------------------------------------------------------
    // 1. Ask the WORKER to execute the full stop sequence.
    //
    // The worker is the sole consumer of m_notifyHistory (echo matching)
    // and the sole sender of frames, so running the stop sequence inside
    // it eliminates the former dual-consumer race where the UI thread's
    // sendFrameQueuedWithEcho stole echoes from the worker's in-flight
    // pipeline frames (and vice versa). The worker builds
    // (play-off + loop-off + zero all 10 step slots + mode-off), dispatches
    // it via unifiedSendAndConfirm() and drains m_unconfirmed until every
    // frame is echo-confirmed, then bumps m_disconnectStopDone.
    //
    // waitForTxGap() inside the pipeline already honors the 40 ms
    // inter-frame gap from the worker's own last frame (m_lastTxMs), so
    // the stop sequence is serialized after any in-flight worker frames.
    // -----------------------------------------------------------------
    if (m_bleManager && m_bleManager->isConnected())
    {
        const uint64_t doneBefore = m_disconnectStopDone.load(std::memory_order_acquire);
        {
            std::lock_guard l(m_slot.mtx);
            m_slot.pendingDisconnectStop = true;
            m_slot.generation++;
        }
        m_slot.cv.notify_one();

        // Wait for the worker to finish the full stop sequence. Bounded:
        // each unconfirmed frame dies at the 2000 ms global deadline inside
        // unifiedSendAndConfirm (14 frames worst-case < 3 s); the 5 s cap
        // below is a hard safety net against a stuck worker.
        const auto stopDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        while (m_disconnectStopDone.load(std::memory_order_acquire) <= doneBefore
               && std::chrono::steady_clock::now() < stopDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        if (m_disconnectStopDone.load(std::memory_order_acquire) <= doneBefore)
        {
            qWarning().noquote() << "FredorchF21sController::disconnect: worker stop"
                                 << "sequence timed out (5000ms)";
        }
    }
    else
    {
        // BLE link was already closed before this call.
        if (loopPlay)
        {
            m_linkLost.store(true, std::memory_order_release);
            m_connected.store(false, std::memory_order_release);
            qWarning().noquote() << "FredorchF21sController::disconnect: STOP NOT DELIVERED"
                                 << "(BLE link already closed while loop+play was active)"
                                 << " — device may still be moving";
        }
    }

    // -----------------------------------------------------------------
    // 2. Stop the worker (all stop frames are now confirmed or timed out).
    // -----------------------------------------------------------------
    stopWorker();

    // Clear play/loop state so the next session starts from a known state.
    m_playing.store(false);
    m_lastLoopOn.store(false);

    // -----------------------------------------------------------------
    // 3. Tear down the GATT link.
    // -----------------------------------------------------------------
    if (m_bleManager)
    {
        m_bleManager->disconnectDevice();
    }

    m_connected.store(false, std::memory_order_release);

    // Log final diagnostic summary for this session.
    const bool echoWasOn = m_echoVerifyEnabled.load(std::memory_order_acquire);
    qDebug().noquote() << "FredorchF21sController::disconnect: session summary"
                       << "| FFB2 total notifications:"
                       << m_notifyTotal.load(std::memory_order_relaxed)
                       << "| read (0x03) responses:"
                       << m_notifyReadCount.load(std::memory_order_relaxed)
                       << "| echoVerify was" << (echoWasOn ? "ON" : "OFF");

    // Clear the raw-notify callback so the BLE manager doesn't call
    // into a half-destroyed controller.
    if (m_bleManager)
    {
        m_bleManager->setRawNotifyCallback(nullptr);
    }

    qDebug() << "FredorchF21sController::disconnect: done";
}

// ---------------------------------------------------------------------------
// Worker thread lifecycle
// ---------------------------------------------------------------------------
void FredorchF21sController::startWorker()
{
    std::lock_guard l(m_threadMtx);

    if (m_workerThread.joinable())
    {
        m_workerThread.join();
    }

    m_shutdown.store(false, std::memory_order_release);
    m_workerThread = std::thread(&FredorchF21sController::workerLoop, this);
}

void FredorchF21sController::stopWorker()
{
    std::lock_guard l(m_threadMtx);

    m_shutdown.store(true, std::memory_order_release);
    m_slot.cv.notify_one();

    if (m_workerThread.joinable())
    {
        m_workerThread.join();
    }
}

// ---------------------------------------------------------------------------
// Worker loop
//
// The worker thread is the sole consumer of the CommandSlot. It:
//   1. Waits for a command (pendingStop / pendingMove / pendingInit).
//   2. Processes the highest-priority command:
//      - pendingStop  -> send 0x0069=0 (stop)
//      - pendingMove  -> send step frame, re-check generation, send play frame
//      - pendingInit  -> send the Program Mode init sequence
//   3. Throttles move commands to >= throttleMs apart.
//
// Race protection:
//   - stop() increments generation, erases pendingMove, sets pendingStop.
//   - Between the step frame and the play frame of a moveTo, the worker
//     re-checks generation. If a stop() landed in between, the play frame
//     is suppressed and a stop frame is sent instead.
// ---------------------------------------------------------------------------
void FredorchF21sController::workerLoop()
{
    // Pin this BLE worker thread to its own P-core (slot 4) so that WinRT
    // GATT write bursts (moveTo batches during funscript playback) do not
    // steal CPU time from ThreadedCapture::capture_loop (slot 2) and cause
    // frame-drop jitter. Idempotent; a no-op when pinning is disabled or
    // the slot is out of range (a SKIPPED line is then logged).
    ::ThreadAffinity::pinCurrentThread(/*slot=*/4, ::ThreadAffinity::kTagFredorchWorker);

    std::unique_lock<std::mutex> lock(m_slot.mtx);

    while (!m_shutdown.load(std::memory_order_acquire))
    {
        // Wait for any pending command or shutdown signal.
        m_slot.cv.wait_for(lock, unconfirmedWaitTimeout(), [this] {
            return m_shutdown.load(std::memory_order_acquire)
                || m_slot.pendingDisconnectStop
                || m_slot.pendingStop
                || !m_slot.pendingCommands.empty()
                || m_slot.pendingInit
                || m_slot.pendingProgramMode
                || m_slot.pendingFreeMode
                || m_slot.pendingFreePositions.has_value()
                || m_slot.pendingLoopRange;
        });

        if (m_shutdown.load(std::memory_order_acquire))
        {
            break;
        }

        // -----------------------------------------------------------------
        // Async echo confirm phase (runs on every worker wake, before
        // processing new commands). Matches newly-arrived echoes and
        // retransmits frames whose echo window has expired. It is non-blocking:
        // it dispatches any due retransmits and returns as soon as there is
        // nothing left to transmit, so that STOP / INIT (below) are processed
        // without delay. Frames still inside their echo window are confirmed
        // on a later worker wake (the loop sleeps via unconfirmedWaitTimeout()
        // until the earliest echo expires). On a critical failure
        // unifiedSendAndConfirm() has already set m_batchRetryFailed and
        // called stop().
        // -----------------------------------------------------------------
        if (!m_unconfirmed.empty())
        {
            lock.unlock();
            (void)unifiedSendAndConfirm({});
            lock.lock();
        }

        // -----------------------------------------------------------------
        // Priority 0: DISCONNECT STOP (full stop sequence, executed by the
        // worker so that it is the SOLE consumer of m_notifyHistory while
        // the frames are in flight — no UI-thread dual consumer, no race).
        //
        // disconnect() (UI thread) sets this flag and waits on
        // m_disconnectStopDone. The worker builds the complete stop
        // sequence (play-off + loop-off + zero all 10 step slots + mode-off),
        // dispatches it through the unified pipeline and drains m_unconfirmed
        // until every frame is echo-confirmed (or the global per-frame
        // deadline fires, in which case unifiedSendAndConfirm declares the
        // failure critical). Only after that does it bump m_disconnectStopDone
        // so the UI can safely join the worker and tear down the GATT link.
        // -----------------------------------------------------------------
        if (m_slot.pendingDisconnectStop)
        {
            m_slot.pendingDisconnectStop = false;
            const uint64_t gen = m_slot.generation;

            // Snapshot the loop state BEFORE the stop frames: if the device
            // was actively looping+playing, the stop frames MUST reach it.
            const bool loopPlay =
                m_playing.load(std::memory_order_acquire)
                && m_lastLoopOn.load(std::memory_order_acquire);

            lock.unlock();

            // Build the full stop sequence in priority order: stop the motor
            // FAST, then clean up program memory and return to RF remote.
            std::vector<std::vector<uint8_t>> stopFrames;
            stopFrames.push_back(buildStopFrame());                        // 1. Play OFF
            stopFrames.push_back(buildWriteSingleRegister(REG_LOOP, 0x0000)); // 2. Loop OFF
            std::vector<FredorchMoveSteps> emptySteps(10, FREDORCH_EMPTY_SLOT);
            for (auto& zf : buildBatchStepTableFrame(emptySteps, 0))       // 3. Zero slots
                stopFrames.push_back(std::move(zf));
            stopFrames.push_back(buildWriteSingleRegister(REG_MODE_SELECT, 0x0000)); // 4. Mode OFF

            qDebug().noquote() << "Fredorch worker: disconnect stop sequence — dispatching"
                               << stopFrames.size() << "frames (gen=" << gen << ")";

            // Dispatch all frames through the unified pipeline (the same code
            // path the worker uses for the funscript pipeline — single
            // consumer, waitForTxGap(), echo matching, retransmit, late-echo
            // re-check). waitForTxGap() inside honors the 40 ms inter-frame
            // gap from the worker's own last frame (m_lastTxMs).
            const bool dispatchOk = unifiedSendAndConfirm(std::move(stopFrames));

            // Drain: keep running the unified pipeline with an empty frame
            // list until every dispatched frame is echo-confirmed (m_unconfirmed
            // empty) or a global per-frame deadline declares a critical
            // failure. Bounded: each unconfirmed frame dies at the 2000 ms
            // global deadline, so 14 frames worst-case < 3 s; the 5 s cap
            // below is a hard safety net.
            const auto drainDeadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
            while (std::chrono::steady_clock::now() < drainDeadline)
            {
                bool confirmedAll = false;
                {
                    std::lock_guard l(m_playStateMtx);
                    confirmedAll = m_unconfirmed.empty();
                }
                if (confirmedAll || m_batchRetryFailed.load(std::memory_order_acquire))
                    break;
                (void)unifiedSendAndConfirm({});
            }

            // The motor is now halted (or the link is lost) — clear the
            // play/loop state so the next session starts from a known state.
            m_playing.store(false);
            m_lastLoopOn.store(false);

            if (loopPlay && m_batchRetryFailed.load(std::memory_order_acquire))
            {
                // At least one stop frame did not reach the device while it
                // was looping+playing — it cannot be considered stopped.
                // Raise the link-lost flag so the caller can alarm the user.
                m_linkLost.store(true, std::memory_order_release);
                m_connected.store(false, std::memory_order_release);
                qWarning().noquote() << "Fredorch worker: DISCONNECT STOP NOT DELIVERED"
                                     << "(gen=" << gen << ", loop+play was active)"
                                     << " — device may still be moving";
            }
            else
            {
                qDebug().noquote() << "Fredorch worker: disconnect stop sequence"
                                   << (dispatchOk ? "echo-confirmed" : "sent")
                                   << "(gen=" << gen << ")";
            }

            // Signal the UI thread: the full stop is done (confirmed or
            // critical), it may now join us and tear down the link.
            m_disconnectStopDone.fetch_add(1, std::memory_order_release);

            lock.lock();
            continue;
        }

        // -----------------------------------------------------------------
        // Priority 1: STOP (high priority, not throttled)
        // -----------------------------------------------------------------
        if (m_slot.pendingStop)
        {
            m_slot.pendingStop = false;
            const uint64_t gen = m_slot.generation;

            // Snapshot the loop state BEFORE the stop frames: if the device
            // was actively looping+playing, the stop frames MUST reach it.
            const bool loopPlay =
                m_playing.load(std::memory_order_acquire)
                && m_lastLoopOn.load(std::memory_order_acquire);

            lock.unlock();

            // Stop strategy (matches buttplug handle_output_oscillate_cmd speed=0):
            //   1. Replace the step block with a no-op (speed=0, pos=0, pos=0).
            //      In PLAY+LOOP mode the device replays this step forever, so
            //      a zero-speed/zero-distance step effectively halts the motor.
            //   2. Play OFF (0x69=0) as a backup.
            auto zeroStepFrame = buildStepBlock(0, 0, 0, 0, 1);
            const bool zeroOk = sendFrameInternal(zeroStepFrame);
            auto stopFrame = buildStopFrame();
            const bool stopOk = sendFrameInternal(stopFrame);
            // 3. Return control to the RF remote: select Pattern mode
            //    (0x0064 = 0). The device now listens to the RF remote
            //    until the next moveTo re-enters Program Mode.
            auto modeFrame = buildWriteSingleRegister(REG_MODE_SELECT, 0x0000);
            const bool modeOk = sendFrameInternal(modeFrame);

            if (loopPlay && !(zeroOk && stopOk && modeOk))
            {
                // At least one stop frame did not reach the device while it
                // was looping+playing — it cannot be considered stopped.
                // Raise the link-lost flag so the run loop can alarm the
                // user and try to re-connect and stop it again.
                m_linkLost.store(true, std::memory_order_release);
                m_connected.store(false, std::memory_order_release);
                qWarning().noquote() << "Fredorch worker: STOP NOT DELIVERED (gen=" << gen
                                     << ", loop+play was active; zeroOk="
                                     << (zeroOk ? "yes" : "NO")
                                     << " stopOk=" << (stopOk ? "yes" : "NO")
                                     << " modeOk=" << (modeOk ? "yes" : "NO")
                                     << ") — device may still be moving";
            }

            // The motor is now halted — clear the play/loop state so the
            // next moveTo writes the slots directly.
            m_playing.store(false);
            m_lastLoopOn.store(false);
            qDebug().noquote() << "Fredorch worker: STOP (zeroStep + playOff) sent (gen="
                               << gen << ")";

            lock.lock();
            continue;
        }

        // NOTE: PAUSE / LOOP / PLAY single-frame commands are now handled
        // in the unified pipeline section below (unifiedSendAndConfirm).

        // -----------------------------------------------------------------
        // Priority 2: INIT (Program Mode init sequence, not throttled)
        // -----------------------------------------------------------------
        if (m_slot.pendingInit)
        {
            m_slot.pendingInit = false;
            lock.unlock();

            sendInitSequence();

            lock.lock();
            continue;
        }

        // -----------------------------------------------------------------
        // Priority 2a: EXPLICIT PROGRAM MODE (single frame 0x0064=1)
        //   Called by the user via startProgramMode() before the first
        //   moveTo() after a stop()/disconnect() that returned the device
        //   to Pattern mode (RF remote). Not auto-sent by moveTo.
        // -----------------------------------------------------------------
        if (m_slot.pendingProgramMode)
        {
            m_slot.pendingProgramMode = false;
            lock.unlock();

            auto modeFrame = buildWriteSingleRegister(REG_MODE_SELECT, 0x0001);
            const bool ok = sendFrameInternal(modeFrame);
            qDebug().noquote() << "Fredorch worker: Program Mode ON (0x0064=1), ok="
                               << (ok ? "yes" : "NO");

            lock.lock();
            continue;
        }

        // -----------------------------------------------------------------
        // Priority 2a: FREE MODE (direct real-time position control)
        //   pendingFreeMode    -> single frame 0x0064 = 2 (enter Free Mode).
        //   pendingFreePositions -> N frames 01 06 00 A7 [posHi] [posLo] [CRC],
        //                          one per requested absolute position, with
        //                          `freePauseMs` between consecutive frames.
        //   sendFrameInternal() enforces the 30 ms inter-packet settle inside
        //   the BLE transport on every frame, so no packet is lost.
        // -----------------------------------------------------------------
        if (m_slot.pendingFreeMode)
        {
            m_slot.pendingFreeMode = false;
            lock.unlock();

            auto freeModeFrame = buildWriteSingleRegister(REG_MODE_SELECT, 0x0002);
            const bool ok = sendFrameInternal(freeModeFrame);
            qDebug().noquote() << "Fredorch worker: Free Mode ON (0x0064=2), ok="
                               << (ok ? "yes" : "NO");

            lock.lock();
            continue;
        }

        if (m_slot.pendingFreePositions.has_value())
        {
            auto positions = std::move(*m_slot.pendingFreePositions);
            const int pauseMs = std::max(0, m_slot.freePauseMs);
            const uint64_t seqGen  = m_slot.freeSeqGen;
            const uint64_t cmdGen  = m_slot.generation;
            m_slot.pendingFreePositions.reset();
            m_slot.freePauseMs = 50;
            lock.unlock();

            using clock_steady = std::chrono::steady_clock;
            // sendStart: when the current (or previous) sendFrameInternal call
            // began. Used to make pauseMs a minimum *period* between consecutive
            // sends: the extra sleep before each frame is pauseMs minus the time
            // already spent in the previous send (BLE queueing + 30 ms settle).
            clock_steady::time_point sendStart = clock_steady::now();

            for (size_t i = 0; i < positions.size(); ++i)
            {
                // A newer command (stop / new free sequence / mode change)
                // cancels the still-pending tail of this sequence.
                bool aborted = false;
                {
                    std::lock_guard l(m_slot.mtx);
                    aborted = m_shutdown.load(std::memory_order_acquire)
                            || m_slot.pendingStop
                            || m_slot.freeSeqGen != seqGen
                            || m_slot.generation != cmdGen;
                }
                if (aborted)
                {
                    qDebug().noquote() << "Fredorch worker: Free Mode sequence"
                                       << "ABORTED at position"
                                       << (static_cast<int>(i) + 1)
                                       << "/" << positions.size();
                    break;
                }

                // Free Mode "move to position" frame (register 0x00A7).
                // It seems there’s a reaction only to numbers close to:
                // 15, 30, 45, 60 or 0x10, 0x20, 0x30, 0x40 ...
                // at the same time, the movements are abrupt, not smooth
                const int pos = std::clamp(positions[i], 0, 255);
                auto frame = buildWriteSingleRegister(REG_FREE_MOVE, static_cast<uint16_t>(pos));

                // Inter-position pause: pauseMs is the minimum period between
                // consecutive sends. Subtract the time already elapsed since the
                // previous send started (frame build + BLE queue + 30 ms settle
                // inside sendFrameInternal); sleep only the remaining part.
                if (i > 0 && pauseMs > 0)
                {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             clock_steady::now() - sendStart);
                    const long long remainMs = pauseMs - elapsed.count();
                    if (remainMs > 0)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(remainMs));
                    }
                }

                sendStart = clock_steady::now();
                const bool ok = sendFrameInternal(frame);

                qDebug().noquote() << "Fredorch worker: Free Mode move #"
                                   << (i + 1) << "/" << positions.size()
                                   << " pos=" << pos
                                   << " ok=" << (ok ? "yes" : "NO");
            }

            lock.lock();
            continue;
        }

        // -----------------------------------------------------------------
        // Priority 2b: LOOP RANGE (Intiface-style A<->B oscillation)
        //   Sends: Loop ON -> step block (A->B) -> Play.
        //   The firmware then oscillates forever until stop().
        // -----------------------------------------------------------------
        if (m_slot.pendingLoopRange)
        {
            m_slot.pendingLoopRange = false;
            const int a  = m_slot.loopPosA;
            const int b  = m_slot.loopPosB;
            const int spd = m_slot.loopSpeed;
            const uint64_t gen = m_slot.generation;
            lock.unlock();

            // 1. Loop ON: 01 06 00 6A 00 01 [CRC]
            auto loopFrame = buildWriteSingleRegister(REG_LOOP, 0x0001);
            bool ok1 = sendFrameInternal(loopFrame);

            // 2. Step block: move from posA to posB at speed
            auto stepFrame = buildStepBlock(static_cast<uint8_t>(spd),
                                            static_cast<uint8_t>(spd),
                                            static_cast<uint16_t>(a),
                                            static_cast<uint16_t>(b),
                                            1);
            bool ok2 = sendFrameInternal(stepFrame);

            // 3. Play: 01 06 00 69 00 01 [CRC]
            //    sendFrameInternal() already verifies the echo and retries
            //    once if the frame is lost — no blind duplicate needed.
            auto playFrame = buildPlayFrame();
            const bool ok3 = sendFrameInternal(playFrame);

            if (ok3)
            {
                m_playing.store(true);
                m_lastLoopOn.store(true);
            }

            qDebug().noquote() << "Fredorch worker: LOOP RANGE"
                               << "(A=" << a << ", B=" << b
                               << ", speed=" << spd
                               << ", gen=" << gen
                               << ", ok=" << (ok1 && ok2 && ok3 ? "yes" : "NO") << ")";

            lock.lock();
            continue;
        }

        // -----------------------------------------------------------------
        // Unified pipeline: keep-alive ping + PAUSE / LOOP / PLAY / BATCH
        // frames are combined into a SINGLE unifiedSendAndConfirm() call.
        // Frames are sent in order with a 40 ms inter-frame gap; echoes are
        // verified inside the same call, interleaved with the sends, so that
        // a lost frame is retransmitted (from the top-priority queue) as soon
        // as its echo window expires rather than only at the end of the
        // batch. The method returns once both queues are drained; remaining
        // in-flight frames are confirmed on later worker wakes
        // (unconfirmedWaitTimeout() sleeps until the earliest echo expires).
        // A critical failure (2 failed retransmits or 2000 ms global deadline)
        // is handled inside the call (m_batchRetryFailed + stop()).
        // -----------------------------------------------------------------
        const bool hasWriteCmds = !m_slot.pendingCommands.empty();

        // Keep-alive: add a ping frame if idle >= 1s (BLE bridge power-save).
        // The ping is fn 0x03 (READ) — no echo is expected, so it is
        // fire-and-forget and adds zero latency beyond INTER_FRAME_GAP_MS.
        //
        // Ping is only needed when the pipeline has NO real write commands:
        // write frames carry their own echo confirmation, so they already
        // verify the BLE link (link-loss watchdog triggers on echo loss).
        const int64_t idleMs = idleMsSinceTx();
        const bool hasPing =
            !hasWriteCmds
            && m_connected.load(std::memory_order_acquire)
            && m_lastTxMs.load(std::memory_order_acquire) != 0
            && idleMs >= 1000;

        if (!hasWriteCmds && !hasPing)
        {
            // Lock is already held from cv.wait_for — nothing to do.
            continue;
        }

        // --- Drain all pending pipeline commands (preserving FIFO/user order) ---
        const uint64_t gen = m_slot.generation;
        std::vector<CommandSlot::PendingCommand> cmds;
        cmds.reserve(m_slot.pendingCommands.size());
        while (!m_slot.pendingCommands.empty())
        {
            cmds.push_back(std::move(m_slot.pendingCommands.front()));
            m_slot.pendingCommands.pop_front();
        }
        lock.unlock();

        // Build the combined frame vector in the exact order the user queued them.
        std::vector<std::vector<uint8_t>> combinedFrames;
        combinedFrames.reserve(1 + cmds.size() * 2);

        if (hasPing)
        {
            m_bleManager->resetQueuedWriteFailureCount();
            std::vector<uint8_t> ping;
            ping.reserve(8);
            ping.push_back(0x01);
            ping.push_back(0x03);
            ping.push_back(0x00);
            ping.push_back(0x69);
            ping.push_back(0x00);
            ping.push_back(0x01);
            const uint16_t crc = modbusCrc16(ping.data(), ping.size());
            ping.push_back(static_cast<uint8_t>(crc & 0xFF));
            ping.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
            combinedFrames.push_back(std::move(ping));
        }

        for (const auto& cmd : cmds)
        {
            switch (cmd.type)
            {
            case CommandSlot::PipelineCmd::Batch:
            {
                auto tableFrames = buildBatchStepTableFrame(cmd.steps, cmd.slotOffset);
                for (auto& f : tableFrames)
                    combinedFrames.push_back(std::move(f));
                break;
            }
            case CommandSlot::PipelineCmd::Play:
                combinedFrames.push_back(buildPlayFrame());
                break;
            case CommandSlot::PipelineCmd::Pause:
                combinedFrames.push_back(buildStopFrame());
                break;
            case CommandSlot::PipelineCmd::Loop:
                combinedFrames.push_back(buildWriteSingleRegister(
                    REG_LOOP, cmd.value ? 0x0001 : 0x0000));
                break;
            }
        }


        // Hex dump for debug log (build before the vector is moved).
        auto hexOf = [](const std::vector<uint8_t>& f) {
            std::ostringstream hex;
            for (size_t i = 0; i < f.size(); ++i)
            {
                if (i > 0) hex << ' ';
                hex.width(2);
                hex.fill('0');
                hex << std::uppercase << std::hex << static_cast<int>(f[i]);
            }
            return hex.str();
        };
        std::ostringstream hexAll;
        for (size_t i = 0; i < combinedFrames.size(); ++i)
        {
            if (i > 0) hexAll << " | ";
            hexAll << hexOf(combinedFrames[i]);
        }

        const size_t totalFrames = combinedFrames.size();

        // Build a summary string for the debug log.
        {
            std::ostringstream cmdSummary;
            for (size_t ci = 0; ci < cmds.size(); ++ci)
            {
                if (ci > 0) cmdSummary << ", ";
                switch (cmds[ci].type)
                {
                case CommandSlot::PipelineCmd::Batch:
                    cmdSummary << "BATCH(" << cmds[ci].steps.size() << " steps)";
                    break;
                case CommandSlot::PipelineCmd::Play:
                    cmdSummary << "PLAY";
                    break;
                case CommandSlot::PipelineCmd::Pause:
                    cmdSummary << "PAUSE";
                    break;
                case CommandSlot::PipelineCmd::Loop:
                    cmdSummary << (cmds[ci].value ? "LOOP_ON" : "LOOP_OFF");
                    break;
                }
            }
            qDebug().noquote()
                << "[PIPELINE] Fredorch: sending"
                << "(ping=" << (hasPing ? ("yes (idle=" + std::to_string(idleMs) + "ms)") : "no")
                << ", cmds=[" << cmdSummary.str() << "]"
                << ", frames=" << totalFrames
                << ", gen=" << gen
                << ", hex=" << hexAll.str() << ")";
        }

        const bool ok = unifiedSendAndConfirm(std::move(combinedFrames));

        qDebug().noquote()
            << "[PIPELINE] Fredorch: dispatched"
            << "(ok=" << (ok ? "yes" : "NO")
            << ", pending_echo=" << m_unconfirmed.size() << ")";

        // --- Link-loss watchdog (replaces the old sleep_for-based check) ---
        // By the time unifiedSendAndConfirm returns, the WinRT Completed
        // callback has had time to fire (send takes >= 40 ms for even
        // a single frame). Check the hard-failure counter here.
        if (hasPing)
        {
            const int hardFails = m_bleManager->queuedWriteHardFailureCount();
            const bool pingOk = ok && (hardFails == 0);

            if (m_connected.load(std::memory_order_acquire)
                && !m_linkLost.load(std::memory_order_acquire))
            {
                if (pingOk)
                {
                    m_linkLostStreak.store(0, std::memory_order_release);
                }
                else
                {
                    const int streak =
                        m_linkLostStreak.fetch_add(1, std::memory_order_acq_rel) + 1;
                    if (streak >= LINK_LOST_PING_THRESHOLD)
                    {
                        m_linkLost.store(true, std::memory_order_release);
                        m_connected.store(false, std::memory_order_release);
                        qWarning().noquote()
                            << "Fredorch worker: BLE LINK LOST"
                            << "(streak=" << streak
                            << "consecutive failed keep-alive pings"
                            << "while in Program Mode)";
                    }
                }
            }
        }

        // --- Apply state updates based on the commands actually sent ---
        if (ok)
        {
            bool hadPlay = false;
            bool hadPause = false;
            bool hadLoop = false;
            for (const auto& cmd : cmds)
            {
                switch (cmd.type)
                {
                case CommandSlot::PipelineCmd::Play:
                    m_playing.store(true);
                    hadPlay = true;
                    break;
                case CommandSlot::PipelineCmd::Pause:
                    m_playing.store(false);
                    hadPause = true;
                    break;
                case CommandSlot::PipelineCmd::Loop:
                    m_lastLoopOn.store(cmd.value != 0);
                    hadLoop = true;
                    break;
                default:
                    break;
                }
            }
            if (hadPlay || hadPause)
            {
                m_lastPlayCmdGen.store(gen, std::memory_order_release);
                m_lastPlayCmdConfirmed.store(true, std::memory_order_release);
            }
            if (hadLoop)
            {
                m_lastLoopCmdGen.store(gen, std::memory_order_release);
                m_lastLoopCmdConfirmed.store(true, std::memory_order_release);
            }
        }
        // On failure, unifiedSendAndConfirm has already set
        // m_batchRetryFailed and called stop().

        lock.lock();
    }

    qDebug() << "Fredorch worker: thread exiting";
}

// ---------------------------------------------------------------------------
// moveTo (single-step convenience overload)
// ---------------------------------------------------------------------------
bool FredorchF21sController::moveTo(int targetPos, int speed)
{
    return moveTo({ { targetPos, speed, targetPos, speed } }, /*slotOffset=*/0);
}

// ---------------------------------------------------------------------------
// moveTo (batch form, slotOffset = 0)
// ---------------------------------------------------------------------------
bool FredorchF21sController::moveTo(const std::vector<FredorchMoveSteps>& steps)
{
    return moveTo(steps, /*slotOffset=*/0);
}

// ---------------------------------------------------------------------------
// moveTo (batch / spline form with explicit slot offset)
//
// Writes ONLY the slot registers. Play / Loop are controlled separately via
// play() / pause() / loopOn() / loopOff().
//
// slotOffset: 0..9 — first program slot to program (slot i is written at
//             0x006B + (slotOffset + i) * STEP_SLOT_STRIDE).
// When the device is already playing a looping program (Loop ON + Play ON),
// the worker rewrites the given slots LIVE (no Play OFF) — a seamless
// ping-pong update picked up on the next lap.
// ---------------------------------------------------------------------------
bool FredorchF21sController::moveTo(const std::vector<FredorchMoveSteps>& steps,
                                    int slotOffset)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    // If the worker flagged a critical batch-retry failure from a previous
    // batch (single retransmit echo also lost), reject immediately so the
    // caller fires error_msg via the existing if (!fredorch_moveTo) path.
    if (m_batchRetryFailed.load(std::memory_order_acquire))
    {
        qWarning() << "Fredorch moveTo: rejecting — previous batch retransmit failed (critical)";
        return false;
    }
    if (steps.empty())
    {
        qWarning() << "FredorchF21sController::moveTo: empty steps vector";
        return false;
    }
    if (slotOffset < 0
        || slotOffset > (MAX_STEP_SLOTS - 1)
        || slotOffset + static_cast<int>(steps.size()) > MAX_STEP_SLOTS)
    {
        qWarning() << "FredorchF21sController::moveTo: slot range out of bounds"
                   << "(offset=" << slotOffset << ", steps=" << steps.size()
                   << ", max slots=" << MAX_STEP_SLOTS << ")";
        return false;
    }

    // Quantize and clamp each step into the program-memory register format.
    // Note: zero pos2/speed2 are valid values — they are sent to the
    // registers as-is and are NEVER replaced by pos1/speed1.
    std::vector<FredorchMoveSteps> normalized;
    normalized.reserve(steps.size());
    for (const auto& s : steps)
    {
        normalized.push_back(FredorchMoveSteps{
            quantizePosition(s.pos1),
            clampSpeed(s.speed1),
            quantizePosition(s.pos2),
            clampSpeed(s.speed2),
            s.repeat
        });
    }

    // Overlap check: the new batch's slot range [slotOffset, slotOffset + steps.size())
    // must not intersect any already-queued batch's range. If it does, the
    // previous write to that register may not be echo-confirmed yet — error + stop.
    // Non-overlapping batches (even with gaps) are simply appended to the FIFO queue.
    bool rejected = false;
    {
        std::lock_guard l(m_slot.mtx);

        const int nStart = slotOffset;
        const int nEnd   = slotOffset + static_cast<int>(normalized.size());

        for (const auto& pc : m_slot.pendingCommands)
        {
            if (pc.type != CommandSlot::PipelineCmd::Batch)
                continue;
            const int pStart = pc.slotOffset;
            const int pEnd   = pc.slotOffset + static_cast<int>(pc.steps.size());
            // Interval overlap: nStart < pEnd && pStart < nEnd
            if (nStart < pEnd && pStart < nEnd)
            {
                qWarning().noquote()
                    << "Fredorch moveTo: slot range overlap detected "
                    << "(new offset=" << nStart << ", end=" << nEnd
                    << " vs queued offset=" << pStart << ", end=" << pEnd
                    << ", queued steps=" << pc.steps.size()
                    << ") — rejecting (offset=" << slotOffset << ")";
                rejected = true;
                break;
            }
        }

        if (rejected)
        {
            m_slot.pendingStop = true;
            m_slot.generation++;
        }
        else
        {
            CommandSlot::PendingCommand cmd;
            cmd.type = CommandSlot::PipelineCmd::Batch;
            cmd.steps = std::move(normalized);
            cmd.slotOffset = slotOffset;
            m_slot.pendingCommands.push_back(std::move(cmd));
            m_slot.generation++;
            m_slot.pendingStop = false;
        }
    }
    m_slot.cv.notify_one();

    return !rejected;
}

// ---------------------------------------------------------------------------
// play — send Play ON to start the programmed sequence
//
// After moveTo() has written the slots, call loopOn()/loopOff() and/or
// play() explicitly to start the motion. This function sends the single
// Play ON frame (0x0069=1). The keep-alive ping keeps the BLE link awake
// while the device is looping+playing.
// ---------------------------------------------------------------------------
bool FredorchF21sController::play()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (m_batchRetryFailed.load(std::memory_order_acquire))
    {
        qWarning() << "Fredorch play: rejecting — previous command retransmit failed (critical)";
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        CommandSlot::PendingCommand cmd;
        cmd.type = CommandSlot::PipelineCmd::Play;
        m_slot.pendingCommands.push_back(std::move(cmd));
        m_slot.generation++;
        m_slot.pendingStop = false;
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// pause — single Play OFF write (0x0069=0) while Play + Loop are ON
//
// Unlike stop() this does NOT send a zero step and does NOT switch to
// Pattern mode: only the Play register is written, so the programmed
// slots and Program Mode are preserved. Intended for pausing a running
// looping program; resuming is done later via play().
// ---------------------------------------------------------------------------
bool FredorchF21sController::pause()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (m_batchRetryFailed.load(std::memory_order_acquire))
    {
        qWarning() << "Fredorch pause: rejecting — previous command retransmit failed (critical)";
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        CommandSlot::PendingCommand cmd;
        cmd.type = CommandSlot::PipelineCmd::Pause;
        m_slot.pendingCommands.push_back(std::move(cmd));
        m_slot.generation++;
        m_slot.pendingStop = false;
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// loopOn / loopOff — single Loop register write (0x006A=1/0)
//
// Only the Loop register is written; the Play register and the step
// slots are left untouched.
// ---------------------------------------------------------------------------
bool FredorchF21sController::loopOn()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (m_batchRetryFailed.load(std::memory_order_acquire))
    {
        qWarning() << "Fredorch loopOn: rejecting — previous command retransmit failed (critical)";
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        for (int i = 0; i < 2; ++i)
        {
            CommandSlot::PendingCommand cmd;
            cmd.type = CommandSlot::PipelineCmd::Loop;
            cmd.value = 1;
            m_slot.pendingCommands.push_back(std::move(cmd));
        }
        m_slot.generation++;
        m_slot.pendingStop = false;
    }
    m_slot.cv.notify_one();

    return true;
}

bool FredorchF21sController::loopOff()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (m_batchRetryFailed.load(std::memory_order_acquire))
    {
        qWarning() << "Fredorch loopOff: rejecting — previous command retransmit failed (critical)";
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        for (int i = 0; i < 2; ++i)
        {
            CommandSlot::PendingCommand cmd;
            cmd.type = CommandSlot::PipelineCmd::Loop;
            cmd.value = 0;
            m_slot.pendingCommands.push_back(std::move(cmd));
        }
        m_slot.generation++;
        m_slot.pendingStop = false;
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// startLoopRange — Intiface-style continuous A<->B oscillation
//
// Mirrors buttplug fredorch.rs handle_output_oscillate_cmd: program a
// step block that moves from posA to posB at the given speed, turn the
// Loop register ON, and Play. The firmware then oscillates A<->B
// forever (loop) until a stop() is issued.
// ---------------------------------------------------------------------------
bool FredorchF21sController::startLoopRange(int posA, int posB, int speed)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }

    const int a = quantizePosition(posA);
    const int b = quantizePosition(posB);
    const int spd = clampSpeed(speed);

    {
        std::lock_guard l(m_slot.mtx);
        m_slot.pendingLoopRange = true;
        m_slot.loopPosA = a;
        m_slot.loopPosB = b;
        m_slot.loopSpeed = spd;
        m_slot.generation++;
        m_slot.pendingStop = false;
        m_slot.pendingCommands.clear();
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// startProgramMode — explicitly re-enter Program Mode (single frame 0x0064=1)
//
// stop() and disconnect() return the device to Pattern mode (0x0064=0,
// RF-remote control). Call this before the first moveTo() batch after such
// a stop so the step-table writes are accepted again. moveTo() itself never
// auto-sends the mode frame — it keeps the frame count minimal for the
// ping-pong live-rewrite path.
// ---------------------------------------------------------------------------
bool FredorchF21sController::startProgramMode()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        m_slot.pendingProgramMode = true;
        m_slot.generation++;
        m_slot.pendingStop = false;
        m_slot.pendingCommands.clear();
        m_slot.pendingLoopRange = false;
        m_slot.pendingFreeMode = false;
        m_slot.pendingFreePositions.reset();
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// startFreeMode — explicitly enter Free Mode (single frame 0x0064 = 2)
//
// Free Mode is the direct real-time position-control mode (stpihkal #131):
//   init : 01 06 00 64 00 02 [CRC]   (0x0064 = 2)
//   move : 01 06 00 A7 XX YY [CRC]   (absolute position, no speed control)
// Call this before moveToInFreeMode() when the device is in Pattern /
// Program mode. moveToInFreeMode() itself never auto-sends the mode frame,
// keeping the frame count minimal for the high-rate position stream.
// ---------------------------------------------------------------------------
bool FredorchF21sController::startFreeMode()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        m_slot.pendingFreeMode = true;
        m_slot.generation++;
        m_slot.pendingStop = false;
        m_slot.pendingProgramMode = false;
        m_slot.pendingCommands.clear();
        m_slot.pendingLoopRange = false;
        m_slot.pendingFreePositions.reset();
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// moveToInFreeMode — queue a sequence of absolute positions (Free Mode)
//
// Each position becomes one 8-byte Modbus "Write Single Register" frame on
// register 0x00A7:  01 06 00 A7 [posHi] [posLo] [CRCLo] [CRCHi]
// The worker emits them sequentially, pausing `pauseMs` (default 50 ms)
// between consecutive frames, on top of the 30 ms inter-packet settle that
// sendFrameInternal() enforces after every frame.
// Latest-wins: a newer startFreeMode() / moveToInFreeMode() / stop() call
// bumps freeSeqGen / generation and cancels the pending tail of this one.
// ---------------------------------------------------------------------------
bool FredorchF21sController::moveToInFreeMode(const std::vector<int>& positions,
                                              int pauseMs)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (positions.empty())
    {
        qWarning() << "FredorchF21sController::moveToInFreeMode: empty positions vector";
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        // Latest-wins: replace any pending Free Mode sequence.
        m_slot.pendingFreePositions = positions;
        m_slot.freePauseMs = pauseMs;
        m_slot.freeSeqGen++;
        m_slot.generation++;
        m_slot.pendingStop = false;
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// stop
// ---------------------------------------------------------------------------
bool FredorchF21sController::stop()
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        // The link is already known to be down at the moment stop is
        // requested — the stop command cannot have been delivered. If the
        // device was looping+playing, raise the link-lost flag so the run
        // loop can alarm the user and try to re-connect + stop it again.
        if (m_playing.load(std::memory_order_acquire)
            && m_lastLoopOn.load(std::memory_order_acquire))
        {
            m_linkLost.store(true, std::memory_order_release);
            qWarning().noquote() << "FredorchF21sController::stop: not connected while"
                                 << "loop+play active — stop NOT DELIVERED,"
                                 << "raising link-lost flag";
        }
        return false;
    }

    {
        std::lock_guard l(m_slot.mtx);
        // Invalidate any in-flight or pending moveTo / loopRange / free.
        m_slot.generation++;
        m_slot.pendingCommands.clear();
        m_slot.pendingLoopRange = false;
        m_slot.pendingFreeMode = false;
        m_slot.pendingFreePositions.reset();
        m_slot.pendingStop = true;
    }
    m_slot.cv.notify_one();

    return true;
}

// ---------------------------------------------------------------------------
// sendFrame (raw, bypasses worker and throttle)
// ---------------------------------------------------------------------------
bool FredorchF21sController::sendFrame(const std::vector<uint8_t>& frame)
{
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        return false;
    }
    logFrame(frame);
    return m_bleManager->sendRawFrameAndWait(frame, m_config.frameTimeoutMs);
}

// ---------------------------------------------------------------------------
// readPlayState — blocking Modbus fn 0x03 read of register 0x0069
//
// Request : 01 03 00 69 00 01 [CRC_LO] [CRC_HI]  (8 bytes)
// Response (FFB2 notify): 01 03 02 [ValHi] [ValLo] [CRC_LO] [CRC_HI]  (7 bytes)
//   0x0001 = Play ON, 0x0000 = Play OFF.
//
// The FFB2 notify handler (registered in connectWithAddress) stores every
// payload in m_lastNotifyBytes and bumps m_notifySeq. We snapshot the
// sequence, send the read request, then poll for a fresh valid response.
// ---------------------------------------------------------------------------
bool FredorchF21sController::readPlayState(uint16_t* stateOut, int timeoutMs)
{
    if (!stateOut)
    {
        setLastError("readPlayState: stateOut is null");
        return false;
    }
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        setLastError("readPlayState: not connected");
        return false;
    }

    // 1. Snapshot the notification sequence so we only accept FRESH replies.
    const uint64_t seqBefore = m_notifySeq.load(std::memory_order_acquire);

    // 2. Build and send the Modbus Read Holding Registers frame (fn 0x03):
    //    01 03 00 69 00 01 [CRC_LO] [CRC_HI]
    std::vector<uint8_t> frame;
    frame.reserve(8);
    frame.push_back(0x01);  // unit id
    frame.push_back(0x03);  // function: read holding registers
    frame.push_back(0x00);  // register hi
    frame.push_back(0x69);  // register lo (0x0069 = Play/Record state)
    frame.push_back(0x00);  // quantity hi
    frame.push_back(0x01);  // quantity lo (1 register)
    const uint16_t crc = modbusCrc16(frame.data(), frame.size());
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));

    logFrame(frame);
    if (!m_bleManager->sendRawFrameQueued(frame))
    {
        setLastError("readPlayState: sendRawFrameQueued failed");
        return false;
    }
    // Settle: let the frame leave the radio (same 30ms gap as sendFrameInternal).
    // Pump WinRT STA events so FFB2 ValueChanged callbacks can fire during wait.
    const auto settleEnd2 = std::chrono::steady_clock::now()
                           + std::chrono::milliseconds(INTER_FRAME_GAP_MS);
    while (std::chrono::steady_clock::now() < settleEnd2)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 3. Poll for a fresh, valid 7-byte response:
    //    01 03 02 [ValHi] [ValLo] [CRC_LO] [CRC_HI]
    const auto deadline = std::chrono::steady_clock::now()
                         + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        // FFB2 ValueChanged callbacks are delivered on the BLE thread
        // (continuous exec loop); no manual pumping needed here.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        if (m_notifySeq.load(std::memory_order_acquire) > seqBefore)
        {
            std::vector<uint8_t> rx;
            {
                std::lock_guard l(m_playStateMtx);
                rx = m_lastNotifyBytes;
            }
            if (rx.size() >= 7
                && rx[0] == 0x01
                && rx[1] == 0x03
                && rx[2] == 0x02)
            {
                // Verify CRC over the first 5 bytes.
                const uint16_t rxCrc = modbusCrc16(rx.data(), 5);
                if (static_cast<uint8_t>(rxCrc & 0xFF) == rx[5]
                    && static_cast<uint8_t>((rxCrc >> 8) & 0xFF) == rx[6])
                {
                    *stateOut = (static_cast<uint16_t>(rx[3]) << 8) | rx[4];
                    {
                        std::ostringstream hex;
                        for (size_t i = 0; i < rx.size(); ++i)
                        {
                            if (i > 0) hex << ' ';
                            hex.width(2);
                            hex.fill('0');
                            hex << std::uppercase << std::hex << static_cast<int>(rx[i]);
                        }
                        qDebug().noquote() << "[BLE READ] Fredorch: Play state ="
                                           << (*stateOut ? "PLAY (1)" : "STOP (0)")
                                           << "(hex=" << hex.str() << ")";
                    }
                    return true;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    setLastError("readPlayState: timeout waiting for FFB2 response"
                 " (BLE bridge may be in power-save mode)");
    qWarning().noquote() << "Fredorch readPlayState: TIMEOUT after"
                         << timeoutMs << "ms — possible BLE power-save";
    return false;
}

// ---------------------------------------------------------------------------
// readRegister — generic blocking Modbus fn 0x03 read of a single register
//
// Same mechanism as readPlayState(): snapshot the notify sequence, send the
// Read Holding Registers request via sendRawFrameQueued, then poll for a
// fresh CRC-valid 7-byte response on FFB2.
// ---------------------------------------------------------------------------
bool FredorchF21sController::readRegister(uint16_t regAddr,
                                          uint16_t* valueOut,
                                          int timeoutMs)
{
    if (!valueOut)
    {
        setLastError("readRegister: valueOut is null");
        return false;
    }
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        setLastError("readRegister: not connected");
        return false;
    }

    // 1. Snapshot the notification sequence so we only accept FRESH replies.
    const uint64_t seqBefore = m_notifySeq.load(std::memory_order_acquire);

    // 2. Build and send the Modbus Read Holding Registers frame (fn 0x03):
    //    01 03 [RegHi] [RegLo] 00 01 [CRC_LO] [CRC_HI]
    std::vector<uint8_t> frame;
    frame.reserve(8);
    frame.push_back(0x01);  // unit id
    frame.push_back(0x03);  // function: read holding registers
    frame.push_back(static_cast<uint8_t>((regAddr >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(regAddr & 0xFF));
    frame.push_back(0x00);  // quantity hi
    frame.push_back(0x01);  // quantity lo (1 register)
    const uint16_t crc = modbusCrc16(frame.data(), frame.size());
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));

    logFrame(frame);
    if (!m_bleManager->sendRawFrameQueued(frame))
    {
        setLastError("readRegister: sendRawFrameQueued failed");
        return false;
    }
    // Settle: let the frame leave the radio (same 30ms gap as sendFrameInternal).
    // Pump WinRT STA events so FFB2 ValueChanged callbacks can fire during wait.
    const auto settleEnd = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(INTER_FRAME_GAP_MS);
    while (std::chrono::steady_clock::now() < settleEnd)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 3. Poll for a fresh, valid 7-byte response:
    //    01 03 02 [ValHi] [ValLo] [CRC_LO] [CRC_HI]
    const auto deadline = std::chrono::steady_clock::now()
                         + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        // FFB2 ValueChanged callbacks are delivered on the BLE thread
        // (continuous exec loop); no manual pumping needed here.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        if (m_notifySeq.load(std::memory_order_acquire) > seqBefore)
        {
            std::vector<uint8_t> rx;
            {
                std::lock_guard l(m_playStateMtx);
                rx = m_lastNotifyBytes;
            }
            if (rx.size() >= 7
                && rx[0] == 0x01
                && rx[1] == 0x03
                && rx[2] == 0x02)
            {
                // Verify CRC over the first 5 bytes.
                const uint16_t rxCrc = modbusCrc16(rx.data(), 5);
                if (static_cast<uint8_t>(rxCrc & 0xFF) == rx[5]
                    && static_cast<uint8_t>((rxCrc >> 8) & 0xFF) == rx[6])
                {
                    *valueOut = (static_cast<uint16_t>(rx[3]) << 8) | rx[4];
                    qDebug().noquote() << "[BLE READ] Fredorch: register"
                                       << regHex(regAddr) << "="
                                       << *valueOut;
                    return true;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    setLastError("readRegister: timeout waiting for FFB2 response to"
                 " " + regHex(regAddr) + " (BLE bridge may be in power-save mode)");
    qWarning().noquote() << "Fredorch readRegister: TIMEOUT after"
                         << timeoutMs << "ms reading" << regHex(regAddr)
                         << "| FFB2 total notifications this session:"
                         << m_notifyTotal.load(std::memory_order_relaxed)
                         << "| read (0x03) responses seen:"
                         << m_notifyReadCount.load(std::memory_order_relaxed);
    return false;
}

// ---------------------------------------------------------------------------
// waitForBleNotifications — multi-read stability probe that ensures the FFB2
// notification pipeline is STABLY active before proceeding with move / play
// commands.
//
// Root cause: after a BLE warm-reconnect (disconnect → reconnect), the
// YXlinksSPP bridge's notification delivery pipeline enters a REPEATING
// silence/burst cycle lasting ~18 s total (two consecutive silent windows of
// ~10 s and ~7 s, separated by a short burst of accumulated notifications).
// A single probe read can "succeed" by matching a stale notification from a
// burst, yet the pipeline immediately re-enters its next silent window.
//
// Fix: send multiple Modbus fn 0x03 probe reads of register 0x0069 (Play
// State) at 1 s intervals. Each probe must respond in < 500 ms (a burst
// response is fast but the NEXT probe 1 s later will time out during the
// next silence window, resetting the counter). Only when 3 CONSECUTIVE probes
// all respond quickly do we declare the pipeline stable.
//
// Total timeout: 25 s (covers the ~18 s unstable period + margin).
// ---------------------------------------------------------------------------
bool FredorchF21sController::waitForBleNotifications(int timeoutMs)
{
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        qWarning().noquote() << "[BLE PROBE] waitForBleNotifications: not connected";
        return false;
    }

    constexpr int kRequiredConsecutive = 3;   // fast reads needed in a row
    constexpr int kFastThresholdMs = 500;     // response must be this fast
    constexpr int kProbeTimeoutMs = 5000;     // per-probe read timeout
    constexpr int kProbeIntervalMs = 1000;    // gap between probes

    const auto tStart = std::chrono::steady_clock::now();
    int consecutive = 0;
    int probeCount = 0;

    qDebug().noquote() << "[BLE PROBE] waitForBleNotifications: stability probe starting"
                       << "(timeout=" << timeoutMs << "ms, need"
                       << kRequiredConsecutive << "consecutive fast reads)";

    while (true)
    {
        const auto now = std::chrono::steady_clock::now();
        const auto totalElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        now - tStart).count();
        if (totalElapsedMs >= timeoutMs)
        {
            qWarning().noquote() << "[BLE PROBE] waitForBleNotifications: TIMEOUT after"
                                 << totalElapsedMs << "ms (" << probeCount << " probes, "
                                 << consecutive << "consecutive)."
                                 << " Last error: " << lastError().toStdString();
            return false;
        }

        // Short inter-probe gap (skipped before the very first probe).
        if (probeCount > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(kProbeIntervalMs));
        }

        // Send the probe read and time it.
        const auto tProbe = std::chrono::steady_clock::now();
        uint16_t val = 0;
        const bool ok = readRegister(0x0069, &val, kProbeTimeoutMs);
        const auto probeElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - tProbe).count();
        ++probeCount;

        if (ok && probeElapsedMs < kFastThresholdMs)
        {
            ++consecutive;
            qDebug().noquote() << "[BLE PROBE] probe #" << probeCount
                               << "OK in" << probeElapsedMs << "ms (val=" << val
                               << ") | consecutive=" << consecutive << "/" << kRequiredConsecutive;

            if (consecutive >= kRequiredConsecutive)
            {
                const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - tStart).count();
                qDebug().noquote() << "[BLE PROBE] waitForBleNotifications: pipeline STABLE"
                                   << "(total" << totalMs << "ms)";
                return true;
            }
        }
        else
        {
            qDebug().noquote() << "[BLE PROBE] probe #" << probeCount
                               << (ok ? "slow" : "TIMEOUT") << "in" << probeElapsedMs
                               << "ms — resetting counter (was " << consecutive << ")";
            consecutive = 0;
        }
    }
}

// ---------------------------------------------------------------------------
// waitForPendingEchoes — blocking wait until all dispatched write frames
// have received their echo (m_unconfirmed becomes empty).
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
// ---------------------------------------------------------------------------
bool FredorchF21sController::waitForPendingEchoes(int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeoutMs);

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (m_batchRetryFailed.load(std::memory_order_acquire))
        {
            qWarning().noquote() << "[ECHO WAIT] waitForPendingEchoes: critical failure detected";
            return false;
        }
        if (m_shutdown.load(std::memory_order_acquire))
        {
            qWarning().noquote() << "[ECHO WAIT] waitForPendingEchoes: worker shutting down";
            return false;
        }

        {
            std::lock_guard l(m_playStateMtx);
            if (m_unconfirmed.empty())
            {
                qDebug().noquote() << "[ECHO WAIT] all pending echoes confirmed";
                return true;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // Final check after loop exit (deadline reached)
    {
        std::lock_guard l(m_playStateMtx);
        if (m_unconfirmed.empty())
            return true;
    }
    qWarning().noquote() << "[ECHO WAIT] waitForPendingEchoes: TIMEOUT ("
                         << timeoutMs << "ms)";
    return false;
}

// ---------------------------------------------------------------------------
// readRegisters — generic blocking Modbus fn 0x03 read of `count`
// consecutive holding registers starting at `regAddr`.
//
// Request : 01 03 [RegHi] [RegLo] [CntHi] [CntLo] [CRC_LO] [CRC_HI]
// Response: 01 03 [2*count] [2*count bytes data] [CRC_LO] [CRC_HI]
//
// BLE MTU safety: keep count <= 8. A 16-register response is 37 bytes,
// which the YXLinksSPP bridge may split into two FFB2 notify packets or
// truncate at the ATT MTU (20-byte payload). 8 registers = 21-byte
// response, fits a single notify.
// ---------------------------------------------------------------------------
bool FredorchF21sController::readRegisters(uint16_t regAddr,
                                           uint16_t count,
                                           std::vector<uint16_t>* valuesOut,
                                           int timeoutMs)
{
    if (!valuesOut || count == 0)
    {
        setLastError("readRegisters: invalid arguments");
        return false;
    }
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        setLastError("readRegisters: not connected");
        return false;
    }

    // 1. Snapshot the notification sequence so we only accept FRESH replies.
    const uint64_t seqBefore = m_notifySeq.load(std::memory_order_acquire);

    // 2. Build and send the Modbus Read Holding Registers frame (fn 0x03):
    //    01 03 [RegHi] [RegLo] [CntHi] [CntLo] [CRC_LO] [CRC_HI]
    std::vector<uint8_t> frame;
    frame.reserve(8);
    frame.push_back(0x01);  // unit id
    frame.push_back(0x03);  // function: read holding registers
    frame.push_back(static_cast<uint8_t>((regAddr >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(regAddr & 0xFF));
    frame.push_back(static_cast<uint8_t>((count >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(count & 0xFF));
    const uint16_t crc = modbusCrc16(frame.data(), frame.size());
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));

    logFrame(frame);
    if (!m_bleManager->sendRawFrameQueued(frame))
    {
        setLastError("readRegisters: sendRawFrameQueued failed");
        return false;
    }
    // Settle: let the frame leave the radio (same 30ms gap as readRegister).
    const auto settleEnd = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(INTER_FRAME_GAP_MS);
    while (std::chrono::steady_clock::now() < settleEnd)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 3. Poll for a fresh, valid response:
    //    01 03 [2*count] [data...] [CRC_LO] [CRC_HI]  (total 5 + 2*count bytes)
    const size_t expectedLen = static_cast<size_t>(5 + 2 * count);
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        if (m_notifySeq.load(std::memory_order_acquire) > seqBefore)
        {
            // Scan the whole notify ring for a fresh response (the latest
            // notify may be a write echo; the read reply could be older).
            std::lock_guard l(m_playStateMtx);
            for (auto it = m_notifyHistory.rbegin(); it != m_notifyHistory.rend(); ++it)
            {
                if (it->seq <= seqBefore) break;
                const std::vector<uint8_t>& rx = it->data;
                if (rx.size() < expectedLen
                    || rx[0] != 0x01
                    || rx[1] != 0x03
                    || rx[2] != static_cast<uint8_t>(2 * count))
                {
                    continue;
                }
                const uint16_t rxCrc = modbusCrc16(rx.data(), expectedLen - 2);
                if (static_cast<uint8_t>(rxCrc & 0xFF) != rx[expectedLen - 2]
                    || static_cast<uint8_t>((rxCrc >> 8) & 0xFF) != rx[expectedLen - 1])
                {
                    continue;
                }
                valuesOut->resize(count);
                for (uint16_t i = 0; i < count; ++i)
                {
                    valuesOut->at(i) = (static_cast<uint16_t>(rx[3 + 2 * i]) << 8)
                                      | rx[4 + 2 * i];
                }
                qDebug().noquote() << "[BLE READ] Fredorch: registers"
                                   << regHex(regAddr) << ".." << regHex(regAddr + count - 1)
                                   << "(count=" << count << ")";
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    setLastError("readRegisters: timeout waiting for FFB2 response to"
                 " " + regHex(regAddr) + " x" + std::to_string(count));
    qWarning().noquote() << "Fredorch readRegisters: TIMEOUT after"
                         << timeoutMs << "ms reading" << regHex(regAddr) << " x"
                         << count
                         << "| FFB2 total notifications this session:"
                         << m_notifyTotal.load(std::memory_order_relaxed)
                         << "| read (0x03) responses seen:"
                         << m_notifyReadCount.load(std::memory_order_relaxed);
    return false;
}

// ---------------------------------------------------------------------------
// readSlot — read back the 5 registers of program slot `slotIndex`.
//
// Slot layout (mirrors buildStepBlock register write order):
//   register 0x006B + slotIndex*6 + 0 = speedOut
//   register 0x006B + slotIndex*6 + 1 = speedIn
//   register 0x006B + slotIndex*6 + 2 = posIn
//   register 0x006B + slotIndex*6 + 3 = posOut
//   register 0x006B + slotIndex*6 + 4 = repeat
//
// Uses readRegisters() (a single fn 0x03 read of 5 registers — the 15-byte
// response fits comfortably in one FFB2 notify, well below the BLE MTU
// safety limit documented for readRegisters).
// ---------------------------------------------------------------------------
bool FredorchF21sController::readSlot(int slotIndex,
                                      std::vector<uint16_t>* valuesOut,
                                      int timeoutMs)
{
    if (slotIndex < 0 || slotIndex > 9)
    {
        setLastError("readSlot: slotIndex out of range (0..9)");
        return false;
    }
    // STEP_SLOT_STRIDE is a file-local constant in this translation unit;
    // the slot register stride is the same 6 used for all step addressing.
    constexpr uint16_t kFirstSlotReg = 0x006B;
    constexpr uint16_t kSlotStride   = 6;
    const uint16_t startReg = static_cast<uint16_t>(kFirstSlotReg + slotIndex * kSlotStride);

    if (!readRegisters(startReg, 5, valuesOut, timeoutMs))
    {
        // readRegisters already set the last error.
        return false;
    }

    qDebug().noquote() << "[BLE READ] Fredorch: slot" << slotIndex
                       << "(regs" << regHex(startReg) << ".." << regHex(startReg + 4)
                       << ") => speedOut=" << valuesOut->at(0)
                       << ", speedIn=" << valuesOut->at(1)
                       << ", posIn=" << valuesOut->at(2)
                       << ", posOut=" << valuesOut->at(3)
                       << ", repeat=" << valuesOut->at(4);
    return true;
}

// ---------------------------------------------------------------------------
// diagnoseStepIndexRegisters — diagnostic register-map scan.
//
// Reads 3 suspicious ranges in 8-register chunks (MTU-safe) and logs
// every register. Finally highlights "candidates" (value 0..15) that
// could be the currentStepIndex / state-machine register.
// ---------------------------------------------------------------------------
void FredorchF21sController::diagnoseStepIndexRegisters()
{
    const auto t0 = std::chrono::steady_clock::now();
    qDebug().noquote() << "[DIAG] === Fredorch register scan start ===";

    if (!m_bleManager || !m_bleManager->isConnected())
    {
        qWarning().noquote() << "[DIAG] not connected, scan aborted";
        return;
    }

    // SAFETY RULES (after the 0x0000 multi-register read locked the F21S
    // Modbus stack and required a power cycle):
    //  1. Single-register reads only (count = 1) via readRegister().
    //  2. Only a narrow, already-proven safe address list: one register
    //     on the boundary of each program slot (slot i lives at
    //     0x006B + i*6, so 0x0070/0x0076/0x007C/0x0082/0x0088 sample the
    //     tail of slots 0..4 / head of slots 1..5) to look for a
    //     per-slot "active" status flag or the live slot index.
    //  3. Abort the scan immediately on the first error/timeout — no
    //     further requests are sent after a failure.
    //  4. 35 ms pause between requests so the UART never saturates.
    const uint16_t kAddrs[] = { 0x0070, 0x0076, 0x007C, 0x0082, 0x0088 };
    constexpr int kInterReadGapMs = 35;

    std::ostringstream snap;
    for (size_t i = 0; i < sizeof(kAddrs) / sizeof(kAddrs[0]); ++i)
    {
        if (i > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(kInterReadGapMs));
        }
        uint16_t val = 0xFFFF;
        if (readRegister(kAddrs[i], &val, 500))
        {
            snap << regHex(kAddrs[i]) << "=" << val << "  ";
        }
        else
        {
            // Rule 3: hard abort on the first failure.
            qWarning().noquote() << "[DIAG] scan ABORTED at" << regHex(kAddrs[i])
                                 << ":" << lastError();
            qDebug().noquote() << "[DIAG] snapshot (partial):"
                               << (snap.str().empty() ? std::string("none") : snap.str());
            return;
        }
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    qDebug().noquote() << "[DIAG] snapshot (" << ms << " ms):" << snap.str();
}

// ---------------------------------------------------------------------------
// sendFrameInternal — worker-thread-only frame dispatch (queued, no cancel)
//
// Dispatches the frame via sendRawFrameQueued(), which uses WriteValue
// WithoutResponse WITHOUT LATEST-WINS cancel. The Windows BLE driver queues
// the write and flushes it at the next connection event (15-30ms). Since no
// Cancel() is issued, back-to-back frames in a moveTo sequence (Play OFF +
// Step + Play ON) are not eaten by the coalescing logic.
//
// A short 10ms settle gap between frames covers the internal UART transfer
// time of the F21S bridge chip (8 bytes at 9600 baud ≈ 8.3ms) and gives the
// microcontroller time to parse the Modbus frame before the next one arrives.
//
// Why NOT sendRawFrame (LATEST-WINS): it CANCELs the previous op, which eats
// the prior frame of the sequence before it leaves the radio buffer.
// Why NOT sendRawFrameAndWait: it pumps QCoreApplication::processEvents()
// on the worker thread, but the GATT delegates fire on the UI (STA) thread
// which may be blocked in a while(1) motion-test loop → false timeouts.
// ---------------------------------------------------------------------------
bool FredorchF21sController::sendFrameInternal(const std::vector<uint8_t>& frame)
{
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        return false;
    }
    logFrame(frame);

    // Build the expected Modbus echo. The F21S firmware mirrors every
    // accepted write on the FFB2 notify channel (this is exactly how the
    // buttplug reference implementation, fredorch.rs, confirms delivery
    // after each command):
    //   fn 0x06 (Write Single Register)   : echo == the full 8-byte frame.
    //   fn 0x10 (Write Multiple Registers): echo == first 6 bytes + CRC.
    //
    // WriteValueWithoutResponse is fire-and-forget at the radio level: a
    // congested link, a bridge wake-up from power-save, or a torn-down
    // async op can silently drop a frame (observed failure: the worker's
    // Play ON is lost and the device stays halted until the next button
    // press). Verifying the echo and retrying once closes that gap.
    std::vector<uint8_t> expected;
    if (frame.size() >= 8 && frame[0] == 0x01)
    {
        const uint8_t fn = frame[1];
        if (fn == 0x06)
        {
            expected = frame; // identical 8-byte echo
        }
        else if (fn == 0x10)
        {
            expected.assign(frame.begin(), frame.begin() + 6);
            const uint16_t crc = modbusCrc16(expected.data(), expected.size());
            expected.push_back(static_cast<uint8_t>(crc & 0xFF));
            expected.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
        }
    }

    const bool verify = !expected.empty()
        && m_echoVerifyEnabled.load(std::memory_order_acquire);

    if (verify)
    {
        bool delivered = false;
        // Snapshot the notify sequence BEFORE the first dispatch so only
        // FRESH FFB2 payloads are accepted (stale echoes / keep-alive
        // responses are ignored).
        const uint64_t seqBefore = m_notifySeq.load(std::memory_order_acquire);
        const int echoWindowMs = 150;  // per attempt
        const int maxAttempts = 2;     // initial dispatch + one retry
        const int64_t sentAt = nowMs(); // timing for confirmed log
        const uint16_t reg = (frame.size() >= 4)
            ? (static_cast<uint16_t>(frame[2]) << 8) | frame[3] : 0;

        // Purge stale echoes for this register (e.g. from a prior retransmit)
        // so they cannot falsely confirm this write.
        {
            std::lock_guard l(m_playStateMtx);
            purgeEchoesForReg(reg);
        }

        for (int attempt = 1; attempt <= maxAttempts && !delivered; ++attempt)
        {
            if (!m_bleManager->sendRawFrameQueued(frame))
            {
                return false;
            }
            const auto deadline = std::chrono::steady_clock::now()
                                 + std::chrono::milliseconds(echoWindowMs);
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (m_notifySeq.load(std::memory_order_acquire) > seqBefore)
                {
                    // Consume the newest matching echo from m_notifyHistory.
                    std::lock_guard l(m_playStateMtx);
                    if (consumeEcho(expected))
                    {
                        delivered = true;
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!delivered)
            {
                qWarning().noquote()
                    << "Fredorch worker: NO ECHO for" << describeFrame(frame)
                    << "(attempt" << attempt << "/" << maxAttempts << ")"
                    << (attempt < maxAttempts ? QString("— retrying")
                                              : QString("— frame possibly lost"));
            }
        }

        if (delivered)
        {
            // Correlation log: bind this echo to the write it confirms,
            // using the register address + latency since send (same format
            // as batch slot confirmation).
            qDebug().noquote()
                << "Fredorch worker: confirmed (echo of write @"
                << regHex(reg) << ", +" << (nowMs() - sentAt) << "ms)"
                << describeFrame(frame);
        }

        return delivered;
    }
    else
    {
        // Fast path: no echo is present on this link (YXLinksSPP firmware
        // does not mirror writes on FFB2) — dispatch fire-and-forget.
        if (!m_bleManager->sendRawFrameQueued(frame))
        {
            return false;
        }
        // Inter-frame gap: the F21S BLE→UART bridge chip
        // forwards bytes to the MCU over an internal UART at 9600 baud.
        // Each byte takes 10 bits, so UART transfer = frame.size() * 1.042 ms.
        // Fixed 30 ms margin for MCU Modbus inter-frame timeout (t1.5).
        std::this_thread::sleep_for(std::chrono::milliseconds(INTER_FRAME_GAP_MS));
        return true;
    }
}

// ---------------------------------------------------------------------------
// sendFrameBlockingWithEcho — blocking frame dispatch with Modbus echo
// verification (UI-thread safe, used by disconnect()).
//
// Unlike sendFrameInternal (worker-thread, sleep_for), this method pumps
// QCoreApplication events during the echo wait so the FFB2 notify callback
// can fire. Uses sendRawFrameAndWait for the actual GATT write.
//
// Retries up to maxAttempts times; returns true only when the verbatim
// Modbus echo is observed on the notify channel.
// ---------------------------------------------------------------------------
bool FredorchF21sController::sendFrameBlockingWithEcho(const std::vector<uint8_t>& frame,
                                                       int maxAttempts)
{
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        return false;
    }
    logFrame(frame);

    // Build the expected Modbus echo (same logic as sendFrameInternal).
    std::vector<uint8_t> expected;
    if (frame.size() >= 8 && frame[0] == 0x01)
    {
        const uint8_t fn = frame[1];
        if (fn == 0x06)
        {
            expected = frame;
        }
        else if (fn == 0x10)
        {
            expected.assign(frame.begin(), frame.begin() + 6);
            const uint16_t crc = modbusCrc16(expected.data(), expected.size());
            expected.push_back(static_cast<uint8_t>(crc & 0xFF));
            expected.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
        }
    }

    const bool verify = !expected.empty()
        && m_echoVerifyEnabled.load(std::memory_order_acquire);

    if (!verify)
    {
        // No echo expected (YXLinksSPP firmware) — just do a blocking write.
        return m_bleManager->sendRawFrameAndWait(frame, m_config.frameTimeoutMs);
    }

    // Purge stale echoes for this register (e.g. from prior retransmits)
    // so they cannot falsely confirm this write.
    const uint16_t reg = (frame.size() >= 4)
        ? (static_cast<uint16_t>(frame[2]) << 8) | frame[3] : 0;
    {
        std::lock_guard l(m_playStateMtx);
        purgeEchoesForReg(reg);
    }

    for (int attempt = 1; attempt <= maxAttempts; ++attempt)
    {
        const uint64_t seqBefore = m_notifySeq.load(std::memory_order_acquire);

        if (!m_bleManager->sendRawFrameAndWait(frame, m_config.frameTimeoutMs))
        {
            // GATT write failed (link torn down, timeout, etc.)
            if (attempt < maxAttempts)
            {
                qWarning().noquote()
                    << "sendFrameBlockingWithEcho: GATT write failed"
                    << "(attempt" << attempt << "/" << maxAttempts << ") — retrying";
                continue;
            }
            qWarning().noquote()
                << "sendFrameBlockingWithEcho: GATT write failed after"
                << maxAttempts << "attempts: " << describeFrame(frame);
            return false;
        }

        // Pump events and poll for echo (200 ms window per attempt).
        const auto deadline = std::chrono::steady_clock::now()
                             + std::chrono::milliseconds(200);
        while (std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

            if (m_notifySeq.load(std::memory_order_acquire) > seqBefore)
            {
                std::lock_guard l(m_playStateMtx);
                if (consumeEcho(expected))
                {
                    return true; // echo confirmed
                }
            }
        }

        // No echo in this attempt's window.
        if (attempt < maxAttempts)
        {
            qWarning().noquote()
                << "sendFrameBlockingWithEcho: NO ECHO"
                << "(attempt" << attempt << "/" << maxAttempts << ") — retrying"
                << describeFrame(frame);
        }
    }

    qWarning().noquote()
        << "sendFrameBlockingWithEcho: NO ECHO after"
        << maxAttempts << "attempts: " << describeFrame(frame);
    return false;
}

// ---------------------------------------------------------------------------
// sendFrameQueuedWithEcho — queued frame dispatch with Modbus echo
// verification (UI-thread safe, used by disconnect() stop sequence).
//
// Unlike sendFrameBlockingWithEcho (WriteValueAsync + AsyncStatus), this
// method uses sendRawFrameQueued (WriteValueWithoutResponse — a synchronous
// COM call with NO apartment-bound completion callback). Delivery is
// verified at the protocol level: the F21S firmware mirrors every accepted
// write on the FFB2 notify channel, and we poll m_notifySeq for the
// verbatim echo.
//
// This avoids the WinRT "Canceled" false-negative: WriteValueAsync reports
// AsyncStatus=1 (Canceled) even when the frame physically left the radio,
// because the Completed callback is bound to the COM apartment where the
// GattCharacteristic was created (UI/STA thread) and may not fire correctly
// when pumped from a different context.
//
// Retries indefinitely until the echo is confirmed or globalTimeoutMs is
// exhausted (default 10 s). Each retry re-dispatches the frame via
// sendRawFrameQueued and waits up to 300 ms for the echo.
// ---------------------------------------------------------------------------
bool FredorchF21sController::sendFrameQueuedWithEcho(const std::vector<uint8_t>& frame,
                                                     int globalTimeoutMs)
{
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        return false;
    }
    logFrame(frame);

    // Build the expected Modbus echo (same logic as sendFrameInternal).
    std::vector<uint8_t> expected;
    if (frame.size() >= 8 && frame[0] == 0x01)
    {
        const uint8_t fn = frame[1];
        if (fn == 0x06)
        {
            expected = frame;
        }
        else if (fn == 0x10)
        {
            expected.assign(frame.begin(), frame.begin() + 6);
            const uint16_t crc = modbusCrc16(expected.data(), expected.size());
            expected.push_back(static_cast<uint8_t>(crc & 0xFF));
            expected.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
        }
    }

    const bool verify = !expected.empty()
        && m_echoVerifyEnabled.load(std::memory_order_acquire);

    if (!verify)
    {
        // No echo expected (YXLinksSPP firmware) — just do a queued write.
        return m_bleManager->sendRawFrameQueued(frame);
    }

    // Purge stale echoes for this register (e.g. from prior retransmits)
    // so they cannot falsely confirm this write.
    const uint16_t reg = (frame.size() >= 4)
        ? (static_cast<uint16_t>(frame[2]) << 8) | frame[3] : 0;
    {
        std::lock_guard l(m_playStateMtx);
        purgeEchoesForReg(reg);
    }

    const auto globalDeadline = std::chrono::steady_clock::now()
                               + std::chrono::milliseconds(globalTimeoutMs);
    int attempt = 0;

    while (true)
    {
        ++attempt;
        const uint64_t seqBefore = m_notifySeq.load(std::memory_order_acquire);

        if (!m_bleManager->sendRawFrameQueued(frame))
        {
            qWarning().noquote()
                << "sendFrameQueuedWithEcho: queued write failed"
                << "(attempt" << attempt << ")" << describeFrame(frame);
            // Link may have been torn down — bail immediately.
            if (!m_bleManager->isConnected())
            {
                return false;
            }
            // Small pause before retry (let the radio settle).
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (std::chrono::steady_clock::now() >= globalDeadline)
            {
                break;
            }
            continue;
        }

        // Pump Qt events and poll for echo (300 ms window per attempt).
        const auto echoDeadline = std::chrono::steady_clock::now()
                                 + std::chrono::milliseconds(300);
        bool echoFound = false;
        while (std::chrono::steady_clock::now() < echoDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

            if (m_notifySeq.load(std::memory_order_acquire) > seqBefore)
            {
                std::lock_guard l(m_playStateMtx);
                if (consumeEcho(expected))
                {
                    echoFound = true;
                    break;
                }
            }
        }

        if (echoFound)
        {
            if (attempt > 1)
            {
                qDebug().noquote()
                    << "sendFrameQueuedWithEcho: echo confirmed after"
                    << attempt << "attempts" << describeFrame(frame);
            }
            return true;
        }

        // No echo this attempt — check global timeout before retrying.
        if (std::chrono::steady_clock::now() >= globalDeadline)
        {
            break;
        }
        // Brief inter-retry gap (UART settle margin).
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    qWarning().noquote()
        << "sendFrameQueuedWithEcho: NO ECHO after"
        << attempt << "attempts (" << globalTimeoutMs << "ms budget)"
        << describeFrame(frame);
    return false;
}

// ---------------------------------------------------------------------------
// unifiedSendAndConfirm — unified send + async-confirm phase (worker only)
//
// Replaces the old two-phase design (sendFramesNonBlocking +
// processUnconfirmedFrames). Instead of sending a whole batch first and only
// confirming it on the NEXT worker wake, this single method drives TWO queues
// in one interleaved loop so that retransmissions happen as soon as their echo
// window expires — even while a new batch is still being dispatched:
//
//   * sendQueue       — the NEW frames passed in for this iteration (normal).
//   * retransmitQueue — frames pulled from m_unconfirmed whose echo window
//                       (ECHO_LOSS_TIMEOUT_MS) has expired and which still
//                       have retries left (top priority).
//
// Each loop pass does:
//   Phase A: under m_playStateMtx, scan m_notifyHistory for echoes of every
//            unconfirmed frame. A matched echo erases the frame (and its
//            m_slotAckLedger entry). A frame whose echo window has expired is
//            moved into retransmitQueue (carrying its retryCount and
//            firstSentAtMs), or a global-deadline / retries-exhausted condition
//            declares a critical failure.
//   Phase B: transmit at most ONE frame per pass — a PRIORITY retransmit if
//            one is pending, otherwise the next new frame — always spaced by
//            INTER_FRAME_GAP_MS from the last actual radio write (m_lastTxMs).
//
// When neither queue has work but m_unconfirmed still holds frames within
// their echo window, the loop sleeps exactly until the earliest timeout and
// re-enters Phase A (no busy-wait, no overshoot). The method returns once both
// queues are empty and m_unconfirmed has drained or a critical failure stops
// the device.
//
// Cross-batch invariant (preserved): a NEW (non-retry) write must not target a
// register whose previous batch's echo has not arrived yet (m_slotAckLedger).
//
// Return contract: true = OK (everything dispatched + drained, no critical);
// false = a critical delivery failure occurred (hard BLE write failure, 2000 ms
// global deadline exceeded, or all retransmits exhausted) — the method has
// already set m_batchRetryFailed and called stop().
// ---------------------------------------------------------------------------
bool FredorchF21sController::unifiedSendAndConfirm(std::vector<std::vector<uint8_t>> frames)
{
    if (!m_bleManager || !m_bleManager->isConnected())
        return false;

    const bool verify = m_echoVerifyEnabled.load(std::memory_order_acquire);

    // Normal queue: the NEW frames for this iteration (dispatched in order).
    std::deque<std::vector<uint8_t>> sendQueue(frames.begin(), frames.end());
    // Top-priority queue: retransmits pulled from m_unconfirmed on timeout.
    std::deque<UnconfirmedFrame> retransmitQueue;

    // Sleep until INTER_FRAME_GAP_MS has elapsed since the last actual radio
    // write (m_lastTxMs is stamped by noteTx() inside logFrame). Guarantees a
    // uniform inter-TX gap for BOTH new frames and retransmits.
    auto waitForTxGap = [this]()
    {
        const int64_t lastTx = m_lastTxMs.load(std::memory_order_acquire);
        if (lastTx != 0)
        {
            const int64_t elapsed = nowMs() - lastTx;
            if (elapsed < INTER_FRAME_GAP_MS)
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(INTER_FRAME_GAP_MS - elapsed));
        }
    };

    // Compute the expected echo + target register for a write frame.
    auto computeEcho = [verify](const std::vector<uint8_t>& frame,
                                uint16_t& regAddress) -> std::vector<uint8_t>
    {
        std::vector<uint8_t> expectedEcho;
        regAddress = 0;
        if (verify && frame.size() >= 8 && frame[0] == 0x01)
        {
            const uint8_t fn = frame[1];
            const uint16_t reg = (static_cast<uint16_t>(frame[2]) << 8) | frame[3];
            if (fn == 0x06)
            {
                expectedEcho = frame;
                regAddress = reg;
            }
            else if (fn == 0x10)
            {
                expectedEcho.assign(frame.begin(), frame.begin() + 6);
                const uint16_t crc = modbusCrc16(expectedEcho.data(), expectedEcho.size());
                expectedEcho.push_back(static_cast<uint8_t>(crc & 0xFF));
                expectedEcho.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
                regAddress = reg;
            }
        }
        return expectedEcho;
    };

    // Critical-failure epilogue: flag the batch, stop the device, drain state.
    auto declareCritical = [this]()
    {
        m_batchRetryFailed.store(true, std::memory_order_release);
        stop();
        {
            std::lock_guard l(m_playStateMtx);
            m_unconfirmed.clear();
            m_slotAckLedger.clear();
        }
    };

    while (true)
    {
        // -----------------------------------------------------------------
        // Phase A: echo matching + timeout detection (under m_playStateMtx).
        // -----------------------------------------------------------------
        bool criticalFail = false;
        {
            std::lock_guard l(m_playStateMtx);
            const int64_t now = nowMs();
            for (auto it = m_unconfirmed.begin(); it != m_unconfirmed.end(); )
            {
                // Match an echo against this frame's expectedEcho.
                bool matched = consumeEcho(it->expectedEcho);
                if (matched)
                {
                    qDebug().noquote()
                        << "[ECHO] Fredorch: confirmed @" << regHex(it->regAddress)
                        << "(+" << (now - it->sentAtMs) << "ms"
                        << ", retries=" << it->retryCount << ")";
                    if (it->regAddress != 0)
                        m_slotAckLedger.erase(it->regAddress);
                    it = m_unconfirmed.erase(it);
                    continue;
                }

                // Global per-frame deadline (2000 ms since the FIRST send).
                if (now - it->firstSentAtMs >= 2000)
                {
                    qWarning().noquote()
                        << "[ECHO] Fredorch: global deadline (2000ms) exceeded for @"
                        << regHex(it->regAddress) << "(critical)";
                    criticalFail = true;
                    break;
                }

                // Echo window expired: retransmit (priority queue) or critical.
                if (now - it->sentAtMs >= ECHO_LOSS_TIMEOUT_MS)
                {
                    if (it->retryCount < 2)
                    {
                        it->retryCount++;
                        retransmitQueue.push_back(*it);
                        // Log BEFORE erase: after deque::erase the iterator
                        // is invalidated and touching *it would be UB.
                        qWarning().noquote()
                            << "[ECHO] Fredorch: @" << regHex(it->regAddress)
                            << "echo not received — retransmitting (retry "
                            << it->retryCount << "/2)"
                            << describeFrame(it->frame);
                        // Reassign the iterator returned by erase: the old
                        // one is invalidated and the next loop iteration
                        // (continue -> it != end check) would read garbage.
                        it = m_unconfirmed.erase(it);
                        continue;
                    }
                    else
                    {
                        qWarning().noquote()
                            << "[ECHO] Fredorch: @" << regHex(it->regAddress)
                            << "all retransmits exhausted (critical)";
                        criticalFail = true;
                        break;
                    }
                }
                ++it;
            }
        }

        if (criticalFail)
        {
            declareCritical();
            retransmitQueue.clear();
            sendQueue.clear();
            return false;
        }

        // -----------------------------------------------------------------
        // Phase B: transmit at most ONE frame per pass — priority first.
        // -----------------------------------------------------------------
        if (!retransmitQueue.empty())
        {
            UnconfirmedFrame uf = retransmitQueue.front();
            retransmitQueue.pop_front();

            waitForTxGap();

            // Late-echo re-check: the echo may have arrived on the BLE thread
            // DURING waitForTxGap (up to 40 ms after Phase A decided it was
            // lost). Re-scan before writing — a false retransmit costs ~140 ms
            // (gap + echo window), this check costs < 0.2 ms.
            {
                std::lock_guard l(m_playStateMtx);
                if (consumeEcho(uf.expectedEcho))
                {
                    qDebug().noquote()
                        << "[ECHO] Fredorch: confirmed @" << regHex(uf.regAddress)
                        << "(late, post-gap — retransmit skipped"
                        << ", +" << (nowMs() - uf.sentAtMs) << "ms)";
                    if (uf.regAddress != 0)
                        m_slotAckLedger.erase(uf.regAddress);
                    // Frame confirmed: drop the retransmit, continue the loop
                    // (other retransmits / new frames may still be pending).
                    continue;
                }
                // Purge any stale history entry for this register so it cannot
                // falsely confirm the fresh retransmit below.
                purgeEchoesForReg(uf.regAddress);
            }

            if (!m_bleManager->sendRawFrameQueued(uf.frame))
            {
                qWarning().noquote()
                    << "[ECHO] Fredorch: retransmit BLE write failed for @"
                    << regHex(uf.regAddress) << "(critical)";
                declareCritical();
                return false;
            }
            logFrame(uf.frame);
            uf.sentAtMs = nowMs();
            // Re-arm the echo window: push back onto m_unconfirmed (worker-only).
            {
                std::lock_guard l(m_playStateMtx);
                m_unconfirmed.push_back(std::move(uf));
            }
        }
        else if (!sendQueue.empty())
        {
            std::vector<uint8_t> frame = sendQueue.front();
            sendQueue.pop_front();

            uint16_t regAddress = 0;
            std::vector<uint8_t> expectedEcho = computeEcho(frame, regAddress);

            // Cross-batch invariant: a NEW write to a register that a
            // previous (unconfirmed) batch is still waiting on is a conflict.
            // Exception 1 — loop register (0x006A) is fire-and-forget:
            // repeated writes are intentional (2x for reliability) and must
            // NOT trigger critical.
            // Exception 2 — identical write (same register + same value,
            // i.e. identical expected echo) is already in flight: the pending
            // frame puts the device into exactly this state, so merging it
            // saves a TX slot. The pending frame keeps full ownership of the
            // retry budget for this register. No TX has happened yet in this
            // pass, so a plain skip is safe.
            if (!expectedEcho.empty() && m_slotAckLedger.count(regAddress)
                && regAddress != REG_LOOP)
            {
                if (m_slotAckLedger.at(regAddress) == expectedEcho)
                {
                    qDebug().noquote()
                        << "[PIPELINE] Fredorch: duplicate write to @" << regHex(regAddress)
                        << "(same value already unconfirmed) — merged, skipped";
                    continue;
                }
                qWarning().noquote()
                    << "[PIPELINE] Fredorch: non-retry write to unconfirmed register"
                    << regHex(regAddress) << "(cross-batch, critical)";
                declareCritical();
                return false;
            }

            // Purge stale echoes for this register (e.g. from prior retransmits
            // of an already-confirmed write) so they cannot falsely confirm the
            // fresh write.
            if (!expectedEcho.empty())
            {
                std::lock_guard l(m_playStateMtx);
                purgeEchoesForReg(regAddress);
            }

            waitForTxGap();
            if (!m_bleManager->sendRawFrameQueued(frame))
            {
                return false;
            }
            logFrame(frame);

            // Loop register (0x006A) is fire-and-forget: no echo retransmit.
            if (!expectedEcho.empty() && regAddress != REG_LOOP)
            {
                const int64_t sentAt = nowMs();
                UnconfirmedFrame uf{
                    frame,           // frame bytes (for retransmit)
                    expectedEcho,    // expected echo
                    regAddress,      // ledger key
                    sentAt,          // sentAtMs (this frame's write)
                    sentAt,          // firstSentAtMs
                    0                // retryCount
                };
                {
                    std::lock_guard l(m_playStateMtx);
                    m_unconfirmed.push_back(std::move(uf));
                }
                m_slotAckLedger[regAddress] = expectedEcho;
            }
            // Frames without expected echo (ping, loop, etc.) are confirmed at send.
        }
        else
        {
            // Both queues are empty: every new frame has been dispatched and
            // every due retransmit has been sent. Frames that are still inside
            // their echo window (m_unconfirmed) are matched / retransmitted on
            // a LATER worker wake: the worker loop calls unconfirmedWaitTimeout()
            // which sleeps exactly until the earliest unconfirmed echo expires,
            // and its cv predicate wakes it immediately on any new command.
            // No in-function blocking sleep is required (and one would mask
            // STOP / INIT / new batches).
            return true;
        }
    }
}

// ---------------------------------------------------------------------------
// unconfirmedWaitTimeout — adaptive cv.wait_for duration (worker thread only)
//
// Returns 200 ms when no frames are awaiting echo, or the time until the
// oldest unconfirmed frame's echo window expires (minimum 1 ms). This
// ensures the worker wakes up EXACTLY at the ECHO_LOSS_TIMEOUT_MS boundary
// for loss detection, without polling.
// ---------------------------------------------------------------------------
bool FredorchF21sController::consumeEcho(const std::vector<uint8_t>& expected)
{
    // Caller MUST hold m_playStateMtx. Scan newest-first so the most recent
    // echo for a (register, qty) pair is the one consumed.
    for (auto it = m_notifyHistory.end(); it != m_notifyHistory.begin(); )
    {
        --it;
        if (it->data.size() < expected.size())
            continue;
        bool match = true;
        for (size_t k = 0; k < expected.size(); ++k)
        {
            if (it->data[k] != expected[k])
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            m_notifyHistory.erase(it);
            return true;
        }
    }
    return false;
}

void FredorchF21sController::purgeEchoesForReg(uint16_t reg)
{
    // Caller MUST hold m_playStateMtx. Remove ALL history entries whose
    // Modbus register address (bytes[2..3]) equals `reg`. Called before a new
    // write to that register so stale echoes from prior (re)transmits cannot
    // falsely confirm the fresh write.
    for (auto it = m_notifyHistory.begin(); it != m_notifyHistory.end(); )
    {
        if (it->data.size() >= 4 && it->data[0] == 0x01 &&
            static_cast<uint16_t>((static_cast<uint16_t>(it->data[2]) << 8)
                                  | it->data[3]) == reg)
        {
            it = m_notifyHistory.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

std::chrono::milliseconds FredorchF21sController::unconfirmedWaitTimeout() const
{
    if (m_unconfirmed.empty())
        return std::chrono::milliseconds(200);

    const int64_t now = nowMs();
    int64_t minRemaining = INT64_MAX;
    for (const auto& uf : m_unconfirmed)
    {
        const int64_t remaining = (uf.sentAtMs + ECHO_LOSS_TIMEOUT_MS) - now;
        if (remaining < minRemaining)
            minRemaining = remaining;
    }
    return std::chrono::milliseconds(std::max<int64_t>(1, minRemaining));
}

// ---------------------------------------------------------------------------
// sendInitSequence — Program Mode init (0x64=1, 0x6A=0, 0x69=0, placeholder step)
//
// Mirrors the buttplug fredorch.rs initializer (mode -> record -> program a
// "move to position 0 at speed 5" placeholder step). Each frame is dispatched
// via sendFrameInternal (fire-and-forget + settle-drain), so the frames are
// serialized: the previous packet has left the radio before the next one is
// dispatched and no inter-frame sleeps are needed.
// ---------------------------------------------------------------------------
void FredorchF21sController::sendInitSequence()
{
    if (!m_bleManager || !m_bleManager->isConnected())
    {
        qWarning() << "FredorchF21sController::sendInitSequence: not connected";
        return;
    }

    // Reset play/loop state: the init sequence ends with Play OFF.
    m_playing.store(false);
    m_lastLoopOn.store(false);

    // 1. Enter Program Mode: 01 06 00 64 00 01 [CRC]
    auto modeFrame = buildWriteSingleRegister(REG_MODE_SELECT, 0x0001);
    bool ok1 = sendFrameInternal(modeFrame);
    qDebug().noquote() << "Fredorch init[1/4]: mode=Program, ok="
                       << (ok1 ? "yes" : "NO");

    // 2. Loop OFF: 01 06 00 6A 00 00 [CRC]
    auto loopFrame = buildWriteSingleRegister(REG_LOOP, 0x0000);
    bool ok2 = sendFrameInternal(loopFrame);
    qDebug().noquote() << "Fredorch init[2/4]: loop=Off, ok="
                       << (ok2 ? "yes" : "NO");

    // 3. Record/Stop state: 01 06 00 69 00 00 [CRC]
    auto recordFrame = buildWriteSingleRegister(REG_PLAY_RECORD, 0x0000);
    bool ok3 = sendFrameInternal(recordFrame);
    qDebug().noquote() << "Fredorch init[3/4]: record/stop, ok="
                       << (ok3 ? "yes" : "NO");

    // 4. Program a placeholder step (pos 0, speed 5) so the program memory
    //    is defined before the first moveTo() (matches the buttplug
    //    "Program the device to move to position 0 at speed 5" init frame).
    auto stepFrame = buildStepFrame(0, 5);
    bool ok4 = sendFrameInternal(stepFrame);
    qDebug().noquote() << "Fredorch init[4/4]: placeholder step (pos=0, speed=5), ok="
                       << (ok4 ? "yes" : "NO");

    if (!ok1 || !ok2 || !ok3 || !ok4)
    {
        qWarning() << "FredorchF21sController::sendInitSequence: one or more frames failed";
    }

    // Signal connectWithAddress() that this init pass has finished
    // dispatching (the GATT completions of these frames are either
    // already reported or about to be reported — the caller then also
    // drains inFlightWriteCount before evaluating the failure counter).
    m_initSeqDone.fetch_add(1, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Frame builders (instance methods, use m_config for step encoding choice)
// ---------------------------------------------------------------------------

// Stop frame: 01 06 00 69 00 00 [CRC]
std::vector<uint8_t> FredorchF21sController::buildStopFrame() const
{
    return buildWriteSingleRegister(REG_PLAY_RECORD, 0x0000);
}

// Play frame: 01 06 00 69 00 01 [CRC]
std::vector<uint8_t> FredorchF21sController::buildPlayFrame() const
{
    return buildWriteSingleRegister(REG_PLAY_RECORD, 0x0001);
}

// Step frame — two encodings:
//   Block (default):  01 10 00 6B 00 05 0A [spdOut] [spdIn] [posIn] [posOut] [repeat] [CRC]  (19 bytes)
//                    — the only encoding documented in stpihkal #131.
//   Packed (experimental): 01 06 00 6B [posHi] [speedLo] [CRC]  (8 bytes)
//                    — undocumented; writes only the first register (0x6B) of
//                    the 5-register step block, leaving posIn/posOut stale.
std::vector<uint8_t> FredorchF21sController::buildStepFrame(int pos, int speed) const
{
    if (m_config.useStepBlock)
    {
        // 5-register block (fn 0x10):
        //   speedOut = speed, speedIn = speed,
        //   posIn = pos, posOut = pos (equal endpoints = "move to pos and
        //   hold" — exactly what buttplug fredorch.rs and the stpihkal #131
        //   captures use, e.g. "90 00 90 00" = "Move to 144 at speed 5"),
        //   repeat = 1.
        return buildStepBlock(static_cast<uint8_t>(speed),
                              static_cast<uint8_t>(speed),
                              static_cast<uint16_t>(pos),
                              static_cast<uint16_t>(pos),
                              1);
    }
    else
    {
        // Packed single register (fn 0x06):
        //   Value = (pos << 8) | speed
        //   pos is in the upper byte, speed in the lower byte.
        const uint16_t value = (static_cast<uint16_t>(pos) << 8)
                             | static_cast<uint16_t>(speed);
        return buildWriteSingleRegister(REG_STEP_BLOCK, value);
    }
}

// ---------------------------------------------------------------------------
// Static Modbus helpers
// ---------------------------------------------------------------------------

uint16_t FredorchF21sController::modbusCrc16(const uint8_t* data, size_t len)
{
    // CRC-16/MODBUS polynomial 0xA001 (reflected).
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= static_cast<uint16_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit)
        {
            if (crc & 0x0001)
            {
                crc >>= 1;
                crc ^= 0xA001;
            }
            else
            {
                crc >>= 1;
            }
        }
    }
    return crc;
}

std::vector<uint8_t> FredorchF21sController::buildWriteSingleRegister(
    uint16_t regAddr, uint16_t value)
{
    // Modbus RTU Write Single Register (fn 0x06):
    //   01 06 [RegHi] [RegLo] [ValHi] [ValLo] [CRCLo] [CRCHi]  (8 bytes)
    std::vector<uint8_t> frame;
    frame.reserve(8);
    frame.push_back(0x01);
    frame.push_back(0x06);
    frame.push_back(static_cast<uint8_t>((regAddr >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(regAddr & 0xFF));
    frame.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(value & 0xFF));

    const uint16_t crc = modbusCrc16(frame.data(), frame.size());
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));

    return frame;
}

std::vector<uint8_t> FredorchF21sController::buildStepBlock(
    uint8_t speedOut, uint8_t speedIn,
    uint16_t posIn, uint16_t posOut,
    uint16_t repeat,
    uint16_t startReg)
{
    // Modbus RTU Write Multiple Registers (fn 0x10):
    //   01 10 [regHi] [regLo] 00 05 0A [spdOutHi] [spdOutLo] [spdInHi] [spdInLo]
    //   [posInHi] [posInLo] [posOutHi] [posOutLo] [repHi] [repLo]
    //   [CRCLo] [CRCHi]  (19 bytes)
    std::vector<uint8_t> frame;
    frame.reserve(19);
    frame.push_back(0x01);
    frame.push_back(0x10);
    frame.push_back(static_cast<uint8_t>((startReg >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(startReg & 0xFF));
    frame.push_back(0x00); frame.push_back(0x05);  // quantity = 5
    frame.push_back(0x0A);                        // byte count = 10
    // 5 registers x 2 bytes:
    frame.push_back(0x00); frame.push_back(speedOut);
    frame.push_back(0x00); frame.push_back(speedIn);
    frame.push_back(static_cast<uint8_t>((posIn >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(posIn & 0xFF));
    frame.push_back(static_cast<uint8_t>((posOut >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(posOut & 0xFF));
    frame.push_back(static_cast<uint8_t>((repeat >> 8) & 0xFF));
    frame.push_back(static_cast<uint8_t>(repeat & 0xFF));

    const uint16_t crc = modbusCrc16(frame.data(), frame.size());
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));

    return frame;
}


// ---------------------------------------------------------------------------
// buildBatchStepTableFrame — builds the sequence of fn 0x10 (Write Multiple
// Registers) frames that program a multi-step "spline" into the F21S
// program-memory slots starting at 0x006B:
//
//   slot i lives at register 0x006B + i * STEP_SLOT_STRIDE and holds:
//     [speedOut] [speedIn] [posIn] [posOut] [repeat]
//
// Firmware execution model (stpihkal #131 + HW tests):
//   - the program runs slot by slot in address order;
//   - a slot with repeat == 0 is the STOP MARKER: the firmware halts the
//     program at that slot without executing it;
//   - a slot with repeat != 0 executes, then the firmware advances to the
//     next slot (a repeat != 0 in a trailing garbage slot is what caused
//     the old "7 wild repeats" bug).
//
// Batch mapping:
//   N steps -> N slots, each carrying all four parameters in register
//             write order: [speed1->speedOut] [speed2->speedIn]
//             [pos1->posIn] [pos2->posOut], repeat = 1.
//             A zero pos or speed is a valid value (speed 0 = slowest,
//             pos 0 = home position).
//   + ONE all-zero terminator slot (speed 0, pos 0, repeat = 0) so the
//     firmware stops cleanly after the last step instead of reading
//     garbage registers (gated by STEP_TERMINATOR_ON, currently false).
//
// IMPORTANT: speed = 0 is the SLOWEST move (not zero/none), and pos = 0
// means home position. The terminator works because the firmware stops
// at repeat == 0 without executing the slot.
//
// Play (0x69) and Loop (0x6A) are intentionally NOT part of these frames;
// the worker sends them as separate fn 0x06 frames.
// ---------------------------------------------------------------------------
std::vector<std::vector<uint8_t>> FredorchF21sController::buildBatchStepTableFrame(
    const std::vector<FredorchMoveSteps>& steps, int slotOffset)
{
    std::vector<std::vector<uint8_t>> frames;
    frames.reserve(steps.size() + 1);

    const int n = static_cast<int>(steps.size());
    if (n == 0)
    {
        // Empty batch: single no-op slot (speed 0, pos 0, repeat 1).
        frames.push_back(buildStepBlock(0, 0, 0, 0, 1));
        return frames;
    }

    for (int i = 0; i < n; ++i)
    {
        const uint16_t startReg =
            static_cast<uint16_t>(REG_STEP_BLOCK + (slotOffset + i) * STEP_SLOT_STRIDE);

        // Map the user parameters to the register write order:
        //   [speed1->speedOut] [speed2->speedIn] [pos1->posIn] [pos2->posOut] [repeat]
        // All five values are sent as-is (zero is valid; repeat=0 = stop marker).
        const int posIn    = quantizePosition(steps[i].pos1);
        const int speedOut = clampSpeed(steps[i].speed1);
        const int posOut   = quantizePosition(steps[i].pos2);
        const int speedIn  = clampSpeed(steps[i].speed2);
        frames.push_back(buildStepBlock(static_cast<uint8_t>(speedOut),
                                        static_cast<uint8_t>(speedIn),
                                        static_cast<uint16_t>(posIn),
                                        static_cast<uint16_t>(posOut),
                                        static_cast<uint16_t>(steps[i].repeat),
                                        startReg));
    }

    if (n >= 2 && STEP_TERMINATOR_ON)
    {
        // Stop marker: all zeros, repeat = 0. The firmware halts the
        // program at the first slot with repeat == 0, so the motor stops
        // after the last step without any extra motion.
        const uint16_t termReg =
            static_cast<uint16_t>(REG_STEP_BLOCK + (slotOffset + n) * STEP_SLOT_STRIDE);
        frames.push_back(buildStepBlock(0, 0, 0, 0, 0, termReg));
    }

    return frames;
}

// ---------------------------------------------------------------------------
// Quantization helpers
// ---------------------------------------------------------------------------

int FredorchF21sController::quantizePosition(int pos)
{
    // Checked: only 0->150 have different locations for Fredorch F21S,
    // but Pro can have 200 according documents,
    // also pos really quantized by 10
    if (pos < 0)   pos = 0;
    // Snap to the nearest grid value (0, 10, 20, ..., 150 ...).
    const int q = (pos + 5) / 10 * 10;  // round to nearest 10
    return q;
}

int FredorchF21sController::clampSpeed(int speed)
{
    // Checked: only 0->14 have different speed results for Fredorch F21S,
     // but Pro can have 20 according documents,
    // speed == 0 is not zero it's slowest move
    if (speed < 0)  speed = 0;
    return speed;
}

// ---------------------------------------------------------------------------
// Per-type command echo-confirmation status accessors
// ---------------------------------------------------------------------------

FredorchF21sController::CmdResult FredorchF21sController::lastLoopCmdResult() const
{
    CmdResult r;
    r.gen = m_lastLoopCmdGen.load(std::memory_order_acquire);
    r.confirmed = m_lastLoopCmdConfirmed.load(std::memory_order_acquire);
    return r;
}

FredorchF21sController::CmdResult FredorchF21sController::lastPlayCmdResult() const
{
    CmdResult r;
    r.gen = m_lastPlayCmdGen.load(std::memory_order_acquire);
    r.confirmed = m_lastPlayCmdConfirmed.load(std::memory_order_acquire);
    return r;
}
