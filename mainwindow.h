#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QThread>
#include <QNetworkReply>
#include <QNetworkAccessManager>
#include <QSystemTrayIcon>
#include <QFileInfo>
#include <QTimer>
#include <QRegularExpression>
#include <QFile>
#include <QDomDocument>
#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QLineEdit>
#include <QDir>
#include <QFileDialog>
#include <QChart>
#include <QChartView>
#include <QLineSeries>

#include <iostream>
#include <map>
#include <ppl.h>

#include <opencv2/core.hpp>
#include <opencv2/core/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/highgui/highgui.hpp>
#include <opencv2/opencv.hpp>
#include <opencv2/imgcodecs/legacy/constants_c.h>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/highgui.hpp>

#include "3rdParty/buttplugCpp/include/buttplugclient.h"
#include "3rdParty/OpenCVDeviceEnumerator/DeviceEnumerator.h"

#include "WinRtBleManager.h"
#include "FredorchF21sController.h"
#include "FredorchSplinePlanner.h"

//---------------------------------------------------------------

#ifndef max
#define max(a,b)            (((a) > (b)) ? (a) : (b))
#endif

#ifndef min
#define min(a,b)            (((a) < (b)) ? (a) : (b))
#endif

//---------------------------------------------------------------

class MainWindow;
struct speeds_data;
struct fredorch_data;
struct fredorch_splined_data;
struct fredorch_funscript_data;
class HighPrecisionTimerGuard;

//---------------------------------------------------------------

extern QString g_cur_version;

extern bool g_pause;
extern bool g_stop_run;
extern std::atomic<bool> g_update;
extern bool g_was_change_in_use_modify_funscript_functions;

extern std::mutex g_update_mutex;
extern std::mutex g_change_in_use_modify_funscript_functions_mutex;
extern std::condition_variable g_update_cvar;

extern int g_max_allowed_hismith_speed;
extern int g_min_funscript_relative_move;

extern bool g_modify_funscript;
extern QString g_modify_funscript_function_move_variants;
extern QString g_modify_funscript_function_move_in_out_variants;
extern int g_functions_move_in_out_variant;

extern QString g_req_webcam_name;
extern QString g_linear_actuator_device_name;
extern int g_active_linear_actuator_type_index;
extern std::vector<DeviceClass> g_myDevices;

extern bool g_work_in_progress;
extern bool g_runing_funscript_hismith;
extern bool g_runing_funscript_fredorch;
extern bool g_funscript_hismith;
extern bool g_funscript_fredorch;

extern QString g_hotkey_stop;
extern QString g_hotkey_pause;
extern QString g_hotkey_resume;
extern QString g_hotkey_use_modify_funscript_functions;
extern QString g_hotkey_funscript_time_shift_up;
extern QString g_hotkey_funscript_time_shift_down;
extern QString g_hotkey_max_device_pos_up;
extern QString g_hotkey_max_device_pos_down;

extern bool g_initial_start;

extern int g_funscript_time_shift_delta_ms;
extern std::atomic<int> g_funscript_time_shift_ms;

extern const QString g_winrt_ble;
extern const QString g_intiface;
extern QString g_device_connection_type;

extern int g_search_ble_devices_timeout;

extern std::atomic<int> g_max_device_pos;
extern int g_max_segments;
extern int g_max_segments_between_plateaus;
extern int g_min_move_duration_near_plateau_planned_ms;
extern int g_min_plateau_planned_ms;
extern int g_min_stroke_duration_planned_ms;
extern int g_max_hold_zone_epsilon;
extern int g_min_segment_duration_forward_ms;
extern int g_min_segment_duration_backward_ms;

extern QString g_root_dir;

extern fredorch_data g_fd;

//---------------------------------------------------------------

enum MessageType {Add, Always, Clean};

void warning_msg(QString msg, QString title = "");
void show_msg(QString msg, int timeout = 5000, MessageType msg_type = MessageType::Add, bool drow_modify_funscript_functions = false, double msg_wnd_y_offset_from_top = 0.5);
void run_fredorch_funscript();
void run_funscript();
void test_hismith(int hismith_speed);
void test_FredorchF21S();
void get_performance_with_hismith(int hismith_speed);
void get_webcam_latency();
void test_camera();
void test_camera_with_fredorch_f21s();
void disconnect_from_hismith();
bool connect_to_hismith();
void error_msg(QString msg, cv::Mat* p_frame = NULL, cv::Mat* p_frame_upd = NULL, cv::Mat* p_prev_frame = NULL, int x1 = -1, int y1 = -1, int x2 = -1, int y2 = -1);
void make_vlc_status_request(QNetworkAccessManager* manager, QNetworkRequest* req, bool& is_paused, QString& video_filename, bool& is_vlc_time_in_milliseconds, int& video_pos, __int64& vlc_sys_time, double& rate, QString command = QString());
QByteArray get_vlc_reply(QNetworkAccessManager* manager, QNetworkRequest* req, QString ReqUrl);
bool get_devices_list(bool show_msgs = true);
void SaveSettings();
void get_statistics_with_hismith(int start_speed, int end_speed);
void get_statistics_with_fredorch(int start_speed, int end_speed, int max_pos);
bool get_parsed_funscript_data(QString funscript_fname, std::vector<QPair<int, double>>& funscript_data_maped, speeds_data& all_speeds_data, QString* p_res_details = NULL);
bool get_fredorch_funscript_data(QString funscript_fname, fredorch_funscript_data& ffd, QString* p_res_details = NULL);
bool generate_fredorch_splined_funscript(const fredorch_funscript_data& ffd, int start_id, int set_time, int set_device_pos, int end_id,
    const fredorch_data& fd, int max_device_pos, int num_movements, int max_segments, int max_segments_between_plateaus, int min_move_duration_near_plateau_ms, int min_plateau_ms, int min_stroke_duration_ms, int max_hold_zone_epsilon,
    int min_segment_duration_forward_ms, int min_segment_duration_backward_ms,
    std::vector<fredorch_splined_data>& funscript_data_splined, QString* p_res_details = NULL);
bool save_splined_funscript(QString save_path, const std::vector<fredorch_splined_data>& funscript_data_splined, int start_time, double start_device_pos, const fredorch_data& fd);
void save_splined_data_csv(QString save_path, const std::vector<fredorch_splined_data>& funscript_data_splined);
bool get_speed_statistics_data(speeds_data& all_speeds_data);
cv::String VideoTimeToStr(__int64 pos);
void event_pump_pause(int ms_total, int ms_tick = 10);
bool get_fredorch_statistics_data(fredorch_data& fd);

//---------------------------------------------------------------

enum VideoPlayerTypes
{
    VLC,
    RVP,
    HereSphere,
    UNKNOWN
};

enum VideoPlayerCommand
{
    None,
    Pause,
    Play,
    Stop
};

class VideoPlayerTypesUtils
{
public:
    static QString to_string(VideoPlayerTypes type)
    {
        switch (type)
        {
        case VideoPlayerTypes::VLC:   return "VLC";
        case VideoPlayerTypes::RVP:   return "Random Video Player";
        case VideoPlayerTypes::HereSphere:   return "Here Sphere";
        default:
            error_msg(QString("UNKNOWN PLAYER TYPE"));
            return "unknown";
        }
    }
    static VideoPlayerTypes from_string(QString type)
    {
        if (type == VideoPlayerTypesUtils::to_string(VideoPlayerTypes::VLC))
        {
            return VideoPlayerTypes::VLC;
        }
        else if (type == VideoPlayerTypesUtils::to_string(VideoPlayerTypes::RVP))
        {
            return VideoPlayerTypes::RVP;
        }
        else if (type == VideoPlayerTypesUtils::to_string(VideoPlayerTypes::HereSphere))
        {
            return VideoPlayerTypes::HereSphere;
        }
        else
        {
            error_msg(QString("ERROR: Incorrect video player type name \"%1\" in settings.xml").arg(type));
            return VideoPlayerTypes::VLC;
        }
    }
    static QStringList get_types_list()
    {
        QStringList list = {
            VideoPlayerTypesUtils::to_string(VideoPlayerTypes::VLC),
            VideoPlayerTypesUtils::to_string(VideoPlayerTypes::RVP),
            VideoPlayerTypesUtils::to_string(VideoPlayerTypes::HereSphere) };
        return list;
    }
};

//---------------------------------------------------------------

struct FrameData
{
    double pos;
    int video_pos_in_ms;
};

struct statistics_data
{
    double dpos;
    int dt_gtc;
    int avg_cur_speed;
};

struct fredorch_statistics_data
{
    double pos;
    __int64 time_ms;
};

// One entry of the generated splined funscript for the Fredorch F21S.
// device_pos is the target position on the device grid (0..g_max_device_pos, step 10),
// device_speed is the target speed index from fredorch_data::speeds_data,
// or FredorchSplinePlanner::DEVICE_STOP_SPEED (-1) for a hold (full stop)
// section: the device holds its position, and the hold duration is the
// difference of expected_time_to_action_end vs. the previous entry,
// expected_time_to_action_end is the accumulated expected execution time in ms
// (may drift slightly from the origin timecodes due to position quantization).
struct fredorch_splined_data
{
    int device_pos;
    int device_speed;
    int expected_time_to_action_start;
    int expected_time_to_action_end;
};

struct fredorch_data
{
    // Contains pairs of target device position and ~ real distance between
    // 0 device position and target device position in mm, for example:
    // (10, 10.846488952636719), (20, 27.628354758024216), (30, 36.709812402725220)
    // (40, 44.973663181066513), (50, 54.455775737762451), (60, 63.134370118379593)
    // (70, 71.658031105995178), (80, 80.757581830024719), (90, 89.908172190189362)
    // (100, 98.367965459823608), (110, 107.91382670402527), (120, 116.75688803195953)
    // (130, 125.21417850255966), (140, 133.93065798282623), (150, 143.56022942066193), ...
    // in case of Pro version it can be up to (200, ...)
    std::vector<QPair<int, double>> positions_data;
    // Contains pairs of target device speed and ~ real device speed in mm per second, for example:
    // (0, 12.851152933547750), (1, 19.280181227593598), (2, 25.674725819665909)
    // (3, 32.170359534041886), (4, 38.368673674540815), (5, 44.862571693956852)
    // (6, 51.271510507379261), (7, 64.089388134224080), (8, 95.809015897398510)
    // (9, 158.33266727766838), (10, 223.16217848696087), (11, 315.51698773771852)
    // (12, 379.48778593883668), (13, 503.72010323039274), (14, 619.59529314053486), ...
    // in case of Pro version it can be up to (20, ...)
    std::vector<QPair<int, double>> speeds_data;
};

enum CurDirection
{
    unknown = -2,
    forward = 1,
    backward = -1
};

struct fredorch_stroke_info
{
    int stroke_begin_id;
    int stroke_end_id;
    CurDirection stroke_dir;
};

struct fredorch_move_steps_info
{
    std::vector<FredorchF21sController::FredorchMoveSteps> steps;
    int start_slot_id = -1;
};

struct fredorch_slots_info
{
    bool slot_is_used[10];
    int cur_slot_id;

    void clear()
    {
        // stroke_expected_end_ms.clear();
        for (int i = 0; i < 10; i++)
        {
            slot_is_used[i] = false;
        }
        cur_slot_id = -1;
    }
};

struct fredorch_funscript_data
{
    std::vector<QPair<int, double>> funscript_data;
    std::vector<fredorch_stroke_info> strokes_info;
};

struct speed_data
{
    int total_average_speed;
    double average_rate_of_change_of_speed;
    int time_delay;
    std::vector<statistics_data> speed_statistics_data;
};

struct speeds_data
{
    std::vector<speed_data> speed_data_vector;

    speeds_data() : speed_data_vector(100) {}
};

//---------------------------------------------------------------

class StartWorker : public QObject
{
    Q_OBJECT
        MainWindow* p_parent;

public:
    StartWorker(MainWindow* parent) : p_parent(parent) {}
public slots:
    void doWork();

signals:
    void resultReady();
};

class StartController : public QObject
{
    Q_OBJECT
        QThread workerThread;
        MainWindow* p_parent;
public:
    StartController(MainWindow *parent) : p_parent(parent) {
        StartWorker* worker = new StartWorker(parent);
        worker->moveToThread(&workerThread);
        connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
        connect(this, &StartController::operate, worker, &StartWorker::doWork);
        connect(worker, &StartWorker::resultReady, this, &StartController::handleResults);
        workerThread.start();
    }
    ~StartController() {
        workerThread.quit();
        workerThread.wait();
    }

public slots:
    void handleResults();
signals:
    void operate();
};

//---------------------------------------------------------------

class GetStatisticsWorker : public QObject
{
    Q_OBJECT

    MainWindow* p_parent;

public:
    GetStatisticsWorker(MainWindow* parent) : p_parent(parent) {}

public slots:
    void doWork();

signals:
    void resultReady();
};

class GetStatisticsController : public QObject
{
    Q_OBJECT

    QThread workerThread;
    MainWindow* p_parent;

public:
    GetStatisticsController(MainWindow* parent) : p_parent(parent) {
        GetStatisticsWorker* worker = new GetStatisticsWorker(parent);
        worker->moveToThread(&workerThread);
        connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
        connect(this, &GetStatisticsController::operate, worker, &GetStatisticsWorker::doWork);
        connect(worker, &GetStatisticsWorker::resultReady, this, &GetStatisticsController::handleResults);
        workerThread.start();
    }
    ~GetStatisticsController() {
        workerThread.quit();
        workerThread.wait();
    }

public slots:
    void handleResults();
signals:
    void operate();
};

//---------------------------------------------------------------
// Test Hismith worker — runs test_hismith() in a separate QThread
// so that the UI is never blocked during the test loop.
//---------------------------------------------------------------

class TestWorker : public QObject
{
    Q_OBJECT

    MainWindow* p_parent;

public:
    TestWorker(MainWindow* parent) : p_parent(parent) {}

public slots:
    void doWork(int speed);

signals:
    void resultReady();
};

class TestController : public QObject
{
    Q_OBJECT

    QThread workerThread;
    MainWindow* p_parent;

public:
    TestController(MainWindow* parent) : p_parent(parent) {
        TestWorker* worker = new TestWorker(parent);
        worker->moveToThread(&workerThread);
        connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
        connect(this, &TestController::operate, worker, &TestWorker::doWork);
        connect(worker, &TestWorker::resultReady, this, &TestController::handleResults);
        workerThread.start();
    }
    ~TestController() {
        workerThread.quit();
        workerThread.wait();
    }

public slots:
    void handleResults();
signals:
    void operate(int speed);
};

//---------------------------------------------------------------
// Fredorch F21S test worker — runs test_FredorchF21S() in a separate
// QThread so that the UI is never blocked during the test.
//---------------------------------------------------------------

class FredorchTestWorker : public QObject
{
    Q_OBJECT

    MainWindow* p_parent;

public:
    FredorchTestWorker(MainWindow* parent) : p_parent(parent) {}

public slots:
    void doWork();

signals:
    void resultReady();
};

class FredorchTestController : public QObject
{
    Q_OBJECT

    QThread workerThread;
    MainWindow* p_parent;

public:
    FredorchTestController(MainWindow* parent) : p_parent(parent) {
        FredorchTestWorker* worker = new FredorchTestWorker(parent);
        worker->moveToThread(&workerThread);
        connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
        connect(this, &FredorchTestController::operate, worker, &FredorchTestWorker::doWork);
        connect(worker, &FredorchTestWorker::resultReady, this, &FredorchTestController::handleResults);
        workerThread.start();
    }
    ~FredorchTestController() {
        workerThread.quit();
        workerThread.wait();
    }

public slots:
    void handleResults();
signals:
    void operate();
};

//---------------------------------------------------------------
// Fredorch F21S get-statistics worker — runs
// get_statistics_with_fredorch() in a separate QThread so that
// the UI is never blocked while collecting the data.
//---------------------------------------------------------------

class FredorchGetStatisticsWorker : public QObject
{
    Q_OBJECT

    MainWindow* p_parent;

public:
    FredorchGetStatisticsWorker(MainWindow* parent) : p_parent(parent) {}

public slots:
    void doWork();

signals:
    void resultReady();
};

class FredorchGetStatisticsController : public QObject
{
    Q_OBJECT

    QThread workerThread;
    MainWindow* p_parent;

public:
    FredorchGetStatisticsController(MainWindow* parent) : p_parent(parent) {
        FredorchGetStatisticsWorker* worker = new FredorchGetStatisticsWorker(parent);
        worker->moveToThread(&workerThread);
        connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
        connect(this, &FredorchGetStatisticsController::operate, worker, &FredorchGetStatisticsWorker::doWork);
        connect(worker, &FredorchGetStatisticsWorker::resultReady, this, &FredorchGetStatisticsController::handleResults);
        workerThread.start();
    }
    ~FredorchGetStatisticsController() {
        workerThread.quit();
        workerThread.wait();
    }

public slots:
    void handleResults();
signals:
    void operate();
};

//---------------------------------------------------------------
// Get Performance worker — runs get_performance_with_hismith() in
// a separate QThread so that the UI never blocks.
//---------------------------------------------------------------

class PerfWorker : public QObject
{
    Q_OBJECT

    MainWindow* p_parent;

public:
    PerfWorker(MainWindow* parent) : p_parent(parent) {}

public slots:
    void doWork(int speed);

signals:
    void resultReady();
};

class PerfController : public QObject
{
    Q_OBJECT

    QThread workerThread;
    MainWindow* p_parent;

public:
    PerfController(MainWindow* parent) : p_parent(parent) {
        PerfWorker* worker = new PerfWorker(parent);
        worker->moveToThread(&workerThread);
        connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
        connect(this, &PerfController::operate, worker, &PerfWorker::doWork);
        connect(worker, &PerfWorker::resultReady, this, &PerfController::handleResults);
        workerThread.start();
    }
    ~PerfController() {
        workerThread.quit();
        workerThread.wait();
    }

public slots:
    void handleResults();
signals:
    void operate(int speed);
};

//---------------------------------------------------------------

QT_BEGIN_NAMESPACE
namespace Ui { class MainWindow; }
QT_END_NAMESPACE

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

    StartController ctrlStart;
    GetStatisticsController ctrlGetStatistics;
    TestController ctrlTest;
    PerfController ctrlPerformance;
    FredorchTestController ctrlFredorchTest;
    FredorchGetStatisticsController ctrlFredorchGetStatistics;

    QSystemTrayIcon* trayIcon;

    WinRtBleManager* m_bleManager = nullptr;

    // Fredorch F21S / T8 Program Mode controller (owned by MainWindow;
    // constructed in the constructor after m_bleManager, destroyed in the
    // destructor). Null until explicitly connected.
    FredorchF21sController* m_fredorch = nullptr;

    // ---- Fredorch F21S / T8 Program Mode transport (minimal wiring) ----
    bool connect_to_fredorch(QString bleMacAddress);
    void disconnect_from_fredorch();
    // BLE link-loss recovery: after the worker watchdog detects a raw radio
    // drop (looping + playing), find and re-connect the device, then stop it.
    // Called from the worker run loop. Returns true on a successful
    // reconnection (and device stop).
    // `displayName` is the device label shown in the GUI combo box at connect
    // time (e.g. "Fredorch F21S (YXlinksSPP)"). It is used to match the device
    // BY NAME when the stored MAC address is not seen in the re-scan, instead
    // of blindly picking the first Hismith/Fredorch advertisement.
    bool fredorch_reconnect_after_link_loss(uint64_t bleMacAddress,
                                            const QString& displayName = QString());
    bool fredorch_moveTo(int targetPos, int speed);
    // Batch (spline) form: sends a sequence of FredorchMoveSteps slots as
    // Modbus 0x10 slot frames. Only the slot registers are written — Play
    // and Loop are controlled explicitly via fredorch_Play() /
    // fredorch_Pause() / fredorch_LoopOn() / fredorch_LoopOff().
    // Each step is {pos1, speed1, pos2, speed2} mapped to the registers in
    // write order [speed1->speedOut] [speed2->speedIn] [pos1->posIn]
    // [pos2->posOut]. All four values are sent as-is (zero is valid).
    bool fredorch_moveTo(const std::vector<FredorchF21sController::FredorchMoveSteps>& steps);
    // Batch form with explicit slot offset (0..9) — enables the ping-pong
    // live rewrite when the device is already looping: only the slots from
    // slotOffset onward are reprogrammed, no Play OFF / Play ON in between.
    //   fredorch_moveTo(0, {{50,5}, {100,10}, ...})
    // Only the slot registers are written. Play / Loop are explicit.
    bool fredorch_moveTo(int slotOffset,
                         const std::vector<FredorchF21sController::FredorchMoveSteps>& steps,
                         QString* p_add_info = NULL);
    // Play: start the programmed sequence with a single Play ON register
    // write (0x0069=1). Use after fredorch_moveTo() and fredorch_LoopOn().
    bool fredorch_Play();
    // Pause a running (Play + Loop) program: single Play OFF write only.
    bool fredorch_Pause();
    // Set the Loop register ON/OFF with a single write (slots and Play
    // register are untouched).
    bool fredorch_LoopOn();
    bool fredorch_LoopOff();
    bool fredorch_stop();
    // Returns true if the worker flagged a critical BLE delivery failure
    // (batch/loop/play retransmit echo lost). While true, all control
    // commands are rejected and the caller should stop the run.
    bool isFredorchBatchRetryFailed();
    // Per-type command echo-confirmation status accessors.
    // gen == 0 means no command of this type has been processed yet.
    FredorchF21sController::CmdResult fredorch_lastLoopCmdResult();
    FredorchF21sController::CmdResult fredorch_lastPlayCmdResult();
    bool fredorch_startLoopRange(int posA, int posB, int speed);
    // Explicitly re-enter Program Mode (0x0064=1) before the first
    // fredorch_moveTo() after a fredorch_stop() / disconnect (the device
    // is in Pattern mode / RF-remote control after stop).
    bool fredorch_startProgramMode();
    // Explicitly enter Free Mode (0x0064=2) — direct real-time position
    // control, no speed control (stpihkal #131). The device moves to each
    // requested position at its own (firmware-fixed) speed. Call this
    // before fredorch_moveToInFreeMode() when the device is in Pattern /
    // Program mode.
    bool fredorch_startFreeMode();
    // Send a sequence of positions in Free Mode, one 8-byte Modbus frame
    // per position (01 06 00 A7 [posHi] [posLo] [CRC]).
    //   positions: absolute positions in 0..150 (sent as-is).
    //   pauseMs:   delay between position frames (default 50 ms). A minimum
    //              of 30 ms inter-packet gap is enforced inside the BLE
    //              transport (same as sendFrameInternal) so no packet is lost.
    // Thread-safe, non-blocking (queued on the Fredorch worker thread).
    // Returns true if the sequence was queued.
    bool fredorch_moveToInFreeMode(const std::vector<int>& positions,
                                   int pauseMs = 50);
    // Read the Play/Stop state register (0x0069) via Modbus fn 0x03.
    // Blocking: waits up to timeoutMs for the FFB2 notify response.
    // stateOut: 1 = Play ON, 0 = Play OFF.
    bool fredorch_readPlayState(uint16_t* stateOut, int timeoutMs = 500);
    // Read back the raw contents of one program-memory slot (0..9):
    //   {speedOut, speedIn, posIn, posOut, repeat}
    // Blocking (waits for the FFB2 read response). Returns false on
    // timeout / not connected; on success `valuesOut` is filled with 5
    // uint16_t values.
    bool fredorch_readSlot(int slotIndex, std::vector<uint16_t>* valuesOut,
                           int timeoutMs = 500);
    // BLE notification pipeline STABILITY probe: after a warm-reconnect the
    // YXlinksSPP bridge's FFB2 notification pipeline enters a repeating
    // silence/burst cycle lasting ~18 s total. This method sends multiple
    // Modbus fn 0x03 probe reads at 1 s intervals and requires 3 consecutive
    // fast responses (< 500 ms) before declaring the pipeline stable.
    // Blocking (up to timeoutMs, default 25 s). Returns true if stable.
    bool fredorch_waitForBleNotifications(int timeoutMs = 25000);
    bool fredorch_waitForPendingEchoes(int timeoutMs = 5000);

    bool eventFilter(QObject* obj, QEvent* event);
    void RegisterHotKeys();

    void refreshDevices(bool show_msgs = true);

signals:
    void errorOccurred(const QString& msg);
    void warningOccurred(const QString& msg, const QString& title);
    void msgOccurred(const QString& msg, const QString& title);

public slots:
    void showErrorMsg(const QString& msg);
    void showWarningMsg(const QString& msg, const QString& title);
    void showMsg(const QString& msg, const QString& title);

private slots:
    void handleGetWebcamLatency();
    void handleStartButton();
    void handleTestButton();
    void handleTestButtonFredorchF21S();
    void handleTestConnectToFredorch();
    void handleTestDisconnectFromFredorch();
    void handleTestFredorchMoveToForward();
    void handleTestFredorchMoveToBackward();
    void handleGetPerformance();
    void handleGetStatistics();
    void handleGetFredorchStatistics();
    void handleTestCameraButton();
    void handleTestCameraWithFredorchF21S();
    void handleStopStart();
    void handlePauseStart();
    void handleResumeStart();
    void handleFunscriptTimeShiftUpStart();
    void handleFunscriptTimeShiftDownStart();
    void handleMaxDevicePosUpStart();
    void handleMaxDevicePosDownStart();
    void handleUseModifyFunscriptFunctions();
    void handleTrayExit();
    void handleRefreshDevicesButton();
    void handleSaveSettings();
    void handleExit();
    void handleSpeedLimitChanged();
    void handleMinRelativeMoveChanged();
    void handleMaxDevicePosChanged();
    void handleMaxSegmentsChanged();
    void handleMaxSegmentsBetweenPlateausChanged();
    void handleMinSegmentDurationForwardMsChanged();
    void handleMinSegmentDurationBackwardMsChanged();
    void handleOpenFunscript();
    void handleCheckFunscript();
    void handleModifyFunscriptChanged();
    void handleFunctionsMoveVariantsChanged(const QString& str);
    void handleFunctionsMoveVariantsContextMenuRequested(QPoint pos);
    void handleFunctionsMoveVariantsEditingFinished();
    void handleFunctionsMoveInOutVariantsChanged(const QString& str);
    void handleFunctionsMoveInOutVariantsContextMenuRequested(QPoint pos);
    void handleFunctionsMoveInOutVariantsEditingFinished();

protected:
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result);
    void closeEvent(QCloseEvent* event) override;

public:
    QString funscript;
    Ui::MainWindow *ui;
    QAction* stopStartAction;
    QAction* pauseStartAction;
    QAction* resumeStartAction;
    QAction* funscriptTimeShiftUpStartAction;
    QAction* funscriptTimeShiftDownStartAction;
    QAction* maxDevicePosUpStartAction;
    QAction* maxDevicePosDownStartAction;
    QAction* useModifyFunscriptFunctionsAction;
    QAction* exitAction;
    QMenu* trayIconMenu;
    QChart* chart;
};
#endif // MAINWINDOW_H
