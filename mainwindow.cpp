#include "mainwindow.h"
#include "./ui_mainwindow.h"
#include "HighPrecisionTimerGuard.h"
#include "ThreadAffinity.h"
#include <thread>
#include <condition_variable>
#include <mutex>

#define HOTKEY_PAUSE_ID                               1
#define HOTKEY_RESUME_ID                              2
#define HOTKEY_STOP_ID                                3
#define HOTKEY_USE_MODIFY_FUNSCRIPT_FUNCTIONS_ID      4
#define FUNSCRIPT_TIME_SHIFT_UP_ID                    5
#define FUNSCRIPT_TIME_SHIFT_DOWN_ID                  6
#define MAX_DEVICE_POS_UP_ID                          7
#define MAX_DEVICE_POS_DOWN_ID                        8

//---------------------------------------------------------------

void StartWorker::doWork()
{
    g_work_in_progress = true;
    // P-core pin (T3, see ThreadAffinity.h). All 4 worker types share P-core
    // index 1 because they are mutually exclusive via g_work_in_progress —
    // only ONE of them is ever running on this thread at any given moment,
    // so a single P-core slot is sufficient for the whole worker pool.
    ::ThreadAffinity::pinCurrentThread(/*idx=*/1, ::ThreadAffinity::kTagWorkerMainLoop);

    g_runing_funscript_hismith = false;
    g_runing_funscript_fredorch = false;
    g_funscript_hismith = false;
    g_funscript_fredorch = false;

    g_initial_start = true;
    g_stop_run = false;
    g_pause = false;

    if (p_parent->ui->Devices->currentText().contains(QLatin1String("yxlinks"), Qt::CaseInsensitive))
    {
        g_funscript_fredorch = true;
        run_fredorch_funscript();
    }
    else
    {
        g_funscript_hismith = true;
        run_funscript();
    }

    emit resultReady();
}

void StartController::handleResults()
{
    g_stop_run = false;
    g_work_in_progress = false;
    show_msg("", 0, MessageType::Clean);
    p_parent->show();
    p_parent->trayIcon->hide();
}

//---------------------------------------------------------------

void GetStatisticsWorker::doWork()
{
    g_work_in_progress = true;
    // P-core pin (T3, see ThreadAffinity.h) — same P-core #1 as the other
    // 3 workers, because they are all mutually exclusive via
    // g_work_in_progress.
    ::ThreadAffinity::pinCurrentThread(/*idx=*/1, ::ThreadAffinity::kTagWorkerMainLoop);

    p_parent->ui->getStatistics->setText(QString("Stop Get Hismith Statistics Data"));
    get_statistics_with_hismith(p_parent->ui->startSpeed->text().toInt(), p_parent->ui->endSpeed->text().toInt());
    emit resultReady();
}

void GetStatisticsController::handleResults()
{
    g_stop_run = false;
    g_work_in_progress = false;
    p_parent->ui->getStatistics->setText(QString("Get Hismith Statistics Data"));
}

//---------------------------------------------------------------

void TestWorker::doWork(int speed)
{
    g_work_in_progress = true;
    // P-core pin (T3, see ThreadAffinity.h) — same P-core #1 as the other
    // 3 workers, mutually exclusive via g_work_in_progress.
    ::ThreadAffinity::pinCurrentThread(/*idx=*/1, ::ThreadAffinity::kTagWorkerMainLoop);

    test_hismith(speed);
    emit resultReady();
}

void TestController::handleResults()
{
    g_stop_run = false;
    g_work_in_progress = false;
}

//---------------------------------------------------------------

void FredorchTestWorker::doWork()
{
    g_work_in_progress = true;
    // P-core pin (T3, see ThreadAffinity.h) — same P-core #1 as the other
    // workers, mutually exclusive via g_work_in_progress.
    ::ThreadAffinity::pinCurrentThread(/*idx=*/1, ::ThreadAffinity::kTagWorkerMainLoop);

    test_FredorchF21S();
    emit resultReady();
}

void FredorchTestController::handleResults()
{
    g_stop_run = false;
    g_work_in_progress = false;
}

//---------------------------------------------------------------

void FredorchGetStatisticsWorker::doWork()
{
    g_work_in_progress = true;
    ::ThreadAffinity::pinCurrentThread(/*idx=*/1, ::ThreadAffinity::kTagWorkerMainLoop);

    p_parent->ui->getFredorchStatistics->setText(QString("Stop Get Fredorch Statistics Data"));
    get_statistics_with_fredorch(
        p_parent->ui->startFredorchSpeed->text().toInt(),
        p_parent->ui->endFredorchSpeed->text().toInt(),
        p_parent->ui->maxFredorchPos->text().toInt()
    );
    emit resultReady();
}

void FredorchGetStatisticsController::handleResults()
{
    g_stop_run = false;
    g_work_in_progress = false;
    p_parent->ui->getFredorchStatistics->setText(QString("Get Fredorch Statistics Data"));
}

//---------------------------------------------------------------

void PerfWorker::doWork(int speed)
{
    g_work_in_progress = true;
    // P-core pin (T3, see ThreadAffinity.h) — same P-core #1 as the other
    // 3 workers, mutually exclusive via g_work_in_progress.
    ::ThreadAffinity::pinCurrentThread(/*idx=*/1, ::ThreadAffinity::kTagWorkerMainLoop);

    get_performance_with_hismith(speed);
    emit resultReady();
}

void PerfController::handleResults()
{
    g_stop_run = false;
    g_work_in_progress = false;
}

//---------------------------------------------------------------

UINT get_key_mod(QString &ks)
{
    UINT res = 0;
    for (QString &str: ks.split("+"))
    {
        if(str == "Ctrl")
        {
            res |= MOD_CONTROL;
        }
        else if(str == "Alt")
        {
            res |= MOD_ALT;
        }
        else if(str == "Shift")
        {
            res |= MOD_SHIFT;
        }
    }
    return res;
}

UINT get_key(QString &ks)
{
    return QKeySequence(ks.split("+").last())[0];
}

void MainWindow::RegisterHotKeys()
{
    RegisterHotKey(
        (HWND)this->window()->winId(),
        HOTKEY_STOP_ID,
        get_key_mod(g_hotkey_stop) | MOD_NOREPEAT,
        get_key(g_hotkey_stop));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        HOTKEY_PAUSE_ID,
        get_key_mod(g_hotkey_pause) | MOD_NOREPEAT,
        get_key(g_hotkey_pause));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        HOTKEY_RESUME_ID,
        get_key_mod(g_hotkey_resume) | MOD_NOREPEAT,
        get_key(g_hotkey_resume));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        HOTKEY_USE_MODIFY_FUNSCRIPT_FUNCTIONS_ID,
        get_key_mod(g_hotkey_use_modify_funscript_functions) | MOD_NOREPEAT,
        get_key(g_hotkey_use_modify_funscript_functions));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        FUNSCRIPT_TIME_SHIFT_UP_ID,
        get_key_mod(g_hotkey_funscript_time_shift_up) | MOD_NOREPEAT,
        get_key(g_hotkey_funscript_time_shift_up));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        FUNSCRIPT_TIME_SHIFT_DOWN_ID,
        get_key_mod(g_hotkey_funscript_time_shift_down) | MOD_NOREPEAT,
        get_key(g_hotkey_funscript_time_shift_down));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        MAX_DEVICE_POS_UP_ID,
        get_key_mod(g_hotkey_max_device_pos_up) | MOD_NOREPEAT,
        get_key(g_hotkey_max_device_pos_up));

    RegisterHotKey(
        (HWND)this->window()->winId(),
        MAX_DEVICE_POS_DOWN_ID,
        get_key_mod(g_hotkey_max_device_pos_down) | MOD_NOREPEAT,
        get_key(g_hotkey_max_device_pos_down));

    stopStartAction->setText(tr("Stop Run\t") + g_hotkey_stop);
    pauseStartAction->setText(tr("Pause Run\t") + g_hotkey_pause);
    resumeStartAction->setText(tr("Resume Run\t") + g_hotkey_resume);
    funscriptTimeShiftUpStartAction->setText(tr("Funscript Time Shift Up\t") + g_hotkey_funscript_time_shift_up);
    funscriptTimeShiftDownStartAction->setText(tr("Funscript Time Shift Down\t") + g_hotkey_funscript_time_shift_down);

    maxDevicePosUpStartAction->setText(tr("Max Device Pos Up\t") + g_hotkey_max_device_pos_up);
    maxDevicePosDownStartAction->setText(tr("Max Device Pos Down\t") + g_hotkey_max_device_pos_down);

    useModifyFunscriptFunctionsAction->setText(tr("Change Use Modify Funscript Functions\t") + g_hotkey_use_modify_funscript_functions);
}

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), ctrlStart(this), ctrlGetStatistics(this), ctrlTest(this), ctrlPerformance(this), ctrlFredorchTest(this), ctrlFredorchGetStatistics(this)
    , ui(new Ui::MainWindow)
{
    ui->setupUi(this);

    connect(ui->getWebcamLatency, &QPushButton::released, this, &MainWindow::handleGetWebcamLatency);
    connect(ui->startButton, &QPushButton::released, this, &MainWindow::handleStartButton);
    connect(ui->testButton, &QPushButton::released, this, &MainWindow::handleTestButton);
    connect(ui->testButtonFredorchF21S, &QPushButton::released, this, &MainWindow::handleTestButtonFredorchF21S);
    connect(ui->testConnectToFredorch, &QPushButton::released, this, &MainWindow::handleTestConnectToFredorch);
    connect(ui->testDisconnectFromFredorch, &QPushButton::released, this, &MainWindow::handleTestDisconnectFromFredorch);
    connect(ui->testFredorchMoveToForward, &QPushButton::released, this, &MainWindow::handleTestFredorchMoveToForward);
    connect(ui->testFredorchMoveToBackward, &QPushButton::released, this, &MainWindow::handleTestFredorchMoveToBackward);
    connect(ui->testCameraButton, &QPushButton::released, this, &MainWindow::handleTestCameraButton);
    connect(ui->testCameraWithFredorchF21S, &QPushButton::released, this, &MainWindow::handleTestCameraWithFredorchF21S);
    connect(ui->refreshDevices, &QPushButton::released, this, &MainWindow::handleRefreshDevicesButton);
    connect(ui->getPerformance, &QPushButton::released, this, &MainWindow::handleGetPerformance);
    connect(ui->getStatistics, &QPushButton::released, this, &MainWindow::handleGetStatistics);
    connect(ui->getFredorchStatistics, &QPushButton::released, this, &MainWindow::handleGetFredorchStatistics);

    connect(ui->actionSave_Settings, &QAction::triggered, this, &MainWindow::handleSaveSettings);
    connect(ui->actionExit, &QAction::triggered, this, &MainWindow::handleExit);

    connect(ui->speedLimit, SIGNAL(textChanged(const QString&)), this, SLOT(handleSpeedLimitChanged()));
    connect(ui->minRelativeMove, SIGNAL(textChanged(const QString&)), this, SLOT(handleMinRelativeMoveChanged()));
    connect(ui->maxDevicePos, SIGNAL(textChanged(const QString&)), this, SLOT(handleMaxDevicePosChanged()));
    connect(ui->maxSegments, SIGNAL(textChanged(const QString&)), this, SLOT(handleMaxSegmentsChanged()));
    connect(ui->maxSegmentsBetweenPlateaus, SIGNAL(textChanged(const QString&)), this, SLOT(handleMaxSegmentsBetweenPlateausChanged()));
    connect(ui->minSegmentDurationForwardMs, SIGNAL(textChanged(const QString&)), this, SLOT(handleMinSegmentDurationForwardMsChanged()));
    connect(ui->minSegmentDurationBackwardMs, SIGNAL(textChanged(const QString&)), this, SLOT(handleMinSegmentDurationBackwardMsChanged()));

    connect(ui->modifyFunscript, SIGNAL(stateChanged(int)), this, SLOT(handleModifyFunscriptChanged()));
    connect(ui->functionsMoveVariants, SIGNAL(editTextChanged(const QString&)), this, SLOT(handleFunctionsMoveVariantsChanged(const QString&)));
    connect(ui->functionsMoveVariants, SIGNAL(customContextMenuRequested(QPoint)), this, SLOT(handleFunctionsMoveVariantsContextMenuRequested(QPoint)));
    connect(ui->functionsMoveVariants->lineEdit(), SIGNAL(editingFinished()), SLOT(handleFunctionsMoveVariantsEditingFinished()));
    ui->functionsMoveVariants->installEventFilter(this);

    chart = new QChart();
    chart->legend()->hide();
    chart->setTitle("Modify Funscript Function");
    chart->setMargins(QMargins(0, 0, 0, 0));
    QChartView* chartView = new QChartView(chart);
    chartView->setRenderHint(QPainter::Antialiasing);
    QVBoxLayout* layout = new QVBoxLayout(ui->chartFrame);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(chartView);

    connect(ui->functionsMoveInOutVariants, SIGNAL(editTextChanged(const QString&)), this, SLOT(handleFunctionsMoveInOutVariantsChanged(const QString&)));
    connect(ui->functionsMoveInOutVariants, SIGNAL(customContextMenuRequested(QPoint)), this, SLOT(handleFunctionsMoveInOutVariantsContextMenuRequested(QPoint)));
    connect(ui->functionsMoveInOutVariants->lineEdit(), SIGNAL(editingFinished()), SLOT(handleFunctionsMoveInOutVariantsEditingFinished()));
    ui->functionsMoveInOutVariants->installEventFilter(this);

    //-------------------

    trayIconMenu = new QMenu(this);

    stopStartAction = new QAction(tr("Stop Run"), this);
    connect(stopStartAction, &QAction::triggered, this, &MainWindow::handleStopStart);
    trayIconMenu->addAction(stopStartAction);

    pauseStartAction = new QAction(tr("Pause Run"), this);
    connect(pauseStartAction, &QAction::triggered, this, &MainWindow::handlePauseStart);
    trayIconMenu->addAction(pauseStartAction);

    resumeStartAction = new QAction(tr("Resume Run"), this);
    connect(resumeStartAction, &QAction::triggered, this, &MainWindow::handleResumeStart);
    trayIconMenu->addAction(resumeStartAction);

    funscriptTimeShiftUpStartAction = new QAction(tr("Funscript Time Shift Up"), this);
    connect(funscriptTimeShiftUpStartAction, &QAction::triggered, this, &MainWindow::handleFunscriptTimeShiftUpStart);
    trayIconMenu->addAction(funscriptTimeShiftUpStartAction);

    funscriptTimeShiftDownStartAction = new QAction(tr("Funscript Time Shift Down"), this);
    connect(funscriptTimeShiftDownStartAction, &QAction::triggered, this, &MainWindow::handleFunscriptTimeShiftDownStart);
    trayIconMenu->addAction(funscriptTimeShiftDownStartAction);

    maxDevicePosUpStartAction = new QAction(tr("Max Device Pos Up"), this);
    connect(maxDevicePosUpStartAction, &QAction::triggered, this, &MainWindow::handleMaxDevicePosUpStart);
    trayIconMenu->addAction(maxDevicePosUpStartAction);

    maxDevicePosDownStartAction = new QAction(tr("Max Device Pos Down"), this);
    connect(maxDevicePosDownStartAction, &QAction::triggered, this, &MainWindow::handleMaxDevicePosDownStart);
    trayIconMenu->addAction(maxDevicePosDownStartAction);

    useModifyFunscriptFunctionsAction = new QAction(tr("Change Use Modify Funscript Functions"), this);
    connect(useModifyFunscriptFunctionsAction, &QAction::triggered, this, &MainWindow::handleUseModifyFunscriptFunctions);
    trayIconMenu->addAction(useModifyFunscriptFunctionsAction);

    exitAction = new QAction(tr("Exit"), this);
    connect(exitAction, &QAction::triggered, this, &MainWindow::handleTrayExit);
    trayIconMenu->addAction(exitAction);

    trayIcon = new QSystemTrayIcon(this);
    trayIcon->setContextMenu(trayIconMenu);

    QIcon icon(":/images/icon.ico");
    trayIcon->setIcon(icon);
    setWindowIcon(icon);

    trayIcon->setToolTip(QString("Multi-Drive Funscript Player v") + g_cur_version);
    setWindowTitle(QString("Multi-Drive Funscript Player v") + g_cur_version);

    QIcon iconOpenFunscript(":/images/folder.png");
    ui->openFunscript->setIcon(iconOpenFunscript);
    connect(ui->openFunscript, &QToolButton::released, this, &MainWindow::handleOpenFunscript);

    connect(ui->checkFunscript, &QPushButton::released, this, &MainWindow::handleCheckFunscript);

    connect(this, &MainWindow::errorOccurred, this, &MainWindow::showErrorMsg, Qt::QueuedConnection);
    connect(this, &MainWindow::warningOccurred, this, &MainWindow::showWarningMsg, Qt::QueuedConnection);
    connect(this, &MainWindow::msgOccurred, this, &MainWindow::showMsg, Qt::QueuedConnection);

    ui->DeviceConnectionTypes->clear();
    ui->DeviceConnectionTypes->addItem(g_winrt_ble);
    ui->DeviceConnectionTypes->addItem(g_intiface);

    ui->TargetDevices->clear();
    ui->TargetDevices->addItem("Hismith");
    ui->TargetDevices->addItem("Fredorch F21S");

    connect(ui->tabWidgetForDeviceTypes, &QTabWidget::currentChanged, this, [this](int index) {
        ui->TargetDevices->setCurrentIndex(index);
        });

    // Allocate the BLE manager ONCE for the lifetime of the program.
    // All calls into it are now synchronous; the only signals we use from it
    // are convenience ones (deviceConnected / errorOccurred) for log output.
    // parent = nullptr because the manager owns a dedicated QThread and
    // must be moved to it (a parented QObject cannot be moved).
    // We explicitly delete it in ~MainWindow() before delete ui.
    m_bleManager = new WinRtBleManager(nullptr);

    // Allocate the Fredorch F21S Program Mode controller ONCE for the
    // lifetime of the program. It sits on top of m_bleManager and is the
    // entry point for F21S control (moveTo / stop). It is NOT connected
    // here — connect() is called on demand from the transport dispatcher.
    {
        FredorchF21sController::Config fc;
        fc.throttleMs = 90;
        fc.useStepBlock = true;      // 5-register step block (0x10) — documented encoding
        fc.connectTimeoutMs = 8000;
        fc.deviceName = "F21S";
        m_fredorch = new FredorchF21sController(m_bleManager, fc);
    }

    // Log-only hookup: surface BLE connection events on the main window
    // status bar (no UI state is driven by these signals anymore).
    connect(m_bleManager, &WinRtBleManager::deviceConnected, this, [this]() {
            qDebug() << "BLE: device connected (handshake complete)";
        }, Qt::QueuedConnection);
    connect(m_bleManager, &WinRtBleManager::errorOccurred, this, [this](const QString& e) {
            qWarning() << "BLE: error:" << e;
        }, Qt::QueuedConnection);
}

void MainWindow::handleOpenFunscript()
{
    funscript = QDir::toNativeSeparators(QFileDialog::getOpenFileName(this,
        tr("Open Funscript"), "", tr("Funscripts (*.funscript)")));
    ui->funscriptPathEdit->setText(funscript);
}

// ---------------------------------------------------------------------------
// Fredorch F21S / T8 Program Mode transport (minimal wiring)
// ---------------------------------------------------------------------------

// Parse a Bluetooth MAC address string into a 48-bit uint64 address.
// Accepts "AA:BB:CC:DD:EE:FF", "AA-BB-CC-DD-EE-FF", "AABBCCDDEEFF",
// "0xAABBCCDDEEFF" and "0x00AA:BB:CC:DD:EE:FF". Returns false on failure.
static bool parseBleMacAddress(const QString& macIn, uint64_t& outAddress)
{
    QString s = macIn.trimmed();

    // Strip a leading "0x" / "0X" prefix (case-insensitive).
    if (s.size() >= 2 && s[0] == '0'
        && (s[1] == 'x' || s[1] == 'X'))
    {
        s = s.mid(2);
    }

    // Remove any separators: ':', '-', '.', ' '.
    QString hex;
    hex.reserve(s.size());
    for (QChar c : s)
    {
        const QChar low = c.toLower();
        if (low >= '0' && low <= '9')      hex.append(low);
        else if (low >= 'a' && low <= 'f') hex.append(low);
        // other characters (':' '-' '.' ' ' 'x') are dropped
    }

    if (hex.size() != 12)
    {
        return false;
    }

    bool ok = false;
    const uint64_t v = hex.toULongLong(&ok, 16);
    if (!ok || v == 0)
    {
        return false;
    }

    outAddress = v;
    return true;
}

bool MainWindow::connect_to_fredorch(QString bleMacAddress)
{
    if (!m_fredorch)
    {
        error_msg(tr("Fredorch controller is not initialized"));
        return false;
    }

    // If a previous session is active, tear it down first.
    if (m_fredorch->isConnected())
    {
        m_fredorch->disconnect();
    }

    uint64_t addr = 0;
    if (!parseBleMacAddress(bleMacAddress, addr))
    {
        error_msg(tr("Invalid BLE MAC address: %1")
                  .arg(bleMacAddress));
        return false;
    }

    // Point the controller at the requested device and connect.
    // The controller already holds a Config; we update the address here
    // without rebuilding the object (address is read during connect()).
    // We rely on connect() reading m_config.deviceAddress, so we set it
    // via a fresh connect using the address-based overload below.
    //
    // NOTE: FredorchF21sController::connect() uses m_config.deviceAddress.
    // Since the controller was constructed with deviceAddress = 0, we
    // re-target it by storing the parsed address and calling the BLE
    // manager's address-based handshake through the controller.
    qDebug().noquote() << "connect_to_fredorch: target 0x"
                       << QString::number(addr, 16);

    // Delegate to the controller. The controller reads
    // m_config.deviceAddress; to allow per-call addressing we expose the
    // BLE manager handshake path via a dedicated connect with address.
    bool ok = false;
    {
        // Update the controller's target address, then connect.
        // (The controller's public connect() uses its stored config address;
        //  we therefore set it through a helper exposed below.)
        ok = m_fredorch->connectWithAddress(addr);
    }

    if (ok)
    {
        // Marshal to UI thread — showMessage with timeout creates a QTimer
        // which must live on the same thread as the QStatusBar parent.
        QMetaObject::invokeMethod(this, [this]() {
            statusBar()->showMessage(tr("Fredorch F21S: connected (Program Mode)"), 5000);
        }, Qt::QueuedConnection);
        qDebug() << "connect_to_fredorch: SUCCESS";
    }
    else
    {
        error_msg(tr("Fredorch connect failed: %1").arg(m_fredorch->lastError()));
        qWarning().noquote()
            << "connect_to_fredorch: FAILED:"
            << m_fredorch->lastError().toStdString();
    }
    return ok;
}

void MainWindow::disconnect_from_fredorch()
{
    if (!m_fredorch)
    {
        return;
    }

    // Re-entry guard: error_msg() calls disconnect_from_fredorch() internally;
    // if we are already inside disconnect_from_fredorch() (e.g. called from the
    // run_fredorch cleanup chain), skip the second call to avoid infinite
    // recursion.
    static thread_local bool s_inDisconnect = false;
    if (s_inDisconnect)
    {
        return;
    }
    s_inDisconnect = true;

    // Always call disconnect() — the internal guard in
    // FredorchF21sController::disconnect() checks m_bleManager->isConnected()
    // to decide whether stop frames can still be delivered. The old
    // m_fredorch->isConnected() guard here could be stale/false while the
    // BLE link is still alive (e.g. link-loss watchdog cleared m_connected).
    m_fredorch->disconnect();

    const bool linkLost = m_fredorch->isLinkLost();

    if (linkLost)
    {
        // s_inDisconnect is still true here, so error_msg's internal call to
        // disconnect_from_fredorch() hits the re-entry guard and returns.
        error_msg(tr("F21S WARNING: STOP frames not confirmed — device may still be moving!"));
        // Clear the stale flag so a subsequent sequential call (e.g. from the
        // run_fredorch cleanup chain) does NOT trigger a duplicate dialog.
        m_fredorch->clearLinkLost();
    }

    s_inDisconnect = false;

    if (!linkLost)
    {
        QMetaObject::invokeMethod(this, [this]() {
            statusBar()->showMessage(tr("Fredorch F21S: disconnected"), 4000);
        }, Qt::QueuedConnection);
    }

    qDebug() << "disconnect_from_fredorch: done"
             << (linkLost ? "(linkLost=true)" : "(clean)");
}

bool MainWindow::fredorch_reconnect_after_link_loss(uint64_t bleMacAddress,
                                                    const QString& displayName)
{
    if (!m_fredorch || !m_bleManager)
    {
        return false;
    }

    // Tear down the (already dead) link before re-arming the handshake.
    if (m_fredorch->isConnected() || m_bleManager->isConnected())
    {
        m_fredorch->disconnect();
    }

    // The GUI combo box shows a display label: for the YXlinks BT-bridge
    // it is "Fredorch F21S (<raw advertisement name>)", otherwise it equals
    // the raw advertisement name. To match a scan result by NAME we compare
    // against the RAW name, so strip the "Fredorch F21S (...)" wrapper if
    // present.
    QString rawName = displayName;
    const QString wrap = QStringLiteral("Fredorch F21S (");
    if (rawName.startsWith(wrap) && rawName.endsWith(QLatin1Char(')')))
    {
        rawName = rawName.mid(wrap.size(), rawName.size() - wrap.size() - 1);
    }

    uint64_t target = bleMacAddress;
    const int maxAttempts = 3;
    bool ok = false;

    // FAST PATH: attempt a direct address-based connect FIRST (no scan).
    // WinRT can open a connection by the stored 48-bit Bluetooth address
    // (FromIdAsync), so when the device is still advertising at its known
    // address we skip the whole scan window and save several seconds. A
    // freshly-rebroadcast device may need a moment before the GATT handshake
    // is accepted, so we retry a few times with a short pause.
    if (target != 0)
    {
        for (int attempt = 1; attempt <= maxAttempts && !ok; ++attempt)
        {
            ok = connect_to_fredorch(QString::number(target, 16));
            if (!ok && attempt < maxAttempts)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            }
        }
    }

    // SLOW PATH: direct connect failed — the device may have re-advertised at
    // a different (random) address. Scan the air with a NAME early-exit: the
    // scan stops the moment a device with the SAME name is seen, so we do not
    // sit through the full timeout. Then connect to the matched device.
    if (!ok && !rawName.isEmpty())
    {
        const auto devices = m_bleManager->findHismithDevices(6000, rawName);
        uint64_t targetByName = 0;
        for (const auto& d : devices)
        {
            if (d.name.compare(rawName, Qt::CaseInsensitive) == 0)
            {
                targetByName = d.address;
                break;
            }
        }
        if (targetByName != 0)
        {
            target = targetByName;
            qWarning().noquote()
                << "fredorch_reconnect_after_link_loss: direct connect failed;"
                << "matched device by name '" << rawName << "' -> 0x"
                << QString::number(target, 16);
            for (int attempt = 1; attempt <= maxAttempts && !ok; ++attempt)
            {
                ok = connect_to_fredorch(QString::number(target, 16));
                if (!ok && attempt < maxAttempts)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                }
            }
        }
        else
        {
            qWarning().noquote()
                << "fredorch_reconnect_after_link_loss: no device with name '"
                << rawName << "' seen in scan";
        }
    }

    if (!ok)
    {
        qWarning().noquote()
            << "fredorch_reconnect_after_link_loss: reconnection FAILED";
        return false;
    }

    // Successfully reconnected — stop the device motion and report.
    m_fredorch->stop();
    show_msg("Reconnected to the device and it has been stopped.", 8000,
             MessageType::Always);
    qDebug() << "fredorch_reconnect_after_link_loss: SUCCESS — device stopped";
    return true;
}

bool MainWindow::fredorch_moveTo(int targetPos, int speed)
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_moveTo: not connected";
        return false;
    }
    return m_fredorch->moveTo(targetPos, speed);
}

bool MainWindow::fredorch_moveTo(
    const std::vector<FredorchF21sController::FredorchMoveSteps>& steps)
{
    qDebug().noquote() << "fredorch_moveTo(batch): CALLED, steps="
                       << steps.size();
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_moveTo(batch): not connected";
        return false;
    }
    return m_fredorch->moveTo(steps);
}

bool MainWindow::fredorch_moveTo(
    int slotOffset,
    const std::vector<FredorchF21sController::FredorchMoveSteps>& steps,
    QString *p_add_info)
{
    // Extended CALLED log with per-step details
    QString full_details, details;
    QTextStream ts(&full_details);
    for (size_t i = 0; i < steps.size(); ++i)
    {
        if (i > 0) details += "; ";
        details += QString("step slot %1: speed1=%2, pos1=%3, speed2=%4, pos2=%5, repeat=%6")
                          .arg(slotOffset + i)
                          .arg(steps[i].speed1).arg(steps[i].pos1)
                          .arg(steps[i].speed2).arg(steps[i].pos2)
                          .arg(steps[i].repeat);
    }

    ts << "fredorch_moveTo(batch+offset): CALLED, slotOffset="
        << slotOffset << ", steps=" << steps.size()
        << " [" << details << "]";

    if (p_add_info)
    {
        *p_add_info += "\n\t" + full_details;
    }

    qDebug().noquote() << full_details;
    if (!m_fredorch)
    {
        qWarning() << "fredorch_moveTo(batch+offset): controller is not initialized";
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_moveTo(batch+offset): not connected";
        return false;
    }
    bool ok = m_fredorch->moveTo(steps, slotOffset);
    if (!ok)
    {
        qWarning() << "fredorch_moveTo(batch+offset): REJECTED by guard "
                    << "(offset=" << slotOffset << ") — caller must show error_msg";
    }
    return ok;
}

bool MainWindow::fredorch_Play()
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_Play: not connected";
        return false;
    }
    return m_fredorch->play();
}

bool MainWindow::fredorch_Pause()
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_Pause: not connected";
        return false;
    }
    return m_fredorch->pause();
}

bool MainWindow::fredorch_LoopOn()
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_LoopOn: not connected";
        return false;
    }
    return m_fredorch->loopOn();
}

bool MainWindow::fredorch_LoopOff()
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_LoopOff: not connected";
        return false;
    }
    return m_fredorch->loopOff();
}

bool MainWindow::isFredorchBatchRetryFailed()
{
    if (!m_fredorch)
    {
        return false;
    }
    return m_fredorch->isBatchRetryFailed();
}

FredorchF21sController::CmdResult MainWindow::fredorch_lastLoopCmdResult()
{
    if (!m_fredorch)
    {
        return {};
    }
    return m_fredorch->lastLoopCmdResult();
}

FredorchF21sController::CmdResult MainWindow::fredorch_lastPlayCmdResult()
{
    if (!m_fredorch)
    {
        return {};
    }
    return m_fredorch->lastPlayCmdResult();
}

bool MainWindow::fredorch_stop()
{
    if (!m_fredorch)
    {
        return false;
    }
    return m_fredorch->stop();
}

bool MainWindow::fredorch_readPlayState(uint16_t* stateOut, int timeoutMs)
{
    if (!m_fredorch)
    {
        return false;
    }
    return m_fredorch->readPlayState(stateOut, timeoutMs);
}

bool MainWindow::fredorch_readSlot(int slotIndex,
                                   std::vector<uint16_t>* valuesOut,
                                   int timeoutMs)
{
    if (!m_fredorch)
    {
        return false;
    }
    return m_fredorch->readSlot(slotIndex, valuesOut, timeoutMs);
}

bool MainWindow::fredorch_waitForBleNotifications(int timeoutMs)
{
    if (!m_fredorch)
    {
        qWarning().noquote() << "[BLE PROBE] fredorch_waitForBleNotifications: m_fredorch is null";
        return false;
    }
    return m_fredorch->waitForBleNotifications(timeoutMs);
}

bool MainWindow::fredorch_waitForPendingEchoes(int timeoutMs)
{
    if (!m_fredorch)
    {
        qWarning().noquote() << "[ECHO WAIT] fredorch_waitForPendingEchoes: m_fredorch is null";
        return false;
    }
    return m_fredorch->waitForPendingEchoes(timeoutMs);
}

bool MainWindow::fredorch_startLoopRange(int posA, int posB, int speed)
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_startLoopRange: not connected";
        return false;
    }
    return m_fredorch->startLoopRange(posA, posB, speed);
}

bool MainWindow::fredorch_startProgramMode()
{
    if (!m_fredorch)
    {
        return false;
    }
    return m_fredorch->startProgramMode();
}

bool MainWindow::fredorch_startFreeMode()
{
    if (!m_fredorch)
    {
        return false;
    }
    return m_fredorch->startFreeMode();
}

bool MainWindow::fredorch_moveToInFreeMode(const std::vector<int>& positions,
                                           int pauseMs)
{
    if (!m_fredorch)
    {
        return false;
    }
    if (!m_fredorch->isConnected())
    {
        qWarning() << "fredorch_moveToInFreeMode: not connected";
        return false;
    }
    return m_fredorch->moveToInFreeMode(positions, pauseMs);
}

void MainWindow::handleCheckFunscript()
{
    std::vector<QPair<int, double>> funscript_data_maped_full;
    QString result_details;

    funscript = ui->funscriptPathEdit->text();

    if (funscript.size() > 0)
    {
        QFileInfo info(funscript);
        QString fname = info.fileName();
        QString fext = info.suffix();

        if (fext != QString("funscript"))
        {
            funscript = QDir::toNativeSeparators(info.path() + "/" + info.completeBaseName() + ".funscript");
        }

        if (ui->TargetDevices->currentText() == "Hismith")
        {
            speeds_data all_speeds_data;
            get_speed_statistics_data(all_speeds_data);

            if (get_parsed_funscript_data(funscript, funscript_data_maped_full, all_speeds_data, &result_details))
            {
                if (result_details.size() > 0)
                {
                    result_details = QString("File path: ") + funscript + "\n----------\n" + result_details + "\n----------\n";
                }
                else
                {
                    result_details = QString("File path: ") + funscript + "\n----------\nHismith funscript loaded successfully\n----------\n";
                }

                QMessageBox msgBox;
                msgBox.setWindowTitle("Hismith Funscript Check");
                msgBox.setText(result_details);
                msgBox.exec();
            }
        }
        else
        {
            QString result_details, warnings_details;
            bool res = get_fredorch_statistics_data(g_fd);

            if (!res)
            {
                result_details += QString("get_fredorch_statistics_data(...) failed\n");
            }
            else
            {
                fredorch_funscript_data ffd;
                if (get_fredorch_funscript_data(funscript, ffd))
                {
                    std::vector<fredorch_splined_data> splined_data;
                    for (int id = 0; id < static_cast<int>(ffd.strokes_info.size()); ++id)
                    {
                        QString error_details;
                        std::vector<fredorch_splined_data> result;
                        bool genOk;

                        genOk = generate_fredorch_splined_funscript(ffd,
                            ffd.strokes_info[id].stroke_begin_id,
                            ffd.funscript_data[ffd.strokes_info[id].stroke_begin_id].first,
                            -1,
                            ffd.strokes_info[id].stroke_end_id,
                            g_fd,
                            g_max_device_pos,
                            1, g_max_segments, g_max_segments_between_plateaus,
                            g_min_move_duration_near_plateau_planned_ms, g_min_plateau_planned_ms, g_min_stroke_duration_planned_ms,
                            g_max_hold_zone_epsilon, g_min_segment_duration_forward_ms, g_min_segment_duration_backward_ms, result, &error_details);

                        if (genOk)
                        {
                            splined_data.append_range(result);

                            error_details = error_details.split('\n')
                                .filter("warning", Qt::CaseInsensitive)
                                .join('\n');
                            if (error_details.size() > 0)
                            {
                                warnings_details += "----------\n" + error_details + "\n----------\n";
                            }
                        }
                        else
                        {
                            result_details += "----------\n" + error_details + "----------\n";
                        }

                        res = res && genOk;
                    }

                    if (res)
                    {
                        save_splined_funscript(g_root_dir + "\\res_data\\" + info.completeBaseName() + ".splined.funscript", splined_data,
                            				ffd.funscript_data[0].first,
                                            FredorchSplinePlanner::devPosForSecond(g_fd.positions_data, ffd.funscript_data[0].second, g_max_device_pos),
                            				g_fd);
                        save_splined_data_csv(g_root_dir + "\\res_data\\" + info.completeBaseName() + ".splined_data.csv", splined_data);

                        if (warnings_details.size() > 0)
                        {
                            result_details = QString("generate_fredorch_splined_funscript(...) with warnings:\n") + warnings_details;
                        }
                    }
                    else
                    {
                        result_details = QString("generate_fredorch_splined_funscript(...) failed\n") + result_details;
                    }
                }
                else
                {
                    result_details += QString("get_fredorch_funscript_data(...) failed\n");
                }
            }

            if (result_details.size() > 0)
            {
                result_details = QString("File path: ") + funscript + "\n----------\n" + result_details + "----------\n";
            }
            else
            {
                result_details = QString("File path: ") + funscript + "\n----------\nFredorch F21S funscript loaded successfully\n----------\n";
            }

            QMessageBox msgBox;
            msgBox.setWindowTitle("Fredorch F21S Funscript Check");
            msgBox.setText(result_details);
            msgBox.exec();
        }
    }
}

MainWindow::~MainWindow()
{
    g_high_precision_timer_guard.Stop();
    trayIcon->hide();
    UnregisterHotKey((HWND)this->window()->winId(), HOTKEY_PAUSE_ID);
    // Must delete before ui — the BLE manager owns a QThread that is
    // stopped in its destructor (quit + wait).
    delete m_bleManager;
    m_bleManager = nullptr;
    delete ui;
}

void MainWindow::showErrorMsg(const QString& msg) {
    QMessageBox::critical(this, "Error", msg);
}

void MainWindow::showWarningMsg(const QString& msg, const QString& title) {
    QMessageBox::warning(this, title, msg);
}

void MainWindow::showMsg(const QString& msg, const QString& title) {
    QMessageBox::information(this, title, msg);
}

void MainWindow::handleGetWebcamLatency()
{
    get_webcam_latency();
}

void MainWindow::handleStartButton()
{
    g_stop_run = false;
    g_functions_move_in_out_variant = ui->functionsMoveInOutVariants->currentIndex() + 1;
    hide();
    trayIcon->show();
    emit ctrlStart.operate();
}

void MainWindow::handleTestButton()
{
    g_stop_run = false;
    if (!g_work_in_progress)
    {
        emit ctrlTest.operate(ui->testSpeed->text().toInt());
    }
}

void MainWindow::handleTestButtonFredorchF21S()
{
    g_stop_run = false;
    if (!g_work_in_progress)
    {
        emit ctrlFredorchTest.operate();
    }
}

void MainWindow::handleTestConnectToFredorch()
{
    show_msg("", 0, MessageType::Clean);
    show_msg("Test Connect To Fredorch", 2000, MessageType::Always);

    int cur_idx = ui->Devices->currentIndex();
    if (cur_idx < 0 || cur_idx >= ui->Devices->count())
    {
        error_msg("Test Connect To Fredorch: no BLE device selected in the device list.\nPlease press \"Refresh Devices\" first.");
        return;
    }

    uint64_t ble_address = ui->Devices->itemData(cur_idx).toULongLong();
    if (ble_address == 0)
    {
        error_msg("Test Connect To Fredorch: invalid BLE address stored in the device list.\nPlease press \"Refresh Devices\" first.");
        return;
    }

    if (!connect_to_fredorch(QString::number(ble_address, 16)))
    {
        error_msg("Test Connect To Fredorch: failed");
    }
}

void MainWindow::handleTestDisconnectFromFredorch()
{
    show_msg("", 0, MessageType::Clean);
    show_msg("Test Disconnect From Fredorch", 2000, MessageType::Always);
    disconnect_from_fredorch();
}

void MainWindow::handleTestFredorchMoveToForward()
{
    show_msg("", 0, MessageType::Clean);
    show_msg("Test Fredorch Move To Forward", 2000, MessageType::Always);

    if (!m_fredorch || !m_fredorch->isConnected())
    {
        error_msg("Test Fredorch Move To Forward: Fredorch is not connected");
        return;
    }

    if (!fredorch_Pause())
    {
        error_msg("fredorch_Pause() failed");
        return;
    }

    if (!fredorch_moveTo(0, {
        {g_max_device_pos, 5, g_max_device_pos, 5},
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        }))
    {
        error_msg("fredorch_moveTo(...) failed");
        return;
    }

    if (!fredorch_LoopOff())
    {
        error_msg("fredorch_LoopOff() failed");
        return;
    }

    if (!fredorch_Play())
    {
        error_msg("fredorch_Play() failed");
        return;
    }

   /* if (!fredorch_startFreeMode())
    {
        error_msg("fredorch_startFreeMode failed");
        return;
    }

    if (!fredorch_moveToInFreeMode({ 50, 100, 150, 100, 50, 0 }, 3000))
    {
        error_msg("fredorch_moveToInFreeMode(...) failed");
        return;
    }*/

    /*[step slot 0:speed1 = 1, pos1 = 10, speed2 = 2, pos2 = 30, repeat = 1; step slot 1: speed1 = 2, pos1 = 40, speed2 = 1, pos2 = 50, repeat = 1; step slot 2: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 3: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 4: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 5: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 6: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 7: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 8: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 9: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0]
    [step slot 5:speed1 = 1, pos1 = 40, speed2 = 2, pos2 = 30, repeat = 1; step slot 6: speed1 = 0, pos1 = 10, speed2 = 0, pos2 = 0, repeat = 1]*/

    /*[step slot 0:speed1 = 0, pos1 = 10, speed2 = 0, pos2 = 30, repeat = 1]
    [step slot 1:speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0]
    [step slot 5:speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0; step slot 6: speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0]
    [step slot 0:speed1 = 0, pos1 = 50, speed2 = 0, pos2 = 50, repeat = 1]
    [step slot 5:speed1 = 1, pos1 = 40, speed2 = 0, pos2 = 30, repeat = 1; step slot 6: speed1 = 2, pos1 = 20, speed2 = 4, pos2 = 0, repeat = 1]
    [step slot 0:speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0]
    [step slot 5:speed1 = 0, pos1 = 30, speed2 = 0, pos2 = 30, repeat = 1]
    [step slot 6:speed1 = 0, pos1 = 0, speed2 = 0, pos2 = 0, repeat = 0]*/


    //int cur_idx = ui->Devices->currentIndex();
    //if (cur_idx < 0 || cur_idx >= ui->Devices->count())
    //{
    //    error_msg("No BLE device selected in the device list.\nPlease press \"Refresh Devices\" first.");
    //    return;
    //}

    //uint64_t ble_address = ui->Devices->itemData(cur_idx).toULongLong();
    //if (ble_address == 0)
    //{
    //    error_msg("Invalid BLE address stored in the device list.\nPlease press \"Refresh Devices\" first.");
    //    return;
    //}
    //// Capture the display label of the selected device (e.g.
    //// "Fredorch F21S (YXlinksSPP)"). It is used for NAME-based matching when the
    //// stored MAC is not seen again in a re-scan after a link loss.
    //const QString ble_device_name = ui->Devices->itemText(cur_idx);

    ////-----------------------------------------------------
    //// Connecting to Fredorch F21S
    //// (the controller sends the Program Mode init sequence on connect)

    //qDebug().noquote() << QString("run_fredorch_funscript: connect_to_fredorch");
    //if (!connect_to_fredorch(QString::number(ble_address, 16)))
    //{
    //    error_msg("Test Connect To Fredorch: failed");
    //    return;
    //}

    //// BLE notification pipeline stability probe: after a warm-reconnect the
    //// YXlinksSPP bridge's FFB2 notification pipeline enters a repeating
    //// silence/burst cycle lasting ~18 s. Wait for STABLE activity before
    //// sending any move/play commands.
    //if (!fredorch_waitForBleNotifications())
    //{
    //    error_msg("BLE notification pipeline probe timed out.\nThe device may not respond to commands.");
    //    disconnect_from_fredorch();
    //    return;
    //}

    //if (!fredorch_moveTo(0, {
    //    {30, 7, 0, 7},
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //    }))
    //{
    //    error_msg("fredorch_moveTo(...) failed");
    //    return;
    //}

    //fredorch_LoopOff();
    //fredorch_Play();

    ////std::this_thread::sleep_for(std::chrono::milliseconds(7000));
    //event_pump_pause(7000);
    ////fredorch_Pause();

    //disconnect_from_fredorch();

    /*static bool first_run = true;

    if (first_run)
    {
        if (!fredorch_moveTo(0, {
            {10, 1, 40, 2},
            {50, 2, 70, 1},
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            {50, 1, 40, 2},
            {10, 0, 0, 0},
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            FredorchF21sController::FREDORCH_EMPTY_SLOT
            }))
        {
            error_msg("fredorch_moveTo(...) failed");
        }
        fredorch_LoopOn();
        fredorch_Play();

        first_run = false;
    }
    else
    {
        if (!fredorch_moveTo(0, {
            {10, 0, 30, 0},
            }))
        {
            error_msg("fredorch_moveTo(...) failed");
        }
        if (!fredorch_moveTo(1, {
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            }))
        {
            error_msg("fredorch_moveTo(...) failed");
        }
        first_run = true;
    }*/

    // std::this_thread::sleep_for(std::chrono::milliseconds(3000));

    // Dump slot 3 contents to verify what the firmware actually holds.
    /*{
        std::vector<uint16_t> slot3;
        if (fredorch_readSlot(3, &slot3))
        {
            qDebug().noquote() << "[SLOT DUMP] slot 3: speedOut=" << slot3[0]
                               << " speedIn=" << slot3[1]
                               << " posIn=" << slot3[2]
                               << " posOut=" << slot3[3]
                               << " repeat=" << slot3[4];
        }
        else
        {
            qWarning().noquote() << "[SLOT DUMP] slot 3 read failed:"
                                 << m_fredorch->lastError();
        }
    }*/

    //fredorch_Play();


    //static bool first_run = true;

    //if (first_run)
    //{
    //    if (!fredorch_moveTo(0,
    //        {
    //            //{20, 0, 0, 0}
    //        // {75, 2, 150, 3},
    //        // {75, 4, 0, 5},
    //        // {75, 3, 150, 2},
    //        // {75, 5, 0, 4},

    //        // {75, 2, 150, 2},
    //        // {75, 2, 0, 2},
    //        // {75, 2, 150, 2},
    //        // {75, 2, 0, 2},
    //        // {75, 2, 150, 2},
    //        // {75, 2, 0, 2},

    //        // {150, 2, 150, 2},
    ////
    //        {  30,  4,   60,  5 },
    //        { 100, 5,  130,  4 },
    //        { 150,  3,  130,  3 },
    //        {  90, 4,   50,  5 },
    //        {  30,  5,    0,  4 },

    //        {  30,  5,   70,  6 },
    //        { 110, 6,  140,  5 },
    //        { 150,  4,  120,  4 },
    //        {  80, 5,   40,  6 },
    //        {  10,  6,    0,  5 }
    //        },
    //        /*loop=*/true, true))
    //    {
    //        error_msg("Test Fredorch Move To Forward: failed");
    //    }
    //    first_run = false;
    //}
    //else
    //{
    //    if (!fredorch_moveTo(5,
    //        {
    //        FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //        FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //        FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //        FredorchF21sController::FREDORCH_EMPTY_SLOT,
    //        FredorchF21sController::FREDORCH_EMPTY_SLOT
    //        },
    //        /*loop=*/true))
    //    {
    //        error_msg("Test Fredorch Move To FREDORCH_EMPTY_SLOT: failed");
    //    }

    //}
}

void MainWindow::handleTestFredorchMoveToBackward()
{
    show_msg("", 0, MessageType::Clean);
    show_msg("Test Fredorch Move To Backward", 2000, MessageType::Always);

    if (!m_fredorch || !m_fredorch->isConnected())
    {
        error_msg("Test Fredorch Move To Forward: Fredorch is not connected");
        return;
    }

    if (!fredorch_Pause())
    {
        error_msg("fredorch_Pause() failed");
        return;
    }

    if (!fredorch_moveTo(0, {
        {0, 5, 0, 5},
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        FredorchF21sController::FREDORCH_EMPTY_SLOT,
        }))
    {
        error_msg("fredorch_moveTo(...) failed");
        return;
    }

    if (!fredorch_LoopOff())
    {
        error_msg("fredorch_LoopOff() failed");
        return;
    }

    if (!fredorch_Play())
    {
        error_msg("fredorch_Play() failed");
        return;
    }

    /*
    qDebug().noquote() << "handleTestFredorchMoveToBackward: fredorch_LoopOff";

    if (!fredorch_LoopOff())
    {
        error_msg("fredorch_LoopOff(...) failed");
    }

    qDebug().noquote() << "handleTestFredorchMoveToBackward: fredorch_moveTo";

    if (!fredorch_moveTo(5, {
            FredorchF21sController::FREDORCH_EMPTY_SLOT,
            FredorchF21sController::FREDORCH_EMPTY_SLOT
        }))
    {
        error_msg("fredorch_moveTo(...) failed");
    }*/

    //if (!fredorch_moveTo(3, {
    //FredorchF21sController::FREDORCH_EMPTY_SLOT
    //    }, /*loop=*/true))
    //{
    //    error_msg("fredorch_moveTo(...) failed");
    //}

    //if (!fredorch_moveTo(4, {
    //{50, 3, 40, 3},
    //{30, 3, 20, 3},
    //{10, 3, 0, 3},
    //    }, /*loop=*/true))
    //{
    //    error_msg("fredorch_moveTo(...) failed");
    //}


    //static bool first_run = true;

    //if (!fredorch_moveTo(7, {
    //    {100, 2, 150, 2},
    //    {100, 2, 0, 2},
    //    }, /*loop=*/true))
    //{
    //    error_msg("fredorch_moveTo(...) failed");
    //}

    //disconnect_from_fredorch();

    //error_msg("123");

    //static bool first_run = true;

    //if (first_run)
    //{
    //    if (!fredorch_Play())
    //    {
    //        error_msg("Fredorch Play: failed");
    //    }
    //    first_run = false;
    //}
    //else
    //{
    //    if (!fredorch_moveTo(0,
    //        {
    //            //{10, 0, 0, 0},
    //   //
    //           { 10, 3,  20, 5 },
    //           { 30, 6,  40, 5 },
    //           { 50, 3,  40, 6 },
    //           { 30, 5,  20, 4 },
    //           { 10, 3,  0, 2 }
    //        },
    //        /*loop=*/true))
    //    {
    //        error_msg("Test Fredorch Move To Backward: failed");
    //    }
    //}
}

void MainWindow::handleGetPerformance()
{
    g_stop_run = false;
    if (!g_work_in_progress)
    {
        emit ctrlPerformance.operate(ui->testSpeed->text().toInt());
    }
}

void MainWindow::handleGetStatistics()
{
    if (!g_work_in_progress)
    {
        g_stop_run = false;
        emit ctrlGetStatistics.operate();
    }
    else
    {
        std::lock_guard lk(g_update_mutex);
        show_msg("Stop pressed", 5000, MessageType::Clean);
        g_stop_run = true;
    }
}

void MainWindow::handleGetFredorchStatistics()
{
    if (!g_work_in_progress)
    {
        g_stop_run = false;
        emit ctrlFredorchGetStatistics.operate();
    }
    else
    {
        std::lock_guard lk(g_update_mutex);
        show_msg("Stop pressed", 5000, MessageType::Clean);
        g_stop_run = true;
    }
}

void MainWindow::handleTestCameraButton()
{
    g_stop_run = false;
    test_camera();
}

void MainWindow::handleTestCameraWithFredorchF21S()
{
    g_stop_run = false;
    test_camera_with_fredorch_f21s();
}

void MainWindow::handleSaveSettings()
{
    SaveSettings();
}

void MainWindow::handleExit()
{
    QApplication::quit();
}

void MainWindow::handleSpeedLimitChanged()
{
    g_max_allowed_hismith_speed = ui->speedLimit->text().toInt();
}

void MainWindow::handleMinRelativeMoveChanged()
{
    g_min_funscript_relative_move = ui->minRelativeMove->text().toInt();
}

void MainWindow::handleMaxDevicePosChanged()
{
    g_max_device_pos.store(ui->maxDevicePos->text().toInt());
}

void MainWindow::handleMaxSegmentsChanged()
{
    g_max_segments = ui->maxSegments->text().toInt();
}

void MainWindow::handleMaxSegmentsBetweenPlateausChanged()
{
    g_max_segments_between_plateaus = ui->maxSegmentsBetweenPlateaus->text().toInt();
}

void MainWindow::handleMinSegmentDurationForwardMsChanged()
{
    g_min_segment_duration_forward_ms = ui->minSegmentDurationForwardMs->text().toInt();
}

void MainWindow::handleMinSegmentDurationBackwardMsChanged()
{
    g_min_segment_duration_backward_ms = ui->minSegmentDurationBackwardMs->text().toInt();
}

void MainWindow::handleModifyFunscriptChanged()
{
    g_modify_funscript = ui->modifyFunscript->isChecked();
}

bool MainWindow::eventFilter(QObject* obj, QEvent* event)
{
    if (obj == ui->functionsMoveVariants && event->type() == QEvent::KeyPress)
    {
        QKeyEvent* key = static_cast<QKeyEvent*>(event);
        int ikey = key->key();

        if ((ikey == Qt::Key_Up) || (ikey == Qt::Key_Down))
        {
            handleFunctionsMoveVariantsEditingFinished();
        }
    }
    else if (obj == ui->functionsMoveInOutVariants && event->type() == QEvent::KeyPress)
    {
        QKeyEvent* key = static_cast<QKeyEvent*>(event);
        int ikey = key->key();

        if ((ikey == Qt::Key_Up) || (ikey == Qt::Key_Down))
        {
            handleFunctionsMoveInOutVariantsEditingFinished();
        }
    }

    return QObject::eventFilter(obj, event);
}

void MainWindow::handleFunctionsMoveVariantsContextMenuRequested(QPoint pos)
{
    QMenu menu;
    menu.addAction(QString("delete current item"));
    menu.addAction(QString("add item before current item"));
    menu.addAction(QString("add item after current item"));
    QAction *pAction = menu.exec(ui->functionsMoveVariants->mapToGlobal(pos));

    if (pAction)
    {
        if (pAction->text() == QString("delete current item"))
        {
            int cur_id = ui->functionsMoveVariants->currentIndex();

            if (cur_id != -1)
            {
                ui->functionsMoveVariants->removeItem(cur_id);
            }
        }
        else if (pAction->text() == QString("add item before current item"))
        {
            int cur_id = ui->functionsMoveVariants->currentIndex();
            int insert_id = (cur_id == -1) ? 0 : cur_id;
            ui->functionsMoveVariants->insertItem(insert_id, QString("[]"));
            handleFunctionsMoveVariantsChanged(ui->functionsMoveVariants->itemText(ui->functionsMoveVariants->currentIndex()));
        }
        else if (pAction->text() == QString("add item after current item"))
        {
            int cur_id = ui->functionsMoveVariants->currentIndex();
            int insert_id = (cur_id == -1) ? 0 : cur_id + 1;
            ui->functionsMoveVariants->insertItem(insert_id, QString("[]"));
            handleFunctionsMoveVariantsChanged(ui->functionsMoveVariants->itemText(ui->functionsMoveVariants->currentIndex()));
        }
    }
}

void MainWindow::handleFunctionsMoveVariantsEditingFinished()
{
    int cur_id = ui->functionsMoveVariants->currentIndex();
    ui->functionsMoveVariants->setItemText(cur_id, ui->functionsMoveVariants->lineEdit()->text());
}

void MainWindow::handleFunctionsMoveVariantsChanged(const QString& str)
{
    int cur_id = ui->functionsMoveVariants->currentIndex();

    g_modify_funscript_function_move_variants = "";
    for (int id = 0; id < ui->functionsMoveVariants->count(); id++)
    {
        if (id > 0)
        {
            g_modify_funscript_function_move_variants += ",";
        }

        if (id == cur_id)
        {
            g_modify_funscript_function_move_variants += str;
        }
        else
        {
            g_modify_funscript_function_move_variants += ui->functionsMoveVariants->itemText(id);
        }
    }

    std::vector<QPair<double, double>> modify_funscript_move_function;
    bool pars_passed = true;

    if (str != QString("[unchanged]"))
    {
        QStringList modify_funscript_function_move_variant_actions = str.mid(1, str.size() - 2).split("|");
        for (QString& modify_funscript_function_move_variant_action : modify_funscript_function_move_variant_actions)
        {
            QRegularExpression re_modify_funscript_function_move_variant_action("^([\\d\\.]+):([\\d\\.]+)$");
            QRegularExpressionMatch match;

            match = re_modify_funscript_function_move_variant_action.match(modify_funscript_function_move_variant_action);
            if (!match.hasMatch())
            {
                pars_passed = false;
                break;
            }
            else
            {
                double ddt = match.captured(1).toDouble();
                double ddpos = match.captured(2).toDouble();

                if (!((ddt > 0) && (ddt < 1)))
                {
                    pars_passed = false;
                    break;
                }

                if (!((ddpos >= 0) && (ddpos <= 1)))
                {
                    pars_passed = false;
                    break;
                }

                modify_funscript_move_function.push_back(QPair<double, double>(ddt, ddpos));
            }
        }
    }

    chart->removeAllSeries();

    if (pars_passed)
    {
        QLineSeries* series = new QLineSeries();
        series->append(0, 0);
        for (QPair<double, double>& pair : modify_funscript_move_function)
        {
            // ddt, ddpos
            series->append(pair.first, pair.second);
        }
        series->append(1, 1);


        chart->addSeries(series);

        chart->createDefaultAxes();

        chart->axisX()->setTitleText("ddt");
        chart->axisY()->setTitleText("ddpos");
    }

    chart->setTitle(QString("Modify Funscript Function [id: %1]").arg(cur_id+1));
}

void MainWindow::handleFunctionsMoveInOutVariantsContextMenuRequested(QPoint pos)
{
    QMenu menu;
    menu.addAction(QString("delete current item"));
    menu.addAction(QString("add item before current item"));
    menu.addAction(QString("add item after current item"));
    QAction* pAction = menu.exec(ui->functionsMoveInOutVariants->mapToGlobal(pos));

    if (pAction)
    {
        if (pAction->text() == QString("delete current item"))
        {
            int cur_id = ui->functionsMoveInOutVariants->currentIndex();

            if (cur_id != -1)
            {
                ui->functionsMoveInOutVariants->removeItem(cur_id);
            }
        }
        else if (pAction->text() == QString("add item before current item"))
        {
            int cur_id = ui->functionsMoveInOutVariants->currentIndex();
            int insert_id = (cur_id == -1) ? 0 : cur_id;
            ui->functionsMoveInOutVariants->insertItem(insert_id, QString("[]"));
            handleFunctionsMoveInOutVariantsChanged(ui->functionsMoveInOutVariants->itemText(ui->functionsMoveInOutVariants->currentIndex()));
        }
        else if (pAction->text() == QString("add item after current item"))
        {
            int cur_id = ui->functionsMoveInOutVariants->currentIndex();
            int insert_id = (cur_id == -1) ? 0 : cur_id + 1;
            ui->functionsMoveInOutVariants->insertItem(insert_id, QString("[]"));
            handleFunctionsMoveInOutVariantsChanged(ui->functionsMoveInOutVariants->itemText(ui->functionsMoveInOutVariants->currentIndex()));
        }
    }
}

void MainWindow::handleFunctionsMoveInOutVariantsEditingFinished()
{
    int cur_id = ui->functionsMoveInOutVariants->currentIndex();
    ui->functionsMoveInOutVariants->setItemText(cur_id, ui->functionsMoveInOutVariants->lineEdit()->text());
}

void MainWindow::handleFunctionsMoveInOutVariantsChanged(const QString& str)
{
    int cur_id = ui->functionsMoveInOutVariants->currentIndex();

    g_modify_funscript_function_move_in_out_variants = "";
    for (int id = 0; id < ui->functionsMoveInOutVariants->count(); id++)
    {
        if (id > 0)
        {
            g_modify_funscript_function_move_in_out_variants += ";";
        }

        if (id == cur_id)
        {
            g_modify_funscript_function_move_in_out_variants += str;
        }
        else
        {
            g_modify_funscript_function_move_in_out_variants += ui->functionsMoveInOutVariants->itemText(id);
        }
    }
}

void MainWindow::handleRefreshDevicesButton()
{
    refreshDevices();
}

void MainWindow::refreshDevices(bool show_msgs)
{
    ui->Webcams->clear();
    DeviceEnumerator de;
    std::map<int, InputDevice> devices = de.getVideoDevicesMap();
    for (auto const& device : devices) {
        ui->Webcams->addItem(device.second.deviceName.c_str());
        if (QString(device.second.deviceName.c_str()).contains(g_req_webcam_name))
        {
            ui->Webcams->setCurrentIndex(ui->Webcams->count() - 1);
        }
    }

    //--------------------

    if (ui->DeviceConnectionTypes->currentText() == g_winrt_ble)
    {
        ui->Devices->clear();

        // Synchronous BLE advertisement scan (3 seconds by default, ~5 for
        // a typical UI refresh). Devices are NOT held / NOT connected here -
        // we only collect name + MAC for the dropdown.
        // The connection happens later inside connect_to_hismith() via the
        // synchronous connectToDevice() call.
        if (!m_bleManager)
        {
            if (show_msgs)
            {
                warning_msg(QString("ERROR: WinRtBleManager is not initialized"), "Refresh BLE Devices");
            }
            return;
        }

        show_msg("", 0, MessageType::Clean);
        show_msg(QString("Refreshing BLE Devices for %1ms, please wait...").arg(g_search_ble_devices_timeout), g_search_ble_devices_timeout, MessageType::Always);
        const auto devices = m_bleManager->findHismithDevices(g_search_ble_devices_timeout);

        for (const auto& d : devices)
        {
            // The Fredorch F21S / T8 advertises over BLE as "YXlinksSPP"
            // (factory BT-bridge module name). Show it in the GUI as
            // "Fredorch F21S (<raw advertisement name>)" so the user can
            // recognize the device, while the MAC address (UserRole) stays
            // the same for connect_to_hismith().
            QString displayName = d.name;
            if (d.name.contains(QLatin1String("yxlinks"), Qt::CaseInsensitive))
            {
                displayName = QStringLiteral("Fredorch F21S (%1)").arg(d.name);
            }

            // Store the MAC address in Qt::UserRole so that
            // connect_to_hismith() can read it back later via itemData().
            ui->Devices->addItem(displayName, QVariant::fromValue(d.address));

            if (!g_linear_actuator_device_name.isEmpty() && (d.name.contains(g_linear_actuator_device_name) || displayName.contains(g_linear_actuator_device_name)))
            {
                ui->Devices->setCurrentIndex(ui->Devices->count() - 1);
            }
        }

        if (devices.empty() && show_msgs)
        {
            warning_msg(QString("No Hismith / Wildolo / Fredorch (YXlinksSPP) device was seen "
                "in the BLE advertisement scan (5 second window).\n\n"
                "Please verify the device is powered on, the Bluetooth radio is "
                "enabled in Windows, and that it is NOT paired/locked by another "
                "application (e.g. Intiface Central).\n\n"
                "Note: the Fredorch F21S / T8 advertises over BLE as \"YXlinksSPP\" "
                "(the factory BT module name), not as \"Fredorch F21S\".")
                , "Refresh BLE Devices");
        }
        return;
    }
    else
    {
        ui->Devices->clear();
        get_devices_list(show_msgs);
        for (DeviceClass& dev : g_myDevices)
        {
            ui->Devices->addItem(dev.deviceName.c_str());
            if (QString(dev.deviceName.c_str()).contains(g_linear_actuator_device_name))
            {
                ui->Devices->setCurrentIndex(ui->Devices->count() - 1);
            }
        }
    }
}

void MainWindow::handleStopStart()
{
    if (g_work_in_progress)
    {
        std::lock_guard lk(g_update_mutex);
        show_msg("Stop pressed", 5000, MessageType::Clean);
        g_stop_run = true;
    }
}

void MainWindow::handlePauseStart()
{
    if (g_work_in_progress && !g_initial_start)
    {
        std::unique_lock lk(g_update_mutex);
        show_msg(QString("Pause pressed"), 5000, MessageType::Clean);
        g_pause = true;
        g_update = true;
        g_update_cvar.wait(lk, [] { return !g_update.load(); });
    }
}

void MainWindow::handleResumeStart()
{
    if (g_work_in_progress && !g_initial_start)
    {
        std::unique_lock lk(g_update_mutex);
        show_msg(QString("Resume pressed"), (g_runing_funscript_hismith || g_runing_funscript_fredorch) ? 2000 : 5000, MessageType::Clean);
        g_pause = false;
        g_update = true;
        g_update_cvar.wait(lk, [] { return !g_update.load(); });
    }
}

void MainWindow::handleFunscriptTimeShiftUpStart()
{
    if (g_work_in_progress && !g_initial_start)
    {
        std::unique_lock lk(g_update_mutex);
        g_funscript_time_shift_ms += g_funscript_time_shift_delta_ms;
        show_msg(QString("Funscript Time Shift In MS (Up): %1")
            .arg(g_funscript_time_shift_ms), (g_runing_funscript_hismith || g_runing_funscript_fredorch) ? 2000 : 5000, MessageType::Clean);
    }
}

void MainWindow::handleFunscriptTimeShiftDownStart()
{
    if (g_work_in_progress && !g_initial_start)
    {
        std::unique_lock lk(g_update_mutex);
        g_funscript_time_shift_ms -= g_funscript_time_shift_delta_ms;
        show_msg(QString("Funscript Time Shift In MS (Down): %1")
            .arg(g_funscript_time_shift_ms), (g_runing_funscript_hismith || g_runing_funscript_fredorch) ? 2000 : 5000, MessageType::Clean);
    }
}

void MainWindow::handleMaxDevicePosUpStart()
{
    if (g_work_in_progress && !g_initial_start && g_funscript_fredorch && g_fd.positions_data.size() > 0)
    {
        std::unique_lock lk(g_update_mutex);
        if (g_max_device_pos < g_fd.positions_data.back().first)
        {
            g_max_device_pos += 10;
            show_msg(QString("Max Device Pos (Up): %1")
                .arg(g_max_device_pos), (g_runing_funscript_hismith || g_runing_funscript_fredorch) ? 2000 : 5000, MessageType::Clean);
        }
    }
}

void MainWindow::handleMaxDevicePosDownStart()
{
    if (g_work_in_progress && !g_initial_start && g_funscript_fredorch)
    {
        std::unique_lock lk(g_update_mutex);
        if (g_max_device_pos > 10)
        {
            g_max_device_pos -= 10;
            show_msg(QString("Max Device Pos (Down): %1")
                .arg(g_max_device_pos), (g_runing_funscript_hismith || g_runing_funscript_fredorch) ? 2000 : 5000, MessageType::Clean);
        }
    }
}

void MainWindow::handleUseModifyFunscriptFunctions()
{
    if (g_work_in_progress && !g_initial_start)
    {
        {
            std::lock_guard lk(g_change_in_use_modify_funscript_functions_mutex);
            g_was_change_in_use_modify_funscript_functions = true;

            if (g_modify_funscript)
            {
                if (g_functions_move_in_out_variant == ui->functionsMoveInOutVariants->count())
                {
                    g_functions_move_in_out_variant = 1;
                    g_modify_funscript = false;
                }
                else
                {
                    g_functions_move_in_out_variant++;
                }
            }
            else
            {
                g_modify_funscript = true;
            }
        }

        {
            std::unique_lock lk(g_update_mutex);
            if (g_pause)
            {
                g_update = true;
                g_update_cvar.wait(lk, [] { return !g_update.load(); });
            }
        }
    }
}

void MainWindow::handleTrayExit()
{
    handleStopStart();
    handleExit();
}

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
    MSG* msg = static_cast<MSG*>(message);
    if (msg->message == WM_HOTKEY) {
        WPARAM wp = msg->wParam;

        {
            if (wp == HOTKEY_PAUSE_ID)
            {
                handlePauseStart();
            }
            else if (wp == HOTKEY_RESUME_ID)
            {
                handleResumeStart();
            }
            else if (wp == HOTKEY_STOP_ID)
            {
                handleStopStart();
            }
            else if (wp == HOTKEY_USE_MODIFY_FUNSCRIPT_FUNCTIONS_ID)
            {
                handleUseModifyFunscriptFunctions();
            }
            else if (wp == FUNSCRIPT_TIME_SHIFT_UP_ID)
            {
                handleFunscriptTimeShiftUpStart();
            }
            else if (wp == FUNSCRIPT_TIME_SHIFT_DOWN_ID)
            {
                handleFunscriptTimeShiftDownStart();
            }
            else if (wp == MAX_DEVICE_POS_UP_ID)
            {
                handleMaxDevicePosUpStart();
            }
            else if (wp == MAX_DEVICE_POS_DOWN_ID)
            {
                handleMaxDevicePosDownStart();
            }
        }

        return(true);

    }

    return(false);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    cv::destroyAllWindows();
    // Release the Fredorch F21S BLE link if it is still active, so the
    // radio is not held when the main window is closed.
    disconnect_from_fredorch();
    event->accept();
}
