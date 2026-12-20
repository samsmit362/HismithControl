// WinRtBleManager.cpp
//
// WinRT Bluetooth LE client for Hismith / Wildolo / Fredorch hardware.
// - Synchronous connect/disconnect API for easy integration with the
//   existing sequential main loop (test_hismith / run_funscript / etc.).
// - Low-latency Writes (WriteWithoutResponse) for speed command dispatch.
// - Thread-safe via mutex + atomics; safe to call concurrently from the
//   tracking loop and the UI thread.
//
// Protocol notes (from the project spec):
//   LegacyHismith : 4-byte 0xAA packet { 0xAA, 0x04, speed, speed^0x04 }
//   HismithMini   : Modbus RTU frame (0x01, 0x10, addr 0x006B, CRC16)
//
// GATT layout (16-bit custom UUIDs, base 0000ffxx-0000-1000-8000-00805f9b34fb):
//   SERVICE_INFO_UUID (0xff90) -> CHAR_RX_MODEL (0xff96) -> model id
//   SERVICE_TX_UUID   (0xffe5) -> CHAR_TX_DATA  (0xffe9) -> PWM stream
//
// All code, logs, comments are in ENGLISH per project spec (.roo/rules/agents.md).

#include "WinRtBleManager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <future>
#include <vector>

#include <QDebug>
#include <QString>
#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>
#include <QThread>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Security.Cryptography.h>

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::Advertisement;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace winrt::Windows::Storage::Streams;

namespace
{
    // -------------------------------------------------------------------------
    // GATT UUID constants (16-bit custom UUIDs per vendor spec).
    // Full 128-bit form: 0000xxxx-0000-1000-8000-00805f9b34fb.
    // -------------------------------------------------------------------------
    static constexpr winrt::guid SERVICE_INFO_UUID{
        0xFF90, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
    static constexpr winrt::guid CHAR_RX_MODEL_UUID{
        0xFF96, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
    static constexpr winrt::guid SERVICE_TX_UUID{
        0xFFE5, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
    static constexpr winrt::guid CHAR_TX_DATA_UUID{
        0xFFE9, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};

    // -------------------------------------------------------------------------
    // Fredorch F21S / T8 GATT UUIDs (per github.com/buttplugio/stpihkal/issues/131).
    //   Service  : 0xFFB0
    //   TX char  : 0xFFB1 (Write / WriteWithoutResponse) — Modbus RTU frames
    //   Rx char  : 0xFFB2 (Notify) — telemetry / ACKs
    // Full 128-bit form: 0000xxxx-0000-1000-8000-00805f9b34fb.
    // -------------------------------------------------------------------------
    static constexpr winrt::guid FREDORCH_SERVICE_UUID{
        0xFFB0, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
    static constexpr winrt::guid FREDORCH_CHAR_TX_UUID{
        0xFFB1, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
    static constexpr winrt::guid FREDORCH_CHAR_RX_UUID{
        0xFFB2, 0x0000, 0x1000,
        {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};

    // Model identifiers (lower-case hex strings) seen in the wild on the GATT
    // FF96 RX characteristic of Legacy Hismith hardware. Anything NOT in this
    // list is treated as the "Hismith-Mini / Fredorch" Modbus variant.
    const std::vector<std::string>& legacy_models()
    {
        static const std::vector<std::string> v = {
            "1001", "1002", "1003", "2001", "3001", "1006"
        };
        return v;
    }

    // Advertisement-name keywords (lower-case) we recognize.
    // NOTE: "yxlinks" — factory Bluetooth UART-bridge module name. The
    // Fredorch F21S / T8 advertises over BLE as "YXlinksSPP" / "YXLinksSPP"
    // (dual-mode BT chip from the YX family), NOT as "Fredorch F21S".
    // Substring match is case-insensitive, so all vendor name revisions
    // (with/without suffix, different casing) are covered.
    const char* const NAME_KEYWORDS[] = { "hismith", "wildolo", "fredorch", "yxlinks" };

    inline std::string to_lower(std::string s)
    {
        for (auto& c : s)
        {
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        }
        return s;
    }

    inline bool name_matches_hismith(std::wstring_view name)
    {
        if (name.empty()) return false;
        std::string utf8;
        utf8.reserve(name.size());
        // Simple UTF-16 -> UTF-8 for the ASCII range we care about.
        for (size_t i = 0; i < name.size(); ++i)
        {
            unsigned short c = name[i];
            if (c < 0x80)
            {
                utf8.push_back((char)c);
            }
            // (non-ASCII ignored; keywords are ASCII)
        }
        utf8 = to_lower(utf8);
        for (const char* kw : NAME_KEYWORDS)
        {
            if (utf8.find(kw) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }
} // anonymous namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct WinRtBleManager::Impl
{
    // Live BLE device handle (nullptr when not connected). Held only to keep
    // the COM object alive while coroutines run; all reads/writes go through
    // characteristics. Mutated only inside connectHandshakeImpl/disconnect.
    BluetoothLEDevice device { nullptr };
    GattCharacteristic txCharacteristic { nullptr };

    // Fredorch FFB2 Rx characteristic — MUST be stored here (strong COM ref)
    // so the ValueChanged subscription survives beyond the handshake
    // coroutine. Without it the COM object is released at co_return and
    // all registered event handlers are silently destroyed.
    GattCharacteristic rxCharacteristic { nullptr };

    // Explicit GATT session (MaintainConnection=true) opened during the
    // Fredorch handshake. Held here (strong COM ref) so the driver keeps the
    // link in "active session" mode for the full lifetime of the BLE link —
    // this is what allows RequestPreferredConnectionParameters(ThroughputOptimized)
    // to be accepted instead of coming back DeviceNotAvailable (Windows
    // treats subscription-only connections as background/on-demand).
    winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattSession gattSession { nullptr };

    // Counts how many WriteValueAsync operations are currently in flight.
    // disconnectDevice waits for this to drain before dropping `device`.
    std::atomic<int> inFlightWrites { 0 };

    // -------------------------------------------------------------------------
    // Count of QUEUED (sendRawFrameQueued) writes whose Completed delegate
    // reported a non-success outcome (AsyncStatus != Completed, i.e. the
    // op was Canceled/Error, or GattCommunicationStatus != Success).
    //
    // Why: the WinRT driver can CANCEL the very first WriteWithoutResponse
    // after a cold GATT connect (observed in execution.log: the first
    // queued init frame reporting AsyncStatus: Canceled while
    // sendFrameInternal still returned "queued OK"). A lost mode=Program
    // frame leaves the F21S in Pattern mode and every subsequent moveTo()
    // is silently ignored. FredorchF21sController::connectWithAddress()
    // uses this counter (reset before the init sequence) to verify actual
    // delivery and re-run the init.
    // -------------------------------------------------------------------------
    std::atomic<int> queuedWriteFailures { 0 };

    // -------------------------------------------------------------------------
    // HARD failures only (AsyncStatus == Error, or Completed with
    // GattStatus != Success). Canceled ops are excluded: on
    // WriteWithoutResponse after a cold GATT connect the WinRT driver
    // frequently reports Canceled even though the payload was already
    // handed to the radio (observed in execution.log: device responds to
    // frames that were reported as Canceled). connectWithAddress treats
    // only hard failures as a real delivery loss that requires a retry.
    // -------------------------------------------------------------------------
    std::atomic<int> queuedWriteHardFailures { 0 };

    // -------------------------------------------------------------------------
    // Latest outstanding WriteValueAsync handle — LATEST-WINS coalescing:
    //   (a) sendSpeedCommand: if a previous write is still pending, CANCEL
    //       it before dispatching the new one, so the device is always
    //       commanded at the freshest value.  Required for 50ms speed
    //       cadence where the BLE link (7.5-15ms connection-interval)
    //       could queue two writes out of order otherwise.
    //   (b) disconnectDevice: instead of just spin-waiting on
    //       inFlightWrites (which would never reach zero if the delegate
    //       hasn't fired on this thread — see log line "2 writes still
    //       in flight after 500ms drain — abandoning"), we CANCEL the
    //       pending op directly AND pump the message queue so any
    //       remaining Completed delegates can fire.
    //
    // Stored as the concrete IAsyncOperation<T> base (cppwinrt does not expose a type-erased async handle) so we do not need
    // to name T (GattCommunicationStatus) in this struct.
    // -------------------------------------------------------------------------
    winrt::Windows::Foundation::IAsyncOperation<
        winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> pendingWrite;

    // -------------------------------------------------------------------------
    // Strict sequential write queue for sendRawFrameQueued() (protocol-framed
    // writes like Modbus sequences, e.g. Fredorch Play OFF + Step + Play ON).
    //
    // Design (sequential one-in-flight queue):
    //   - queuedFrames is a FIFO of raw frames waiting to be dispatched.
    //   - queuedInFlight holds the IAsyncOperation of the single write that
    //     is currently in flight (strong ref, so the runtime cannot GC it).
    //   - queuedDispatchPending marks that a dispatch is scheduled/running,
    //     so startNextQueuedWriteLocked() re-entrancy (the Completed
    //     callback fires on this thread and re-enters the queue) is safe.
    //
    // The NEXT WriteValueWithoutResponse is started ONLY from the previous
    // op's Completed callback. This avoids the "AsyncStatus: Canceled" quirk
    // (WinRT cancels an earlier op of the same characteristic when a new
    // write starts while the old one is still in flight) and paces frames at
    // natural driver completion instead of bundling them all at once.
    //
    // Depth 32 bounds memory; when full, new frames are dropped with a
    // warning (caller — the Fredorch worker — treats a false return as
    // "frame lost" and the next batch retries the whole sequence).
    //
    // All members guarded by m_mtx.
    // -------------------------------------------------------------------------
    static constexpr int kQueuedWritesDepth = 32;
    std::deque<std::vector<uint8_t>> queuedFrames;
    winrt::Windows::Foundation::IAsyncOperation<
        winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus>
        queuedInFlight;
    bool queuedDispatchPending { false };

    // Diagnostic state set by disconnectDevice()'s drain loop so the final
    // log line can report precise drain outcome instead of the opaque
    // "still in flight after 500ms drain — abandoning".
    int            pendingCancelledDuringDrain { 0 };
    long long      drainDurationMs             { 0 };

    // Handle for the ConnectionParametersChanged event subscription.
    // Subscribed in the handshake, released in disconnectDevice.
    // It is stored in Impl (pimpl) so the event stays attached to the device
    // for the full lifetime of the BLE link (dropping it would tear down the
    // COM handler and we would lose the negotiated-parameter log).
    winrt::event_token connectParamsToken;

    // Handle for the Fredorch FFB2 notify (ValueChanged) subscription.
    // Subscribed in connectFredorchHandshakeImpl, released in disconnectDevice.
    winrt::event_token fredorchNotifyToken;

    // Optional raw-notification callback (see setRawNotifyCallback in the
    // header). Guarded by m_mtx. Invoked from the FFB2 ValueChanged handler
    // for every notification payload (in addition to the log line).
    RawNotifyCallback rawNotifyCallback;

    // Dedicated BLE thread — all WinRT GATT objects are created on this
    // thread (STA), so ValueChanged callbacks are continuously delivered
    // while exec() runs. Never nullptr after construction.
    QThread* bleThread = nullptr;
};

// ---------------------------------------------------------------------------
// QThread::exec() is protected, so it cannot be referenced from connect()
// directly; this subclass enters the event loop via run() instead.
// ---------------------------------------------------------------------------
class BleThread : public QThread
{
public:
    // QThread constructors are protected; expose a public one.
    explicit BleThread(QObject* parent = nullptr) : QThread(parent) {}
    void run() override { exec(); }
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
WinRtBleManager::WinRtBleManager(QObject* parent)
    : QObject(parent), pimpl(std::make_unique<Impl>())
{
    // Create a dedicated QThread that will serve as the apartment (STA)
    // context for all WinRT GATT operations. The thread runs exec() so
    // that ValueChanged event callbacks are delivered continuously without
    // requiring manual processEvents() calls from arbitrary threads.
    pimpl->bleThread = new BleThread(nullptr);
    this->moveToThread(pimpl->bleThread);
    pimpl->bleThread->start();
}

WinRtBleManager::~WinRtBleManager()
{
    // Force-close any open GATT link before the Impl is destroyed so that
    // in-flight writes don't dereference a torn-down lambda capture.
    disconnectDevice();

    // Stop the dedicated BLE thread. quit() is thread-safe (posts a QEvent).
    // Guard against self-wait if the destructor happens to run on bleThread.
    if (QThread::currentThread() != pimpl->bleThread)
    {
        pimpl->bleThread->quit();
        pimpl->bleThread->wait(3000);
    }
    delete pimpl->bleThread;
    pimpl->bleThread = nullptr;
}

// ---------------------------------------------------------------------------
// Phase 1: findHismithDevices — scan WITHOUT holding any device
// ---------------------------------------------------------------------------
std::vector<BleDeviceInfo>
WinRtBleManager::findHismithDevices(int timeout_ms, const QString& matchName)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doFindHismithDevices(timeout_ms, matchName);
    if (!pimpl->bleThread->isRunning())
        return {};
    std::vector<BleDeviceInfo> result;
    QMetaObject::invokeMethod(this, [this, &result, timeout_ms, &matchName]() {
        result = doFindHismithDevices(timeout_ms, matchName);
    }, Qt::BlockingQueuedConnection);
    return result;
}

std::vector<BleDeviceInfo>
WinRtBleManager::doFindHismithDevices(int timeout_ms, const QString& matchName)
{
    if (timeout_ms <= 0)
    {
        return {};
    }

    struct Entry { QString name; uint64_t address = 0; };
    std::vector<Entry> entries;
    std::mutex localMtx;

    QEventLoop loop;

    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);

    auto watcher = BluetoothLEAdvertisementWatcher();
    watcher.ScanningMode(BluetoothLEScanningMode::Active);

    watcher.Received([this, &entries, &localMtx, &loop, &matchName](
        const BluetoothLEAdvertisementWatcher&,
        const BluetoothLEAdvertisementReceivedEventArgs& args)
    {
        const uint64_t address = args.BluetoothAddress();
        if (address == 0) return;

        const auto adv = args.Advertisement();
        const auto localName = adv.LocalName();
        if (localName.empty()) return;

        std::wstring nameStr(localName.data(), localName.size());
        if (!name_matches_hismith(nameStr))
        {
            return;
        }

        const QString qName = QString::fromWCharArray(nameStr.c_str());

        std::lock_guard l(localMtx);
        for (const auto& e : entries)
        {
            if (e.address == address)
            {
                return; // dedup by MAC — first sighting wins
            }
        }
        entries.push_back({ qName, address });

        // Early exit: if a specific target name was requested and this
        // device matches, stop scanning immediately.
        if (!matchName.isEmpty()
            && qName.compare(matchName, Qt::CaseInsensitive) == 0)
        {
            QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
        }
    });

    watcher.Start();

    timer.start(timeout_ms);

    loop.exec(QEventLoop::ExcludeUserInputEvents | QEventLoop::WaitForMoreEvents);

    watcher.Stop();

    std::vector<BleDeviceInfo> out;
    out.reserve(entries.size());
    std::lock_guard l(localMtx);
    for (const auto& e : entries)
    {
        out.push_back({ e.name, e.address });
    }

    if (out.empty())
    {
        qDebug() << "findHismithDevices: no Hismith/Wildolo/Fredorch "
                 << "advertisement seen in" << timeout_ms << "ms";
    }
    return out;
}

// ---------------------------------------------------------------------------
// Core coroutine — handshake.
//
// Signature notes:
// - `self` is captured by RAW pointer. This is safe because WinRtBleManager
//   is the app-lifetime singleton owned by MainWindow, and the only code path
//   that destroys it also drains in-flight operations first.
// - `out_promise` is set_value'd exactly once, whether success or failure.
// ---------------------------------------------------------------------------
// out_promise is a shared_ptr so that the coroutine's `complete()` lambda
// can keep it alive past the caller's scope. Without this, if the caller
// hits the timeout path and `return`s, the stack-local std::promise<>
// is destroyed; a later coroutine resume calling set_value() on the
// dead promise would dereference a freed std::mutex (Access Violation).
using HandshakePromise = std::shared_ptr<std::promise<bool>>;

// ---------------------------------------------------------------------------
// Best-effort low-latency connection-parameter request (Win11 SDK 22000+).
//
// Why a helper with retry: firing the request right after
// FromBluetoothAddressAsync() frequently returns DeviceNotAvailable (status 2)
// because the physical link is not yet up at that point (observed in
// execution.log: request fired 438ms before the GATT services were resolvable).
// By the end of the handshake (services + FFB2 CCCD written) the link is
// proven up, so a request at that point succeeds.
//
// The helper retries up to 3 times at 150ms intervals to cover the
// "device link OK but firmware still processing" window and is fully
// non-fatal: the link works either way, just with a wider default interval.
// ---------------------------------------------------------------------------
static void requestThroughputOptimized(const BluetoothLEDevice& device,
                                       const char* tag)
{
    constexpr int kAttempts   = 3;
    constexpr int kRetryGapMs = 150;
    for (int attempt = 1; attempt <= kAttempts; ++attempt)
    {
        try
        {
            const auto request = device.RequestPreferredConnectionParameters(
                BluetoothLEPreferredConnectionParameters::ThroughputOptimized());
            const auto status = request.Status();
            qInfo().noquote()
                << tag << ": ThroughputOptimized attempt" << attempt
                << "status:" << static_cast<int>(status)
                << "(0=Unspecified, 1=Success, 2=DeviceNotAvailable, 3=AccessDenied)";
            if (status == BluetoothLEPreferredConnectionParametersRequestStatus::Success)
                return;
        }
        catch (const winrt::hresult_error& ex)
        {
            qWarning().noquote()
                << tag << ": RequestPreferredConnectionParameters threw (attempt"
                << attempt << "):"
                << QString::fromWCharArray(ex.message().c_str());
        }
        if (attempt < kAttempts)
            std::this_thread::sleep_for(std::chrono::milliseconds(kRetryGapMs));
    }
}

// Subscribes the ConnectionParametersChanged event so that a successful
// ThroughputOptimized request is visible in the log (and a firmware-side
// rejection of the parameter exchange is not silently swallowed).
// Reuses impl->connectParamsToken (only one device is connected at a time,
// so a single token slot is sufficient).
static void subscribeConnectionParametersChanged(const BluetoothLEDevice& device,
                                                 WinRtBleManager::Impl* impl,
                                                 const char* tag)
{
    try
    {
        impl->connectParamsToken = device.ConnectionParametersChanged(
            [tag](const BluetoothLEDevice& dev,
                  winrt::Windows::Foundation::IInspectable const&)
            {
                try
                {
                    const auto devName = dev.Name();
                    qInfo().noquote()
                        << tag << ": ConnectionParametersChanged fired — the link"
                        << "re-negotiated its Connection Interval (device:"
                        << (devName.empty() ? winrt::hstring(L"<unnamed>") : devName)
                        << "). Empirical write latency is the real signal:"
                        << " if echo RTT dropped to ~15-30ms the request was"
                        << "accepted; if it stayed ~100-200ms the firmware kept"
                        << "its wider profile and the request was ignored.";
                }
                catch (const winrt::hresult_error& ex)
                {
                    qWarning().noquote()
                        << tag << ": ConnectionParametersChanged WinRT exception:"
                        << QString::fromWCharArray(ex.message().c_str());
                }
                catch (const std::exception& ex)
                {
                    qWarning().noquote()
                        << tag << ": ConnectionParametersChanged C++ exception:"
                        << ex.what();
                }
                catch (...)
                {
                    qWarning() << tag << ": ConnectionParametersChanged unknown exception";
                }
            });
        qDebug().noquote() << tag << ": ConnectionParametersChanged subscribed";
    }
    catch (const winrt::hresult_error& ex)
    {
        qWarning().noquote()
            << tag << ": subscribeConnectionParametersChanged threw:"
            << QString::fromWCharArray(ex.message().c_str());
    }
}

static winrt::Windows::Foundation::IAsyncAction
connectHandshakeImpl(
    WinRtBleManager* self,
    uint64_t address,
    WinRtBleManager::Impl* impl,
    HandshakePromise out_promise)
{
    // Single-shot completion latch.
    std::atomic<bool> finished{ false };
    auto complete = [&](bool ok) {
        if (finished.exchange(true))
        {
            return;
        }
        try
        {
            out_promise->set_value(ok);
        }
        catch (const std::future_error&)
        {
            // promise already fulfilled — ignore
        }
    };

    // reason parameter: diagnostic detail recorded into m_lastError for the
    // GUI (only on failure paths; ignored on success).
    auto cleanup_and_complete = [&](bool ok, const QString& reason = QString()) {
        // Clear the bound GATT objects under the manager mutex so that a
        // concurrent sendSpeedCommand() sees a consistent state and
        // disconnectDevice() cannot race with this coroutine's cleanup.
        {
            std::lock_guard l(self->m_mtx);
            impl->device = nullptr;
            impl->txCharacteristic = nullptr;
        }
        if (!ok && !reason.isEmpty())
        {
            self->setLastError(reason);
        }
        complete(ok);
    };

    try
    {
        // 1. Open device by address.
        BluetoothLEDevice device = co_await BluetoothLEDevice::FromBluetoothAddressAsync(address);
        if (!device)
        {
            qDebug().noquote() << "Handshake: BluetoothLEDevice null (address 0x"
                               << QString::number(address, 16) << ")";
            cleanup_and_complete(false,
                QStringLiteral("Step 1/6 FAILED: BluetoothLEDevice::FromBluetoothAddressAsync returned null device handle. "
                               "The device dropped its BLE radio, went out of range, or was power-cycled during the handshake."));
            co_return;
        }
        impl->device = device;
        qDebug().noquote() << "Handshake: device link OK";

        // 1b/1c. Low-latency connection parameters (ThroughputOptimized) and
        // the ConnectionParametersChanged subscription are requested at the
        // END of the handshake, after the GATT link is proven up. Firing
        // here (right after FromBluetoothAddressAsync) reliably returned
        // DeviceNotAvailable — execution.log 2026-12-04 12:47:53.


        // 2. Resolve the INFO service (FF90).
        const auto infoSvcResult = co_await device.GetGattServicesForUuidAsync(SERVICE_INFO_UUID);
        if (infoSvcResult.Status() != GattCommunicationStatus::Success
            || infoSvcResult.Services().Size() == 0)
        {
            qDebug().noquote() << "Handshake: INFO service (FF90) NOT FOUND (status:"
                               << (int)infoSvcResult.Status() << ")";
            cleanup_and_complete(false,
                QStringLiteral("Step 2/6 FAILED: GATT service 0xFF90 (INFO) not found on the device (Gatt status=%1). "
                               "The device firmware may not expose the expected GATT layout, "
                               "or another client (Intiface?) still holds the connection.")
                .arg((int)infoSvcResult.Status()));
            co_return;
        }
        const auto infoSvc = infoSvcResult.Services().GetAt(0);

        // 3. Resolve and read the model char (FF96).
        const auto rxCharResult = co_await infoSvc.GetCharacteristicsForUuidAsync(CHAR_RX_MODEL_UUID);
        if (rxCharResult.Status() != GattCommunicationStatus::Success
            || rxCharResult.Characteristics().Size() == 0)
        {
            qDebug().noquote() << "Handshake: MODEL RX char (FF96) NOT FOUND (status:"
                               << (int)rxCharResult.Status() << ")";
            cleanup_and_complete(false,
                QStringLiteral("Step 3/6 FAILED: GATT characteristic 0xFF96 (MODEL id) not found under service 0xFF90 (Gatt status=%1).")
                .arg((int)rxCharResult.Status()));
            co_return;
        }
        const auto rxChar = rxCharResult.Characteristics().GetAt(0);

        const auto readResult = co_await rxChar.ReadValueAsync(BluetoothCacheMode::Uncached);
        if (readResult.Status() != GattCommunicationStatus::Success)
        {
            qDebug().noquote() << "Handshake: MODEL read FAILED (status:"
                               << (int)readResult.Status() << ")";
            cleanup_and_complete(false,
                QStringLiteral("Step 4/6 FAILED: ReadValueAsync(0xFF96) returned Gatt status=%1 — the device rejected the model-id read. "
                               "Common cause: another GATT client is still locked in (e.g. Intiface Central). "
                               "Close it or wait 5-10 s and retry.")
                .arg((int)readResult.Status()));
            co_return;
        }

        // 4. Identify protocol mode.
        auto buffer = readResult.Value();
        auto reader = DataReader::FromBuffer(buffer);
        std::string model;
        while (reader.UnconsumedBufferLength() > 0)
        {
            const unsigned char b = reader.ReadByte();
            char hexstr[3] = { 0, 0, 0 };
            std::snprintf(hexstr, 3, "%02x", b);
            model.append(hexstr);
        }
        qDebug().noquote() << "Handshake: model id (hex):" << QString::fromStdString(model);

        DeviceProtocolMode mode = DeviceProtocolMode::HismithMini; // default
        for (const auto& m : legacy_models())
        {
            if (m == model)
            {
                mode = DeviceProtocolMode::LegacyHismith;
                break;
            }
        }
        {
            std::lock_guard l(self->m_mtx);
            self->m_protocolMode = mode;
        }
        qDebug().noquote() << "Handshake: protocol:"
                           << (mode == DeviceProtocolMode::LegacyHismith
                               ? "LegacyHismith (0xAA stream)"
                               : "HismithMini (Modbus 0x6B)");

        // 5. Resolve the TX service (FFE5) and data char (FFE9).
        const auto txSvcResult = co_await device.GetGattServicesForUuidAsync(SERVICE_TX_UUID);
        if (txSvcResult.Status() != GattCommunicationStatus::Success
            || txSvcResult.Services().Size() == 0)
        {
            qDebug().noquote() << "Handshake: TX service (FFE5) NOT FOUND (status:"
                               << (int)txSvcResult.Status() << ")";
            cleanup_and_complete(false,
                QStringLiteral("Step 5/6 FAILED: GATT service 0xFFE5 (TX) not found on the device (Gatt status=%1).")
                .arg((int)txSvcResult.Status()));
            co_return;
        }
        const auto txSvc = txSvcResult.Services().GetAt(0);

        const auto txCharResult = co_await txSvc.GetCharacteristicsForUuidAsync(CHAR_TX_DATA_UUID);
        if (txCharResult.Status() != GattCommunicationStatus::Success
            || txCharResult.Characteristics().Size() == 0)
        {
            qDebug().noquote() << "Handshake: TX data char (FFE9) NOT FOUND (status:"
                               << (int)txCharResult.Status() << ")";
            cleanup_and_complete(false,
                QStringLiteral("Step 6/6 FAILED: GATT characteristic 0xFFE9 (TX data) not found under service 0xFFE5 (Gatt status=%1).")
                .arg((int)txCharResult.Status()));
            co_return;
        }

        {
            std::lock_guard l(self->m_mtx);
            impl->device = device;
            impl->txCharacteristic = txCharResult.Characteristics().GetAt(0);
        }

        // 6b. Request low-latency connection parameters NOW — the GATT link
        // is fully established (services + TX char resolved), so the request
        // no longer comes back DeviceNotAvailable. Retries up to 3x,
        // non-fatal either way.
        requestThroughputOptimized(device, "Handshake");
        subscribeConnectionParametersChanged(device, impl, "Handshake");

        self->setLastError(QString()); // clear any prior diagnostic
        complete(true);
        qDebug().noquote() << "Handshake: SUCCESS — TX pipeline ready";
        co_return;
    }
    catch (const winrt::hresult_error& ex)
    {
        const wchar_t* msg = ex.message().c_str();
        qWarning().noquote() << "Handshake: WinRT exception:"
                             << (msg && *msg ? QString::fromWCharArray(msg).toStdString()
                                             : std::string("unknown"));
        cleanup_and_complete(false);
    }
    catch (const std::exception& ex)
    {
        qWarning().noquote() << "Handshake: C++ exception:" << ex.what();
        cleanup_and_complete(false);
    }
    catch (...)
    {
        qWarning().noquote() << "Handshake: unknown exception";
        cleanup_and_complete(false);
    }
}

// ---------------------------------------------------------------------------
// Phase 2: connectToDevice (synchronous)
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doConnectToDevice on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::connectToDevice(uint64_t address, int timeout_ms)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doConnectToDevice(address, timeout_ms);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, address, timeout_ms]() {
        result = doConnectToDevice(address, timeout_ms);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
bool WinRtBleManager::doConnectToDevice(uint64_t address, int timeout_ms)
{
    if (!address)
    {
        qWarning() << "connectToDevice: address == 0 — aborted";
        return false;
    }

    // Idempotency: cleanly close any previous link first.
    if (m_connected.load(std::memory_order_acquire))
    {
        disconnectDevice();
    }

    // Zero out stale impl state before the handshake starts.
    {
        std::lock_guard l(m_mtx);
        pimpl->device = nullptr;
        pimpl->txCharacteristic = nullptr;
        pimpl->pendingWrite = nullptr;  // clear any stale pending write handle
        m_protocolMode = DeviceProtocolMode::Unknown;
    }

    // Heap-allocated via shared_ptr so that the coroutine's `complete()`
    // lambda can extend its lifetime past our `return`. A stack-local
    // promise would be destroyed on the timeout path, then a later
    // coroutine-resume calling set_value() would crash (use-after-free
    // of the promise's internal mutex).
    auto promise = std::make_shared<std::promise<bool>>();
    auto fut = promise->get_future();

    // Launch the coroutine. CRITICAL: the returned IAsyncAction MUST be
    // held in a live variable across the wait_for() call below.
    //
    // WinRT semantics: destroying the IAsyncAction handle (drop ref to 0)
    // marks the op as "detached" — the runtime may drop its queued work on
    // a later idle pass, so the continuation (co_await steps) does NOT run
    // to completion. The promise is then never fulfilled and we see a
    // spurious TIMEOUT even though the BLE link is fine.
    //
    // Keeping `asyncOp` alive in our scope until the future state is settled
    // (or we time out) gives the WinRT runtime a stable handle for the full
    // GATT handshake chain. It is then destroyed at scope exit or cancelled
    // explicitly on timeout.
    auto asyncOp = connectHandshakeImpl(this, address, pimpl.get(), promise);

    // PUMP Qt events while waiting.
    //
    // WinRT coroutines on an STA thread (Qt's UI thread) deliver their
    // continuations via the Windows message queue (PostMessage). A plain
    // fut.wait_for(N) would block the thread and prevent message delivery —
    // resulting in a spurious TIMEOUT. By calling QCoreApplication::
    // processEvents() every 10ms, we pump the message queue so the WinRT
    // runtime can resume the coroutine's co_await steps.
    //
    // This is the standard pattern for "async->sync" bridging in Qt+WinRT
    // apps. See: https://forum.qt.io/topic/136235
    std::future_status wait_result = std::future_status::timeout;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        wait_result = fut.wait_for(std::chrono::milliseconds(10));
        if (wait_result == std::future_status::ready)
        {
            break;
        }
    }
    bool ok = false;

    if (wait_result == std::future_status::ready)
    {
        ok = fut.get();
        if (ok)
        {
            m_connected.store(true, std::memory_order_release);
            emit deviceConnected();
            qDebug() << "connectToDevice: SUCCESS";

            // -------------------------------------------------------------
            // PRIMING WRITE (speed=0): some Hismith firmwares reject the first
            // real speed command if no write has been seen since the
            // connection parameters settled. Sending a known-good "stop"
            // write (speed 0) right after the handshake arms the device's
            // GATT state machine so subsequent speed commands are accepted.
            //
            // Fire-and-forget variant + a short message-pump so the
            // Completed delegate (which LOGs the real AsyncStatus +
            // GattStatus) has time to run. The write result itself is
            // non-fatal; set_hismith_speed() will retry if the device
            // still rejects its own first command.
            // -------------------------------------------------------------
            {
                const bool dispatched = sendSpeedCommand(0);
                // Give the Completed delegate time to run. The delegate
                // will print its OWN log line ("sendSpeedCommand: OK/NOT OK
                // — AsyncStatus ... GattStatus ...") with the real status.
                if (dispatched)
                {
                    const auto primingDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
                    while (std::chrono::steady_clock::now() < primingDeadline
                           && pimpl->inFlightWrites.load(std::memory_order_acquire) > 0)
                    {
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                    }
                }
                else
                {
                    qWarning().noquote()
                        << "connectToDevice: priming write (speed=0) NOT DISPATCHED";
                }
            }
        }
        else
        {
            m_connected.store(false, std::memory_order_release);
            emit errorOccurred(QString("BLE handshake failed for address 0x%1")
                               .arg(address, 0, 16));
            qWarning() << "connectToDevice: handshake FAILED (see logs above)";
        }
    }
    else
    {
        // Timeout: the handshake coroutine may still be running and will
        // eventually fulfill the promise. We abandon the wait but must make
        // sure we don't leave a dangling txCharacteristic. Safest is to
        // disconnect and wait briefly for in-flight state to settle.
        m_connected.store(false, std::memory_order_release);
        emit errorOccurred(QString("BLE connect TIMEOUT after %1 ms")
                           .arg(timeout_ms));
        qWarning() << "connectToDevice: TIMEOUT after" << timeout_ms << "ms — tearing down";

        // Give callers a more actionable error string than a bare "TIMEOUT".
        // If a previous step already recorded a more specific reason, preserve
        // it; otherwise fall back to the generic timeout text.
        {
            std::lock_guard l(m_mtx);
            if (m_lastError.isEmpty())
            {
                m_lastError = QStringLiteral("Handshake TIMEOUT after %1 ms — "
                                             "the GATT operation chain exceeded the budget. "
                                             "The device is powered on but slow to respond, "
                                             "or another GATT client (Intiface Central?) is sharing the BLE link.")
                    .arg(timeout_ms);
            }
        }

        // Explicitly cancel the GATT chain now that we are past deadline.
        // Without this, the async op may keep issuing writes/reads that race
        // with disconnectDevice() below.
        try { asyncOp.Cancel(); }
        catch (const winrt::hresult_error&) { /* Already finished — ignore */ }

        // Give the still-running coroutine a small grace period to finish and
        // publish its own cleanup (it clears impl->txCharacteristic), then
        // disconnect() to force any residual state down and drop the COM refs.
        // Pump Qt events during the grace so the coroutine's continuations
        // (which need the message pump to fire on this STA thread) actually
        // run; a plain sleep_for would hang.
        const auto grace_deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(500);
        while (std::chrono::steady_clock::now() < grace_deadline)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        disconnectDevice();
    }

    return ok;
}

// ---------------------------------------------------------------------------
// Phase 2b coroutine — Fredorch F21S / T8 handshake.
//
// Binds the FFB0 -> FFB1 TX characteristic (falling back to the legacy
// FFE5 -> FFE9 layout if FFB1 is absent, so the manager still works against
// HismithMini firmware that shares the FFB0 service). Best-effort subscribes
// to the FFB2 notify characteristic for telemetry / ACK logging.
//
// Signature notes:
// - `self` is captured by RAW pointer. Safe because WinRtBleManager is the
//   app-lifetime singleton owned by MainWindow, and the only code path that
//   destroys it also drains in-flight operations first.
// - `out_promise` is set_value'd exactly once, whether success or failure.
// ---------------------------------------------------------------------------
static winrt::Windows::Foundation::IAsyncAction
connectFredorchHandshakeImpl(
    WinRtBleManager* self,
    uint64_t address,
    WinRtBleManager::Impl* impl,
    HandshakePromise out_promise)
{
    // Single-shot completion latch.
    std::atomic<bool> finished{ false };
    auto complete = [&](bool ok) {
        if (finished.exchange(true))
        {
            return;
        }
        try
        {
            out_promise->set_value(ok);
        }
        catch (const std::future_error&)
        {
            // promise already fulfilled — ignore
        }
    };

    auto cleanup_and_complete = [&](bool ok, const QString& reason = QString()) {
        {
            std::lock_guard l(self->m_mtx);
            impl->device = nullptr;
            impl->txCharacteristic = nullptr;
            impl->rxCharacteristic = nullptr;
            impl->fredorchNotifyToken = winrt::event_token{};
            impl->gattSession = nullptr;
        }
        if (!ok && !reason.isEmpty())
        {
            self->setLastError(reason);
        }
        complete(ok);
    };

    try
    {
        // 1. Open device by address.
        BluetoothLEDevice device = co_await BluetoothLEDevice::FromBluetoothAddressAsync(address);
        if (!device)
        {
            qDebug().noquote() << "Fredorch handshake: BluetoothLEDevice null (address 0x"
                               << QString::number(address, 16) << ")";
            cleanup_and_complete(false,
                QStringLiteral("Fredorch Step 1/4 FAILED: BluetoothLEDevice::FromBluetoothAddressAsync returned null device handle. "
                               "The device dropped its BLE radio, went out of range, or was power-cycled during the handshake."));
            co_return;
        }
        impl->device = device;
        qDebug().noquote() << "Fredorch handshake: device link OK";

        // 1b. Low-latency connection parameters (ThroughputOptimized) and the
        // ConnectionParametersChanged subscription are requested at the END
        // of the handshake — right after FromBluetoothAddressAsync the link
        // is not up yet and the request reliably returned
        // DeviceNotAvailable (execution.log 2026-12-04 12:47:53).

        // 2. Resolve the FFB0 service.
        const auto svcResult = co_await device.GetGattServicesForUuidAsync(FREDORCH_SERVICE_UUID);
        if (svcResult.Status() != GattCommunicationStatus::Success
            || svcResult.Services().Size() == 0)
        {
            qDebug().noquote() << "Fredorch handshake: FFB0 service NOT FOUND (status:"
                               << (int)svcResult.Status() << ")";
            cleanup_and_complete(false,
                QStringLiteral("Fredorch Step 2/4 FAILED: GATT service 0xFFB0 not found on the device (Gatt status=%1). "
                               "The device firmware may not expose the expected GATT layout, "
                               "or another client (Intiface?) still holds the connection.")
                .arg((int)svcResult.Status()));
            co_return;
        }
        const auto svc = svcResult.Services().GetAt(0);

        // 3. Resolve the TX characteristic. Try FFB1 first (F21S layout),
        //    then fall back to FFE9 (legacy HismithMini layout) in case the
        //    device shares the FFB0 service but uses the old TX UUID.
        GattCharacteristic txChar{ nullptr };
        const auto txCharResult = co_await svc.GetCharacteristicsForUuidAsync(FREDORCH_CHAR_TX_UUID);
        if (txCharResult.Status() == GattCommunicationStatus::Success
            && txCharResult.Characteristics().Size() > 0)
        {
            txChar = txCharResult.Characteristics().GetAt(0);
            qDebug().noquote() << "Fredorch handshake: TX char bound to 0xFFB1 (F21S layout)";
        }
        else
        {
            qDebug().noquote() << "Fredorch handshake: FFB1 TX char NOT FOUND (status:"
                               << (int)txCharResult.Status()
                               << ") — falling back to legacy FFE9";
            const auto legacyResult = co_await svc.GetCharacteristicsForUuidAsync(CHAR_TX_DATA_UUID);
            if (legacyResult.Status() == GattCommunicationStatus::Success
                && legacyResult.Characteristics().Size() > 0)
            {
                txChar = legacyResult.Characteristics().GetAt(0);
                qDebug().noquote() << "Fredorch handshake: TX char bound to 0xFFE9 (legacy layout)";
            }
        }

        if (!txChar)
        {
            cleanup_and_complete(false,
                QStringLiteral("Fredorch Step 3/4 FAILED: no TX characteristic found under service 0xFFB0 "
                               "(tried 0xFFB1 and legacy 0xFFE9)."));
            co_return;
        }

        // 3b. Best-effort subscribe to FFB2 notify (telemetry / ACKs).
        //     Non-fatal: the device may not expose FFB2, or the subscription
        //     may fail on some firmware builds. We log notifications only.
        try
        {
            const auto rxResult = co_await svc.GetCharacteristicsForUuidAsync(FREDORCH_CHAR_RX_UUID);
            if (rxResult.Status() == GattCommunicationStatus::Success
                && rxResult.Characteristics().Size() > 0)
            {
                const auto rxChar = rxResult.Characteristics().GetAt(0);
                impl->fredorchNotifyToken = rxChar.ValueChanged(
                    [self, impl](const GattCharacteristic&,
                       const GattValueChangedEventArgs& args)
                {
                    try
                    {
                        const auto buf = args.CharacteristicValue();
                        const auto reader = DataReader::FromBuffer(buf);
                        std::string hex;
                        std::vector<uint8_t> bytes;
                        bytes.reserve(reader.UnconsumedBufferLength());
                        while (reader.UnconsumedBufferLength() > 0)
                        {
                            const unsigned char b = reader.ReadByte();
                            bytes.push_back(b);
                            char hexstr[3] = { 0, 0, 0 };
                            std::snprintf(hexstr, 3, "%02x", b);
                            hex.append(hexstr);
                        }
                        // Decode the Modbus payload into a human-readable key so
                        // the log line can be matched against the corresponding
                        // "[BLE WRITE] Fredorch: Write ... @0xRRRR" line. The echo
                        // carries (fn, reg, qty) — for fn 0x10 it is the first 6
                        // bytes of the original write frame, so reg/qty are
                        // byte-identical to the TX frame header.
                        std::string key;
                        if (bytes.size() >= 6 && bytes[1] == 0x10)
                        {
                            const uint16_t reg = (static_cast<uint16_t>(bytes[2]) << 8) | bytes[3];
                            const uint16_t qty = (static_cast<uint16_t>(bytes[4]) << 8) | bytes[5];
                            char keyBuf[48];
                            std::snprintf(keyBuf, sizeof(keyBuf),
                                " (echo of Write qty=%u regs @0x%04X)", qty, reg);
                            key = keyBuf;
                        }
                        else if (bytes.size() >= 8 && bytes[1] == 0x06)
                        {
                            const uint16_t reg = (static_cast<uint16_t>(bytes[2]) << 8) | bytes[3];
                            const uint16_t val = (static_cast<uint16_t>(bytes[4]) << 8) | bytes[5];
                            char keyBuf[48];
                            std::snprintf(keyBuf, sizeof(keyBuf),
                                " (echo of Write reg @0x%04X = %u)", reg, val);
                            key = keyBuf;
                        }
                        else if (bytes.size() >= 3 && bytes[1] == 0x03)
                        {
                            char keyBuf[24];
                            std::snprintf(keyBuf, sizeof(keyBuf),
                                " (read reply, %u regs)", bytes[2] / 2);
                            key = keyBuf;
                        }
                        qDebug().noquote()
                            << "Fredorch FFB2 notify:"
                            << QString::fromStdString(hex + key)
                            << "| tid=0x"
                            << QString::number(
                                   reinterpret_cast<quintptr>(
                                       QThread::currentThreadId()), 16);
                        // Forward the raw payload to the registered callback
                        // (e.g. FredorchF21sController::readPlayState).
                        std::function<void(const uint8_t*, size_t)> cb;
                        {
                            std::lock_guard l(self->m_mtx);
                            cb = impl->rawNotifyCallback;
                        }
                        if (cb)
                        {
                            try { cb(bytes.data(), bytes.size()); }
                            catch (...) { /* callback must be exception-safe */ }
                        }
                    }
                    catch (const winrt::hresult_error& ex)
                    {
                        qWarning().noquote()
                            << "Fredorch FFB2 notify: WinRT exception:"
                            << QString::fromWCharArray(ex.message().c_str());
                    }
                    catch (const std::exception& ex)
                    {
                        qWarning().noquote()
                            << "Fredorch FFB2 notify: C++ exception:" << ex.what();
                    }
                    catch (...)
                    {
                        qWarning() << "Fredorch FFB2 notify: unknown exception";
                    }
                });

                // Explicit CCCD activation. On the YXLinksSPP F21S bridge,
                // registering the ValueChanged delegate alone does NOT issue
                // an ATT Write to descriptor 0x2902 — the chip stays unaware
                // that the host is subscribed and emits no notifications.
                // Inspect CharacteristicProperties and write the matching
                // CCCD value (Notify 0x10 or Indicate 0x20) explicitly.
                const auto props = rxChar.CharacteristicProperties();
                const unsigned long propsVal = static_cast<unsigned long>(props);
                const bool hasNotify = (propsVal & 0x0010) != 0;
                const bool hasIndicate = (propsVal & 0x0020) != 0;
                qDebug().noquote() << "Fredorch handshake: FFB2 properties:"
                                   << propsVal
                                   << "| Notify:" << (hasNotify ? "yes" : "no")
                                   << "| Indicate:" << (hasIndicate ? "yes" : "no");

                GattClientCharacteristicConfigurationDescriptorValue cccdValue =
                    GattClientCharacteristicConfigurationDescriptorValue::None;
                if (hasNotify)
                {
                    cccdValue = GattClientCharacteristicConfigurationDescriptorValue::Notify;
                }
                else if (hasIndicate)
                {
                    cccdValue = GattClientCharacteristicConfigurationDescriptorValue::Indicate;
                }

                if (cccdValue != GattClientCharacteristicConfigurationDescriptorValue::None)
                {
                    try
                    {
                        const auto cccdStatus = co_await
                            rxChar.WriteClientCharacteristicConfigurationDescriptorAsync(cccdValue);
                        qDebug().noquote() << "Fredorch handshake: CCCD write OK (status:"
                                           << (int)cccdStatus
                                           << ", value:" << (int)(unsigned long)cccdValue
                                           << ") — explicit notify activation done";
                               // Diagnostic: read back the CCCD value to confirm it
                               // was actually stored by the device firmware.
                               try
                               {
                                   const auto cccdRead = co_await
                                       rxChar.ReadClientCharacteristicConfigurationDescriptorAsync();
                                   qDebug().noquote()
                                       << "Fredorch handshake: CCCD read-back value:"
                                       << (int)(unsigned long)cccdRead.ClientCharacteristicConfigurationDescriptor()
                                       << "(status: " << (int)cccdRead.Status()
                                       << ", expected: " << (int)(unsigned long)cccdValue << ")";
                               }
                               catch (const winrt::hresult_error& rEx)
                               {
                                   qWarning().noquote()
                                       << "Fredorch handshake: CCCD read-back failed:"
                                       << QString::fromWCharArray(rEx.message().c_str());
                               }
                               // Diagnostic: attempt a one-shot ReadValueAsync on FFB2
                               // to check whether the bridge buffers data that can be
                               // retrieved via read-polling (some YXlinksSPP firmwares
                               // do not push notify but accept reads).
                               try
                               {
                                   const auto readRes = co_await rxChar.ReadValueAsync();
                                   if (readRes.Status() == GattCommunicationStatus::Success
                                       && readRes.Value()
                                       && readRes.Value().Length() > 0)
                                   {
                                       const auto rd = DataReader::FromBuffer(readRes.Value());
                                       std::string diagHex;
                                       while (rd.UnconsumedBufferLength() > 0)
                                       {
                                           const unsigned char b = rd.ReadByte();
                                           char h[3] = { 0, 0, 0 };
                                           std::snprintf(h, 3, "%02x", b);
                                           diagHex.append(h);
                                       }
                                       qDebug().noquote()
                                           << "Fredorch handshake: FFB2 initial ReadValue ("
                                           << (int)readRes.Value().Length() << " bytes):"
                                           << QString::fromStdString(diagHex);
                                   }
                                   else
                                   {
                                       qDebug().noquote()
                                           << "Fredorch handshake: FFB2 initial ReadValue: empty or not readable"
                                           << "(status: " << (int)readRes.Status() << ")";
                                   }
                               }
                               catch (const winrt::hresult_error& rvEx)
                               {
                                   qDebug().noquote()
                                       << "Fredorch handshake: FFB2 ReadValueAsync not supported:"
                                       << QString::fromWCharArray(rvEx.message().c_str());
                               }
                               // Settle: give the bridge chip 60 ms to process the
                               // CCCD write and arm its internal notify path before
                               // the first Modbus frame is dispatched.
                               std::this_thread::sleep_for(std::chrono::milliseconds(60));
                    }
                    catch (const winrt::hresult_error& cccdEx)
                    {
                        // Some firmwares expose no writable CCCD (notify is
                        // implicitly armed by ValueChanged). Non-fatal.
                        qWarning().noquote()
                            << "Fredorch handshake: CCCD write failed:"
                            << QString::fromWCharArray(cccdEx.message().c_str())
                            << "(may be OK if notify is implicit)";
                    }
                }
                else
                {
                    qWarning().noquote()
                        << "Fredorch handshake: FFB2 has neither Notify nor "
                           "Indicate property — explicit CCCD write skipped";
                }
                // CRITICAL: store the Rx characteristic in impl to keep the
                // COM object (and its ValueChanged subscription) alive for the
                // entire connection lifetime. Without this, the coroutine's
                // local `rxChar` is destroyed at co_return and notifications
                // silently stop.
                impl->rxCharacteristic = rxChar;
                qDebug().noquote() << "Fredorch handshake: FFB2 notify subscribed";
            }
            else
            {
                qDebug().noquote() << "Fredorch handshake: FFB2 Rx char NOT FOUND (status:"
                                   << (int)rxResult.Status()
                                   << ") — skipping notify subscription";
            }
        }
        catch (const winrt::hresult_error& ex)
        {
            qWarning().noquote()
                << "Fredorch handshake: FFB2 ValueChanged subscription threw:"
                << QString::fromWCharArray(ex.message().c_str());
        }

        // 4. Bind the TX characteristic and mark the protocol mode.
        {
            std::lock_guard l(self->m_mtx);
            impl->device = device;
            impl->txCharacteristic = txChar;
            self->m_protocolMode = DeviceProtocolMode::FredorchF21S;
        }

        // 4a. Open an explicit GATT session with MaintainConnection(true).
        // A subscription-only GATT link is treated by Windows as a
        // background/on-demand connection and may block
        // RequestPreferredConnectionParameters with DeviceNotAvailable;
        // an explicit session promotes the link to an active one at the
        // driver level. The session object MUST be kept alive in impl for
        // the whole BLE link (same strong-COM-ref rule as rxCharacteristic).
        try
        {
            auto session = co_await winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattSession::
                FromDeviceIdAsync(device.BluetoothDeviceId());
            if (session)
            {
                session.MaintainConnection(true);
                impl->gattSession = session;
                qDebug().noquote() << "Fredorch handshake: GattSession active"
                    << "(MaintainConnection=true, MaxPduSize:"
                    << session.MaxPduSize() << ")";
            }
        }
        catch (const winrt::hresult_error& ex)
        {
            qWarning().noquote() << "Fredorch handshake: GattSession::FromDeviceIdAsync failed:"
                << QString::fromWCharArray(ex.message().c_str());
        }

        // 4b. Request low-latency connection parameters NOW — the GATT link
        // is fully established (FFB2 armed, CCCD written + 60ms settle), so
        // the request no longer comes back DeviceNotAvailable. Retries up
        // to 3x, non-fatal either way. This is the main lever for cutting
        // the ~180ms FFB2 notify echo latency (default Windows intervals
        // are 30-50ms and widen on idle).
        requestThroughputOptimized(device, "Fredorch handshake");
        subscribeConnectionParametersChanged(device, impl, "Fredorch handshake");

        self->setLastError(QString()); // clear any prior diagnostic
        complete(true);
        qDebug().noquote() << "Fredorch handshake: SUCCESS — TX pipeline ready";
        co_return;
    }
    catch (const winrt::hresult_error& ex)
    {
        const wchar_t* msg = ex.message().c_str();
        qWarning().noquote() << "Fredorch handshake: WinRT exception:"
                             << (msg && *msg ? QString::fromWCharArray(msg).toStdString()
                                             : std::string("unknown"));
        cleanup_and_complete(false);
    }
    catch (const std::exception& ex)
    {
        qWarning().noquote() << "Fredorch handshake: C++ exception:" << ex.what();
        cleanup_and_complete(false);
    }
    catch (...)
    {
        qWarning().noquote() << "Fredorch handshake: unknown exception";
        cleanup_and_complete(false);
    }
}

// ---------------------------------------------------------------------------
// Phase 2b: connectToFredorch (synchronous)
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doConnectFredorch on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::connectToFredorch(uint64_t address, int timeout_ms)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doConnectFredorch(address, timeout_ms);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, address, timeout_ms]() {
        result = doConnectFredorch(address, timeout_ms);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
bool WinRtBleManager::doConnectFredorch(uint64_t address, int timeout_ms)
{
    if (!address)
    {
        qWarning() << "connectToFredorch: address == 0 — aborted";
        return false;
    }

    // Idempotency: cleanly close any previous link first.
    if (m_connected.load(std::memory_order_acquire))
    {
        disconnectDevice();
    }

    // Zero out stale impl state before the handshake starts.
    {
        std::lock_guard l(m_mtx);
        pimpl->device = nullptr;
        pimpl->txCharacteristic = nullptr;
        pimpl->rxCharacteristic = nullptr;
        pimpl->fredorchNotifyToken = winrt::event_token{};
        pimpl->gattSession = nullptr;
        pimpl->pendingWrite = nullptr;
        m_protocolMode = DeviceProtocolMode::Unknown;
    }

    auto promise = std::make_shared<std::promise<bool>>();
    auto fut = promise->get_future();

    // CRITICAL: hold the IAsyncAction alive across the wait (see
    // connectToDevice for the full rationale — dropping the handle detaches
    // the op and the continuation may never run, giving a spurious timeout).
    auto asyncOp = connectFredorchHandshakeImpl(this, address, pimpl.get(), promise);

    // PUMP Qt events while waiting (WinRT continuations on the STA thread
    // deliver via the Windows message queue).
    std::future_status wait_result = std::future_status::timeout;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        wait_result = fut.wait_for(std::chrono::milliseconds(10));
        if (wait_result == std::future_status::ready)
        {
            break;
        }
    }
    bool ok = false;

    if (wait_result == std::future_status::ready)
    {
        ok = fut.get();
        if (ok)
        {
            m_connected.store(true, std::memory_order_release);
            emit deviceConnected();
            qDebug() << "connectToFredorch: SUCCESS";
        }
        else
        {
            m_connected.store(false, std::memory_order_release);
            emit errorOccurred(QString("Fredorch BLE handshake failed for address 0x%1")
                               .arg(address, 0, 16));
            qWarning() << "connectToFredorch: handshake FAILED (see logs above)";
        }
    }
    else
    {
        m_connected.store(false, std::memory_order_release);
        emit errorOccurred(QString("Fredorch BLE connect TIMEOUT after %1 ms").arg(timeout_ms));
        qWarning() << "connectToFredorch: TIMEOUT after" << timeout_ms << "ms — tearing down";

        {
            std::lock_guard l(m_mtx);
            if (m_lastError.isEmpty())
            {
                m_lastError = QStringLiteral("Fredorch handshake TIMEOUT after %1 ms — "
                                             "the GATT operation chain exceeded the budget. "
                                             "The device is powered on but slow to respond, "
                                             "or another GATT client (Intiface Central?) is sharing the BLE link.")
                    .arg(timeout_ms);
            }
        }

        try { asyncOp.Cancel(); }
        catch (const winrt::hresult_error&) { /* Already finished — ignore */ }

        const auto grace_deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(500);
        while (std::chrono::steady_clock::now() < grace_deadline)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        disconnectDevice();
    }

    return ok;
}

// ---------------------------------------------------------------------------
// Phase 3: sendSpeedCommand (low-latency fire-and-forget, LATEST-WINS)
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doSendSpeedCommand on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::sendSpeedCommand(uint8_t speed)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doSendSpeedCommand(speed);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, speed]() {
        result = doSendSpeedCommand(speed);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
bool WinRtBleManager::doSendSpeedCommand(uint8_t speed)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        // Not an error per se — but useful to log at DEBUG level only to
        // avoid spamming the log if the caller is polling.
        return false;
    }

    // Snapshot TX characteristic and current protocol mode under the lock.
    GattCharacteristic tx{ nullptr };
    DeviceProtocolMode mode = DeviceProtocolMode::Unknown;
    {
        std::lock_guard l(m_mtx);
        tx = pimpl->txCharacteristic;
        mode = pimpl->pendingWrite ? mode : mode;  // (no-op; kept for clarity)
        mode = m_protocolMode;
    }

    if (!tx)
    {
        qWarning() << "sendSpeedCommand: TX characteristic not bound — packet dropped";
        return false;
    }

    // Build the packet for the active protocol.
    std::vector<unsigned char> payload;
    if (mode == DeviceProtocolMode::LegacyHismith)
    {
        const unsigned char idx = 0x04;
        const unsigned char checksum = (unsigned char)(speed + idx);
        payload = { 0xAA, idx, speed, checksum };
    }
    else if (mode == DeviceProtocolMode::HismithMini)
    {
        payload = generateModbusPacketForSpeed(speed);
    }
    else
    {
        qWarning() << "sendSpeedCommand: protocol mode unresolved — packet dropped";
        return false;
    }

    DataWriter writer;
    for (const auto b : payload)
    {
        writer.WriteByte(b);
    }
    auto buffer = writer.DetachBuffer();

    // -------------------------------------------------------------------------
    // LATEST-WINS coalescing: if a previous WriteValueAsync is still pending
    // (e.g. 50ms cadence, connection-interval ~10ms, so 2 writes can be
    // in flight at the L2 layer), CANCEL it before dispatching the new one.
    // Without this, the BLE stack's internal queue may deliver the OLDER
    // speed AFTER the new one, leaving the motor at the stale value.
    // -------------------------------------------------------------------------
    {
        std::lock_guard l(m_mtx);
        if (pimpl->pendingWrite)
        {
            try { pimpl->pendingWrite.Cancel(); }
            catch (const winrt::hresult_error&) { /* already finished */ }
            pimpl->pendingWrite = nullptr;
        }
        pimpl->inFlightWrites.fetch_add(1, std::memory_order_release);
    }

    try
    {
        auto* selfRaw = this;
        // Hold a strong ref to the async op so we can Cancel it later from
        // sendSpeedCommand (latest-wins) or disconnectDevice (drain).
        auto asyncOp = tx.WriteValueAsync(buffer, GattWriteOption::WriteWithoutResponse);
        {
            std::lock_guard l(m_mtx);
            pimpl->pendingWrite = asyncOp;  // erased to IAsyncOperation
        }
        // The WinRT delegate invokes operator() const. const_cast the pointer
        // so we can touch pimpl's atomic counter from a const context. This is
        // safe: the counter is an atomic and the manager outlives the async op
        // (see disconnectDevice() which drains inFlightWrites before destroying
        // pimpl, and CANCELs any pending write first).
        asyncOp.Completed([selfRaw, speed](winrt::Windows::Foundation::IAsyncOperation<winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> const& op,
            winrt::Windows::Foundation::AsyncStatus status)
        {
            auto* selfNC = const_cast<WinRtBleManager*>(selfRaw);
            selfNC->pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
            const int intStatus = (int)status;
            // DIAGNOSTICS: log every outcome (ok OR not). This is the
            // fire-and-forget path — there is no caller that observes
            // the result, so the only window into what happened on the
            // BLE link is this log line. Keep it ON even for success.
            int gstat = -1;
            if (intStatus == 0)
            {
                try { gstat = (int)op.GetResults(); }
                catch (const winrt::hresult_error&) { gstat = -1; }
            }
            static const char* kAsyncName[4] = { "Completed", "Canceled", "Error", "Started" };
            const char* an = (intStatus >= 0 && intStatus < 4) ? kAsyncName[intStatus] : "Unknown";
            const bool fullyOk = (intStatus == 0 && gstat == 0); // Completed && Gatt==Success
            /*if (fullyOk)
            {
                qDebug().noquote()
                    << "sendSpeedCommand: OK"
                    << "  AsyncStatus: 0 (Completed)"
                    << "  GattStatus:  0 (Success)"
                    << "  (speed=" << (int)speed << ")";
            }
            else
            {
                qWarning().noquote()
                    << "sendSpeedCommand:"
                    << "  AsyncStatus:" << intStatus << "(" << an << ")"
                    << "  GattStatus:"
                    << (intStatus == 0 ? QString::number(gstat) : QString("n/a (op not Completed)"))
                    << "  (speed=" << (int)speed << ")";
            }*/
        });
        return true;
    }
    catch (const winrt::hresult_error& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        const wchar_t* msg = ex.message().c_str();
        qWarning() << "sendSpeedCommand: WinRT exception:"
                   << (msg && *msg ? QString::fromWCharArray(msg).toStdString()
                                   : std::string("unknown"));
        return false;
    }
    catch (const std::exception& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        qWarning() << "sendSpeedCommand: C++ exception:" << ex.what();
        return false;
    }
}

// ---------------------------------------------------------------------------
// dispatchRawFrame — core raw-frame dispatch (fire-and-forget, LATEST-WINS).
//   Shared by sendRawFrame(). `contextTag` is a short label used in the
//   Completed-delegate log line (e.g. "sendRawFrame").
// ---------------------------------------------------------------------------
bool WinRtBleManager::dispatchRawFrame(const std::vector<uint8_t>& payload,
                                       const char* contextTag)
{
    if (payload.empty())
    {
        return false;
    }

    // Snapshot TX characteristic under the lock.
    GattCharacteristic tx{ nullptr };
    {
        std::lock_guard l(m_mtx);
        tx = pimpl->txCharacteristic;
    }

    if (!tx)
    {
        qWarning() << "dispatchRawFrame: TX characteristic not bound — frame dropped";
        return false;
    }

    DataWriter writer;
    for (const auto b : payload)
    {
        writer.WriteByte(b);
    }
    auto buffer = writer.DetachBuffer();

    // -------------------------------------------------------------------------
    // LATEST-WINS coalescing: if a previous WriteValueAsync is still pending,
    // CANCEL it before dispatching the new one, so the device is always
    // commanded at the freshest frame.
    // -------------------------------------------------------------------------
    {
        std::lock_guard l(m_mtx);
        if (pimpl->pendingWrite)
        {
            try { pimpl->pendingWrite.Cancel(); }
            catch (const winrt::hresult_error&) { /* already finished */ }
            pimpl->pendingWrite = nullptr;
        }
        pimpl->inFlightWrites.fetch_add(1, std::memory_order_release);
    }

    try
    {
        auto* selfRaw = this;
        auto asyncOp = tx.WriteValueAsync(buffer, GattWriteOption::WriteWithoutResponse);
        {
            std::lock_guard l(m_mtx);
            pimpl->pendingWrite = asyncOp;
        }
        asyncOp.Completed([selfRaw, contextTag](
            winrt::Windows::Foundation::IAsyncOperation<
                winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> const& op,
            winrt::Windows::Foundation::AsyncStatus status)
        {
            auto* selfNC = const_cast<WinRtBleManager*>(selfRaw);
            selfNC->pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
            const int intStatus = (int)status;
            int gstat = -1;
            if (intStatus == 0)
            {
                try { gstat = (int)op.GetResults(); }
                catch (const winrt::hresult_error&) { gstat = -1; }
            }
            static const char* kAsyncName[4] = { "Completed", "Canceled", "Error", "Started" };
            const char* an = (intStatus >= 0 && intStatus < 4) ? kAsyncName[intStatus] : "Unknown";
            const bool fullyOk = (intStatus == 0 && gstat == 0); // Completed && Gatt==Success
            if (!fullyOk)
            {
                qWarning().noquote()
                    << (contextTag ? contextTag : "dispatchRawFrame")
                    << ": write NOT OK — AsyncStatus:" << intStatus << "(" << an << ")"
                    << "  GattStatus:"
                    << (intStatus == 0 ? QString::number(gstat) : QString("n/a (op not Completed)"));
            }
        });
        return true;
    }
    catch (const winrt::hresult_error& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        const wchar_t* msg = ex.message().c_str();
        qWarning() << "dispatchRawFrame: WinRT exception:"
                   << (msg && *msg ? QString::fromWCharArray(msg).toStdString()
                                   : std::string("unknown"));
        return false;
    }
    catch (const std::exception& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        qWarning() << "dispatchRawFrame: C++ exception:" << ex.what();
        return false;
    }
}

// ---------------------------------------------------------------------------
// sendRawFrame — public fire-and-forget raw-frame write (LATEST-WINS).
//   Used by FredorchF21sController to emit Modbus RTU frames over BLE.
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doSendRawFrame on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::sendRawFrame(const std::vector<uint8_t>& frame)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doSendRawFrame(frame);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, &frame]() {
        result = doSendRawFrame(frame);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
bool WinRtBleManager::doSendRawFrame(const std::vector<uint8_t>& frame)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (frame.empty())
    {
        return false;
    }
    return dispatchRawFrame(frame, "sendRawFrame");
}

// ---------------------------------------------------------------------------
// inFlightWriteCount — public accessor for the in-flight write counter.
// ---------------------------------------------------------------------------
void WinRtBleManager::setRawNotifyCallback(RawNotifyCallback cb)
{
    std::lock_guard l(m_mtx);
    pimpl->rawNotifyCallback = std::move(cb);
}

// ---------------------------------------------------------------------------
// inFlightWriteCount — public accessor for the in-flight write counter.
// ---------------------------------------------------------------------------
int WinRtBleManager::inFlightWriteCount() const
{
    return pimpl->inFlightWrites.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// queuedWriteFailureCount / resetQueuedWriteFailureCount — delivery
// verification helpers for the Fredorch init sequence.
// ---------------------------------------------------------------------------
int WinRtBleManager::queuedWriteFailureCount() const
{
    return pimpl->queuedWriteFailures.load(std::memory_order_acquire);
}

int WinRtBleManager::queuedWriteHardFailureCount() const
{
    return pimpl->queuedWriteHardFailures.load(std::memory_order_acquire);
}

void WinRtBleManager::resetQueuedWriteFailureCount()
{
    pimpl->queuedWriteFailures.store(0, std::memory_order_release);
    pimpl->queuedWriteHardFailures.store(0, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// startNextQueuedWriteLocked — dispatches the head of the strict sequential
//   write queue (sendRawFrameQueued). Called (a) from sendRawFrameQueued()
//   when nothing is in flight, and (b) from the Completed callback of the
//   previous op — so exactly ONE WriteValueWithoutResponse is in flight at
//   any moment and the next frame is only dispatched after the previous op
//   has fully completed (WinRT reports AsyncStatus::Completed instead of
//   the benign-but-noisy Canceled quirk of overlapping writes).
//
//   MUST be called with m_mtx held.
// ---------------------------------------------------------------------------
bool WinRtBleManager::startNextQueuedWriteLocked()
{
    if (pimpl->queuedDispatchPending)
    {
        // A dispatch is already scheduled/running — re-entrancy guard.
        return true;
    }
    if (pimpl->queuedInFlight)
    {
        // The previous op has not reported completion yet — the Completed
        // callback will chain the next frame.
        return true;
    }
    if (pimpl->queuedFrames.empty())
    {
        return true;
    }

    // Snapshot TX characteristic (guarded by m_mtx, which is held).
    GattCharacteristic tx = pimpl->txCharacteristic;
    if (!tx)
    {
        // Not bound (e.g. disconnect in progress) — drop the whole queue:
        // the link is going away, so queued frames would be lost anyway.
        pimpl->queuedFrames.clear();
        qWarning() << "startNextQueuedWriteLocked: TX characteristic not bound — queue cleared";
        return false;
    }

    std::vector<uint8_t> frame = std::move(pimpl->queuedFrames.front());
    pimpl->queuedFrames.pop_front();

    DataWriter writer;
    for (const auto b : frame)
    {
        writer.WriteByte(b);
    }
    auto buffer = writer.DetachBuffer();

    pimpl->inFlightWrites.fetch_add(1, std::memory_order_release);
    pimpl->queuedDispatchPending = true;

    try
    {
        auto* selfRaw = this;
        auto asyncOp = tx.WriteValueAsync(buffer, GattWriteOption::WriteWithoutResponse);
        pimpl->queuedInFlight = std::move(asyncOp);
        auto* self = selfRaw;
        pimpl->queuedInFlight.Completed([self](
            winrt::Windows::Foundation::IAsyncOperation<
                winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> const& op,
            winrt::Windows::Foundation::AsyncStatus status)
        {
            const int intStatus = (int)status;
            int gstat = -1;
            if (intStatus == 0)
            {
                try { gstat = (int)op.GetResults(); }
                catch (const winrt::hresult_error&) { gstat = -1; }
            }
            static const char* kAsyncName[4] = { "Completed", "Canceled", "Error", "Started" };
            const bool fullyOk = (intStatus == 0 && gstat == 0);
            if (!fullyOk)
            {
                const char* an = (intStatus >= 0 && intStatus < 4) ? kAsyncName[intStatus] : "Unknown";
                if (intStatus == 1)
                {
                    // With the strict sequential queue this should be rare
                    // (it can only appear if disconnect cancels the op).
                    // Keep it at debug level, throttled.
                    static std::atomic<int> s_canceledCount { 0 };
                    const int n = s_canceledCount.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n == 1 || n % 200 == 0)
                    {
                        qDebug().noquote()
                            << "sendRawFrameQueued: AsyncStatus:" << intStatus << "(" << an << ")"
                            << "(total so far: " << n << ")";
                    }
                }
                else
                {
                    qWarning().noquote()
                        << "sendRawFrameQueued: write NOT OK — AsyncStatus:" << intStatus << "(" << an << ")"
                        << "  GattStatus:"
                        << (intStatus == 0 ? QString::number(gstat) : QString("n/a (op not Completed)"));
                }
                // Count the failure so callers that verify delivery
                // (FredorchF21sController init sequence) can detect a
                // lost frame even though the frame was "queued OK".
                // HARD = Error status or a real Gatt error; Canceled is
                // tracked in the (soft) counter only, because on
                // WriteWithoutResponse it frequently appears right after
                // a cold connect even though the payload reached the radio.
                self->pimpl->queuedWriteFailures.fetch_add(1, std::memory_order_release);
                if (intStatus == 2 || (intStatus == 0 && gstat != 0))
                {
                    self->pimpl->queuedWriteHardFailures.fetch_add(1, std::memory_order_release);
                }
            }
            {
                std::lock_guard l(self->m_mtx);
                self->pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
                // Release the in-flight op ref and chain the next frame.
                self->pimpl->queuedInFlight = nullptr;
                self->pimpl->queuedDispatchPending = false;
                self->startNextQueuedWriteLocked();
            }
        });
        return true;
    }
    catch (const winrt::hresult_error& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        pimpl->queuedDispatchPending = false;
        const wchar_t* msg = ex.message().c_str();
        qWarning() << "startNextQueuedWriteLocked: WinRT exception:"
                   << (msg && *msg ? QString::fromWCharArray(msg).toStdString()
                                   : std::string("unknown"));
        // Keep the remaining frames in the queue — the next call will retry.
        return false;
    }
    catch (const std::exception& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        pimpl->queuedDispatchPending = false;
        qWarning() << "startNextQueuedWriteLocked: C++ exception:" << ex.what();
        return false;
    }
}

// ---------------------------------------------------------------------------
// sendRawFrameQueued — strict SEQUENTIAL queue (NO LATEST-WINS cancel).
//   Intended for framed protocols (Fredorch Modbus) where a logical command
//   is a SEQUENCE of frames (Play OFF + Step + Play ON) and a cancel would
//   eat the previous frame of the sequence.
//
//   Frames are pushed into a FIFO (max kQueuedWritesDepth) and dispatched
//   one at a time: the next WriteValueWithoutResponse starts ONLY from the
//   previous op's Completed callback. This gives every frame natural
//   driver-completion pacing and avoids the overlapping-writes "Canceled"
//   quirk. Fire-and-forget: returns true when the frame is accepted.
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doSendRawFrameQueued on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::sendRawFrameQueued(const std::vector<uint8_t>& frame)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doSendRawFrameQueued(frame);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, &frame]() {
        result = doSendRawFrameQueued(frame);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
bool WinRtBleManager::doSendRawFrameQueued(const std::vector<uint8_t>& frame)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        return false;
    }
    if (frame.empty())
    {
        return false;
    }

    std::lock_guard l(m_mtx);
    if (pimpl->queuedFrames.size() >= static_cast<size_t>(WinRtBleManager::Impl::kQueuedWritesDepth))
    {
        static std::atomic<int> s_dropCount { 0 };
        const int n = s_dropCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n % 100 == 0)
        {
            qWarning() << "sendRawFrameQueued: queue full — frame dropped (total dropped: " << n << ")";
        }
        return false;
    }
    pimpl->queuedFrames.push_back(frame);
    return startNextQueuedWriteLocked();
}

// ---------------------------------------------------------------------------
// dispatchRawFrameAndWait — core raw-frame dispatch (blocking, pumps events
//   until the GATT Completed delegate fires or timeout). Shared by
//   sendRawFrameAndWait().
// ---------------------------------------------------------------------------
bool WinRtBleManager::dispatchRawFrameAndWait(const std::vector<uint8_t>& payload,
                                              int timeout_ms,
                                              int* status_out)
{
    if (status_out) *status_out = -1;
    if (payload.empty())
    {
        return false;
    }

    GattCharacteristic tx{ nullptr };
    {
        std::lock_guard l(m_mtx);
        tx = pimpl->txCharacteristic;
    }
    if (!tx)
    {
        qWarning() << "dispatchRawFrameAndWait: TX characteristic not bound";
        return false;
    }

    DataWriter writer;
    for (const auto b : payload) writer.WriteByte(b);
    auto buffer = writer.DetachBuffer();

    // LATEST-WINS: cancel any pending write (blocking AND queued).
    // The blocking write owns the GATT characteristic exclusively — any
    // in-flight queued write (from the worker's keep-alive pings or batch
    // frames) must be cancelled and the queue cleared, otherwise the
    // cancelled queued op's Completed callback will re-enter
    // startNextQueuedWriteLocked() and dispatch a new WriteValueAsync that
    // cancels THIS blocking write (observed: "always Canceled" during loop
    // mode disconnect).
    {
        std::lock_guard l(m_mtx);
        if (pimpl->pendingWrite)
        {
            try { pimpl->pendingWrite.Cancel(); }
            catch (const winrt::hresult_error&) {}
            pimpl->pendingWrite = nullptr;
        }
        // Cancel the in-flight queued write and clear the queue so that the
        // Completed callback of the cancelled op sees an empty queue and
        // does NOT chain a new WriteValueAsync on the same characteristic.
        if (pimpl->queuedInFlight)
        {
            try { pimpl->queuedInFlight.Cancel(); }
            catch (const winrt::hresult_error&) {}
            pimpl->queuedInFlight = nullptr;
        }
        pimpl->queuedDispatchPending = false;
        pimpl->queuedFrames.clear();
        pimpl->inFlightWrites.fetch_add(1, std::memory_order_release);
    }

    // Heap-allocated result box — outlives the lambda if the op outlives us.
    auto resultBox = std::make_shared<std::pair<bool, int>>(false, -1);
    auto promise = std::make_shared<std::promise<bool>>();
    auto fut = promise->get_future();

    try
    {
        auto* selfRaw = this;
        auto asyncOp = tx.WriteValueAsync(buffer, GattWriteOption::WriteWithoutResponse);
        {
            std::lock_guard l(m_mtx);
            pimpl->pendingWrite = asyncOp;
        }

        asyncOp.Completed([resultBox, promise, selfRaw](
            winrt::Windows::Foundation::IAsyncOperation<
                winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> const& op,
            winrt::Windows::Foundation::AsyncStatus status)
        {
            auto* selfNC = const_cast<WinRtBleManager*>(selfRaw);
            selfNC->pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);

            const int intStatus = ((int)status);
            int gstat = -1;
            bool ok = false;
            if (intStatus == 0)   // AsyncStatus::Completed
            {
                try { gstat = (int)op.GetResults(); }
                catch (const winrt::hresult_error&) { gstat = -1; }
                ok = (gstat == 0);   // Gatt 0 = GattCommunicationStatus::Success
            }
            // --- DIAGNOSTICS: expose the AsyncStatus so we can tell
            //     "not even Completed" (Canceled/Error/Started) apart from
            //     "Completed but the device rejected the PDU" (Gatt!=Success).
            if (!ok)
            {
                static const char* kAsyncName[4] = { "Completed", "Canceled", "Error", "Started" };
                const char* an = (intStatus >= 0 && intStatus < 4) ? kAsyncName[intStatus] : "Unknown";
                qWarning().noquote() << "sendRawFrameAndWait: write NOT OK —"
                                     << "AsyncStatus:" << intStatus << "(" << an << ")"
                                     << "  GattStatus:"
                                     << (intStatus == 0 ? QString::number(gstat) : QString("n/a (op not Completed)"))
                                     << "  [0=Completed 1=Canceled 2=Error 3=Started; Gatt 0=Success, 1=DeviceUnreachable, 2=InvalidPdu, 20=DeviceNotAvailable, 22=AccessDenied]";
            }
            *resultBox = { ok, gstat };
            try { promise->set_value(ok); }
            catch (const std::future_error&) { /* already set */ }
        });

        // Pump until delegate fires or timeout (10ms ticks)
        const auto deadline = std::chrono::steady_clock::now()
                             + std::chrono::milliseconds(timeout_ms);
        bool done = false;
        while (std::chrono::steady_clock::now() < deadline)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            if (fut.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready)
            {
                done = true;
                break;
            }
        }

        if (done)
        {
            fut.get();
            if (status_out) *status_out = resultBox->second;
            return resultBox->first;   // true only when Completed && Gatt==Success
        }

        // Timeout — cancel and drain briefly
        try { asyncOp.Cancel(); } catch (...) {}
        for (int i = 0; i < 5; ++i)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            if (fut.wait_for(std::chrono::milliseconds(5)) == std::future_status::ready)
                break;
        }
        return false; // timed out
    }
    catch (const winrt::hresult_error& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        const wchar_t* msg = ex.message().c_str();
        qWarning() << "dispatchRawFrameAndWait: WinRT exception:"
                     << (msg && *msg ? QString::fromWCharArray(msg).toStdString() : std::string("unknown"));
        return false;
    }
    catch (const std::exception& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        qWarning() << "dispatchRawFrameAndWait: C++ exception:" << ex.what();
        return false;
    }
}

// ---------------------------------------------------------------------------
// sendRawFrameAndWait — public blocking raw-frame write.
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doSendRawFrameAndWait on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::sendRawFrameAndWait(const std::vector<uint8_t>& frame,
                                          int timeout_ms,
                                          int* status_out)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doSendRawFrameAndWait(frame, timeout_ms, status_out);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, &frame, timeout_ms, status_out]() {
        result = doSendRawFrameAndWait(frame, timeout_ms, status_out);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
bool WinRtBleManager::doSendRawFrameAndWait(const std::vector<uint8_t>& frame,
                                            int timeout_ms,
                                            int* status_out)
{
    if (!m_connected.load(std::memory_order_acquire))
    {
        if (status_out) *status_out = -1;
        return false;
    }
    return dispatchRawFrameAndWait(frame, timeout_ms, status_out);
}

// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doSendSpeedCommandAndWait on the BLE thread.
// ---------------------------------------------------------------------------
bool WinRtBleManager::sendSpeedCommandAndWait(uint8_t speed,
                                               int timeout_ms,
                                               int* status_out)
{
    if (QThread::currentThread() == pimpl->bleThread)
        return doSendSpeedCommandAndWait(speed, timeout_ms, status_out);
    if (!pimpl->bleThread->isRunning())
        return false;
    bool result = false;
    QMetaObject::invokeMethod(this, [this, &result, speed, timeout_ms, status_out]() {
        result = doSendSpeedCommandAndWait(speed, timeout_ms, status_out);
    }, Qt::BlockingQueuedConnection);
    return result;
}

// ---------------------------------------------------------------------------
// doSendSpeedCommandAndWait — blocking variant (pumps events until GATT result)
// ---------------------------------------------------------------------------
bool WinRtBleManager::doSendSpeedCommandAndWait(uint8_t speed,
                                                int timeout_ms,
                                                int* status_out)
{
    if (status_out) *status_out = -1;
    if (!m_connected.load(std::memory_order_acquire))
        return false;

    GattCharacteristic tx{ nullptr };
    DeviceProtocolMode mode = DeviceProtocolMode::Unknown;
    {
        std::lock_guard l(m_mtx);
        tx = pimpl->txCharacteristic;
        mode = m_protocolMode;
    }
    if (!tx)
    {
        qWarning() << "sendSpeedCommandAndWait: TX characteristic not bound";
        return false;
    }

    std::vector<unsigned char> payload;
    if (mode == DeviceProtocolMode::LegacyHismith)
    {
        const unsigned char idx = 0x04;
        const unsigned char checksum = (unsigned char)(speed + idx);
        payload = { 0xAA, idx, speed, checksum };
    }
    else if (mode == DeviceProtocolMode::HismithMini)
    {
        payload = generateModbusPacketForSpeed(speed);
    }
    else
    {
        qWarning() << "sendSpeedCommandAndWait: protocol mode unresolved";
        return false;
    }

    DataWriter writer;
    for (const auto b : payload) writer.WriteByte(b);
    auto buffer = writer.DetachBuffer();

    // LATEST-WINS: cancel any pending write
    {
        std::lock_guard l(m_mtx);
        if (pimpl->pendingWrite)
        {
            try { pimpl->pendingWrite.Cancel(); }
            catch (const winrt::hresult_error&) {}
            pimpl->pendingWrite = nullptr;
        }
        pimpl->inFlightWrites.fetch_add(1, std::memory_order_release);
    }

    // Heap-allocated result box — outlives the lambda if the op outlives us.
    //   first  = whether the Completed delegate fired within the timeout
    //   second = GattCommunicationStatus as int; -1 means "no result".
    auto resultBox = std::make_shared<std::pair<bool, int>>(false, -1);
    auto promise = std::make_shared<std::promise<bool>>();
    auto fut = promise->get_future();

    try
    {
        auto* selfRaw = this;
        auto asyncOp = tx.WriteValueAsync(buffer, GattWriteOption::WriteWithoutResponse);
        {
            std::lock_guard l(m_mtx);
            pimpl->pendingWrite = asyncOp;
        }

        asyncOp.Completed([resultBox, promise, selfRaw, speed](
            winrt::Windows::Foundation::IAsyncOperation<
                winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> const& op,
            winrt::Windows::Foundation::AsyncStatus status)
        {
            auto* selfNC = const_cast<WinRtBleManager*>(selfRaw);
            selfNC->pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);

            const int intStatus = ((int)status);
            int gstat = -1;
            bool ok = false;
            if (intStatus == 0)   // AsyncStatus::Completed
            {
                try { gstat = (int)op.GetResults(); }
                catch (const winrt::hresult_error&) { gstat = -1; }
                ok = (gstat == 0);   // Gatt 0 = GattCommunicationStatus::Success
            }
            // --- DIAGNOSTICS (item 1): expose the AsyncStatus so we can tell
            //     "not even Completed" (Canceled/Error/Started) apart from
            //     "Completed but the device rejected the PDU" (Gatt!=Success).
            if (!ok)
            {
                static const char* kAsyncName[4] = { "Completed", "Canceled", "Error", "Started" };
                const char* an = (intStatus >= 0 && intStatus < 4) ? kAsyncName[intStatus] : "Unknown";
                qWarning().noquote() << "sendSpeedCommandAndWait: write NOT OK —"
                                     << "AsyncStatus:" << intStatus << "(" << an << ")"
                                     << "  GattStatus:"
                                     << (intStatus == 0 ? QString::number(gstat) : QString("n/a (op not Completed)"))
                                     << "  (speed=" << (int)speed << ")"
                                     << "  [0=Completed 1=Canceled 2=Error 3=Started; Gatt 0=Success, 2=InvalidPdu]";
            }
            *resultBox = { ok, gstat };
            try { promise->set_value(ok); }
            catch (const std::future_error&) { /* already set */ }
        });

        // Pump until delegate fires or timeout (10ms ticks)
        const auto deadline = std::chrono::steady_clock::now()
                             + std::chrono::milliseconds(timeout_ms);
        bool done = false;
        while (std::chrono::steady_clock::now() < deadline)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            if (fut.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready)
            {
                done = true;
                break;
            }
        }

        if (done)
        {
            fut.get();
            if (status_out) *status_out = resultBox->second;
            return resultBox->first;   // true only when Completed && Gatt==Success
        }

        // Timeout — cancel and drain briefly
        try { asyncOp.Cancel(); } catch (...) {}
        for (int i = 0; i < 5; ++i)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            if (fut.wait_for(std::chrono::milliseconds(5)) == std::future_status::ready)
                break;
        }
        return false; // timed out
    }
    catch (const winrt::hresult_error& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        const wchar_t* msg = ex.message().c_str();
        qWarning() << "sendSpeedCommandAndWait: WinRT exception:"
                     << (msg && *msg ? QString::fromWCharArray(msg).toStdString() : std::string("unknown"));
        return false;
    }
    catch (const std::exception& ex)
    {
        pimpl->inFlightWrites.fetch_sub(1, std::memory_order_release);
        qWarning() << "sendSpeedCommandAndWait: C++ exception:" << ex.what();
        return false;
    }
}

// ---------------------------------------------------------------------------
// Teardown (BLOCKING: full drain + explicit Cancel + message pump)
// ---------------------------------------------------------------------------
// Marshaled wrapper — dispatches to doDisconnectDevice on the BLE thread.
// ---------------------------------------------------------------------------
void WinRtBleManager::disconnectDevice()
{
    if (QThread::currentThread() == pimpl->bleThread)
    {
        doDisconnectDevice();
        return;
    }
    if (!pimpl->bleThread->isRunning())
        return;
    QMetaObject::invokeMethod(this, [this]() {
        doDisconnectDevice();
    }, Qt::BlockingQueuedConnection);
}

// ---------------------------------------------------------------------------
void WinRtBleManager::doDisconnectDevice()
{
    const bool wasConnected = m_connected.load(std::memory_order_relaxed);

    // 1. Stop new sends by clearing the TX characteristic first so concurrent
    // sendSpeedCommand() sees it missing and drops the packet.
    {
        std::lock_guard l(m_mtx);
        pimpl->txCharacteristic = nullptr;
        m_protocolMode = DeviceProtocolMode::Unknown;
        pimpl->pendingCancelledDuringDrain = 0;
        pimpl->drainDurationMs = 0;
    }

    // The link is going away: cancel-driven failures during this drain
    // must not be attributed to a future session. Reset the delivery
    // verification counters (a fresh connect resets them again anyway).
    pimpl->queuedWriteFailures.store(0, std::memory_order_release);
    pimpl->queuedWriteHardFailures.store(0, std::memory_order_release);

    if (wasConnected)
    {
        const auto t0 = std::chrono::steady_clock::now();
        const auto deadline = t0 + std::chrono::milliseconds(800);

        // 2. Explicitly CANCEL any pending write (LATEST-WINS pendingWrite
        // AND the strict-sequential queued in-flight op). Without this, a
        // stalled write whose Completed delegate has not yet fired on this
        // thread would keep inFlightWrites > 0 forever, and the drain loop
        // below would time out (the infamous "still in flight after 500ms
        // drain — abandoning" log line). The remaining queued frames are
        // dropped: the link is going away, so they would be lost anyway.
        {
            winrt::Windows::Foundation::IAsyncOperation<
            winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> pending;
            winrt::Windows::Foundation::IAsyncOperation<
            winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus> queued;
            {
                std::lock_guard l(m_mtx);
                pending = pimpl->pendingWrite;
                pimpl->pendingWrite = nullptr;
                queued = pimpl->queuedInFlight;
                pimpl->queuedInFlight = nullptr;
                pimpl->queuedFrames.clear();
            }
            if (pending)
            {
                try { pending.Cancel(); }
                catch (const winrt::hresult_error&) { /* already finished */ }
                ++pimpl->pendingCancelledDuringDrain;
            }
            if (queued)
            {
                try { queued.Cancel(); }
                catch (const winrt::hresult_error&) { /* already finished */ }
                ++pimpl->pendingCancelledDuringDrain;
            }
        }

        // 3. Pump the Windows message loop until inFlightWrites drains
        // to zero OR deadline is hit. WinRT Completed delegates fire on
        // this thread via PostMessage — processEvents() delivers them.
        // The previous implementation used std::this_thread::yield()
        // which spins WITHOUT ever dispatching those messages → the
        // drain could never finish within 500ms even though the write
        // had ALREADY completed on the link.
        while (pimpl->inFlightWrites.load(std::memory_order_acquire) > 0
               && std::chrono::steady_clock::now() < deadline)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }

        const int remaining = pimpl->inFlightWrites.load(std::memory_order_relaxed);
        pimpl->drainDurationMs = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::steady_clock::now() - t0).count();

        if (remaining > 0)
        {
            qWarning() << "disconnectDevice:" << remaining
                       << "write(s) STILL in flight after"
                       << pimpl->drainDurationMs << "ms drain"
                       << "(canceled" << pimpl->pendingCancelledDuringDrain
                       << "pending) — abandoning";
        }
        else
        {
            qDebug() << "disconnectDevice: drain complete in"
                     << pimpl->drainDurationMs << "ms"
                     << "(canceled" << pimpl->pendingCancelledDuringDrain
                     << "pending)"
                     << (pimpl->drainDurationMs > 500 ? " — SLOW" : "");
        }

        // 4. Clear the ConnectionParametersChanged and Fredorch FFB2 notify
        // subscription tokens. We do NOT need to explicitly revoke them:
        // dropping `pimpl->device` in step 5 destroys the COM object, which
        // auto-detaches all its handlers. Moving the tokens out just clears
        // the binding slots so a future connect() does not see stale tokens.
        {
            winrt::event_token token;
            winrt::event_token notifyToken;
            {
                std::lock_guard l(m_mtx);
                token = std::move(pimpl->connectParamsToken);
                notifyToken = std::move(pimpl->fredorchNotifyToken);
            }
            // Scope-exit: both tokens are destroyed; the remove_* slots run
            // and the handlers are released. (cppwinrt event_token is
            // move-only; no .revoke() method needed.)
        }

        // 5. Release the BluetoothLEDevice — drops the COM reference and asks
        // Windows to close the physical BLE link, freeing it for Intiface.
        {
            std::lock_guard l(m_mtx);
            pimpl->gattSession = nullptr; // drop the active session first so the driver
                                          // sees the session end before the device ref
            pimpl->device = nullptr;
        }

        m_connected.store(false, std::memory_order_release);
        qDebug() << "disconnectDevice: BLE link closed, GATT handles released.";
    }
}

// ---------------------------------------------------------------------------
// Packet builders (private)
// ---------------------------------------------------------------------------
std::vector<uint8_t>
WinRtBleManager::generateModbusPacketForSpeed(uint8_t speed)
{
    // Modbus RTU frame:
    //   01     : unit id (slave)
    //   10     : function "write multiple registers"
    //   00 6B  : start register 0x006B (motor control register block)
    //   00 05  : quantity = 5 registers (10 bytes)
    //   0A    : byte count = 10
    //   [10 payload bytes]
    //   CRC16 (Low, High)
    std::vector<uint8_t> frame;
    frame.reserve(20);
    frame.push_back(0x01);
    frame.push_back(0x10);
    frame.push_back(0x00); frame.push_back(0x6B);
    frame.push_back(0x00); frame.push_back(0x05);
    frame.push_back(0x0A);
    // 5 registers x 2 bytes: speed-out, speed-in, pos-in, pos-out, repeat
    frame.push_back(0x00); frame.push_back(speed);
    frame.push_back(0x00); frame.push_back(speed);
    frame.push_back(0x00); frame.push_back(0x90); // 144 = center
    frame.push_back(0x00); frame.push_back(0x90);
    frame.push_back(0x00); frame.push_back(0x01);

    const auto crc = calculateCRC16(frame);
    frame.push_back(static_cast<uint8_t>(crc & 0xFF));
    frame.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
    return frame;
}

uint16_t
WinRtBleManager::calculateCRC16(const std::vector<uint8_t>& data)
{
    // CRC-16/MODBUS polynomial 0xA001 (reflected).
    uint16_t crc = 0xFFFF;
    for (auto b : data)
    {
        crc ^= static_cast<uint16_t>(b);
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
